/*
 * log.c — ring-buffered logger (see log.h for the contract).
 *
 * Written from documented format facts only (the on-device log line format
 * and the flush-with-tag convention); no third-party code is used.
 */
#include "log.h"
#include "fs.h"
#ifdef BOARD_AP30
#include "scratch.h"
#endif

#include <stdio.h>
#include <string.h>

static char s_lines[LOG_BUFFER_LINES][LOG_LINE_MAX];
static unsigned s_head;          /* index of the oldest buffered line */
static unsigned s_count;         /* lines currently buffered */
static unsigned long s_dropped;  /* lines dropped since last good flush */
static char s_first_drop[56];    /* the first line of that run, for the note */
static log_clock_fn s_clock;     /* ms tick source; NULL = frozen at 0 */
static log_write_fn s_writer;    /* whole-file writer; NULL = stdio append */

/* Assembly buffer for the writer path. Sized to the ring plus the drop note,
 * so it is bounded by LOG_BUFFER_LINES: on the target that constant is
 * smaller, which keeps this (and the ring) inside the .bss budget. */
#ifdef BOARD_AP30
/* AP30: assembled in the shared scratch region instead (2 KiB of .bss went
 * to aerogel.apx). While another owner holds it (an open Library list keeps
 * it), the lines go out a few at a time from a stack buffer instead. */
#define LOG_TEXT_BYTES (LOG_BUFFER_LINES * LOG_LINE_MAX + 64)
#define LOG_STACK_BYTES 512
#else
static char s_text[LOG_BUFFER_LINES * LOG_LINE_MAX + 64];
#define LOG_TEXT_BYTES sizeof s_text
#endif

void log_init(log_clock_fn clock_ms)
{
    s_clock = clock_ms;
}

void log_set_writer(log_write_fn wr)
{
    s_writer = wr;
}

unsigned long log_dropped(void)
{
    return s_dropped;
}

unsigned log_pending(void)
{
    return s_count;
}

static unsigned long now_ms(void)
{
    return (s_clock != NULL) ? s_clock() : 0UL;
}

/* Public ms clock (same source the timestamps use): callers that need real
 * elapsed time — not a loop-iteration count — measure with this. */
unsigned long log_now_ms(void)
{
    return now_ms();
}

/* Copy one finished line into the ring, or count it as dropped. */
static void append_line(const char *line)
{
    char *slot;
    unsigned long n;

    if (s_count >= (unsigned)LOG_BUFFER_LINES) {
        if (s_dropped++ == 0UL) {          /* keep the first one: the flood's source */
            strncpy(s_first_drop, line, sizeof s_first_drop - 1u);
            s_first_drop[sizeof s_first_drop - 1u] = '\0';
        }
        return;
    }
    slot = s_lines[(s_head + s_count) % (unsigned)LOG_BUFFER_LINES];
    /* log_printf guarantees the line fits; this copy is bounded anyway. */
    n = (unsigned long)strlen(line);
    if (n > (unsigned long)LOG_LINE_MAX - 1) {
        n = (unsigned long)LOG_LINE_MAX - 1;
    }
    memcpy(slot, line, n);
    slot[n] = '\0';
    s_count++;
}

void log_printf(const char *fmt, ...)
{
    char line[LOG_LINE_MAX];
    unsigned long ms;
    va_list ap;
    int n;

    if (fmt == NULL) {
        return;
    }
    ms = now_ms();
    n = snprintf(line, sizeof(line), "%lu.%03lu ",
                 ms / 1000UL, ms % 1000UL);
    if (n < 0) {
        return;
    }
    if ((unsigned)n >= (unsigned)sizeof(line)) {
        n = (int)sizeof(line) - 1;
    }
    va_start(ap, fmt);
    (void)vsnprintf(line + n, sizeof(line) - (unsigned)n, fmt, ap);
    va_end(ap);
    line[sizeof(line) - 1] = '\0';
    append_line(line);
}

/* Write one NUL-terminated line plus '\n'. Returns 0 or FS_ERR_*. */
static int write_line(fs_file_t *f, const char *line)
{
    unsigned long n = (unsigned long)strlen(line);

    if (fs_write(f, line, n) != (long)n) {
        return FS_ERR_IO;
    }
    if (fs_write(f, "\n", 1) != 1) {
        return FS_ERR_IO;
    }
    return FS_OK;
}

/* Assemble the oldest pending lines into text[cap], as many as fit, and the
 * drop note once all lines are in. *lines = ring lines taken, *note = 1 when
 * the note went in. Returns the length, or LOG_ERR_IO when nothing fits (a
 * whole line and the note each fit any buffer used here). */
static int assemble(char *text, unsigned cap, unsigned *lines, int *note)
{
    unsigned i, len = 0;
    int n = 0;

    for (i = 0; i < s_count; i++) {
        n = snprintf(text + len, cap - len, "%s\n",
                     s_lines[(s_head + i) % (unsigned)LOG_BUFFER_LINES]);
        if (n < 0 || (unsigned)n >= cap - len)
            break;
        len += (unsigned)n;
    }
    *lines = i;
    *note = 0;
    if (i == s_count && s_dropped > 0) {
        unsigned long ms = now_ms();

        n = snprintf(text + len, cap - len,
                     "%lu.%03lu log: %lu lines dropped (buffer full), first: %s\n",
                     ms / 1000UL, ms % 1000UL, s_dropped, s_first_drop);
        if (n >= 0 && (unsigned)n < cap - len) {
            len += (unsigned)n;
            *note = 1;
        }
    }
    if (i == 0 && !*note)
        return LOG_ERR_IO;
    return (int)len;
}

int log_tail(char *buf, int cap)
{
    unsigned i, first, len = 0;

    if (buf == 0 || cap <= 0)
        return 0;
    /* Newest lines that fit, oldest of them first. No snprintf and no FS:
     * the crash handler calls this from a fault. */
    first = s_count;
    while (first > 0) {
        unsigned n = (unsigned)strlen(
            s_lines[(s_head + first - 1u) % (unsigned)LOG_BUFFER_LINES]) + 1u;

        if (len + n > (unsigned)cap - 1u)
            break;
        len += n;
        first--;
    }
    len = 0;
    for (i = first; i < s_count; i++) {
        const char *l = s_lines[(s_head + i) % (unsigned)LOG_BUFFER_LINES];
        unsigned n = (unsigned)strlen(l);

        memcpy(buf + len, l, n);
        len += n;
        buf[len++] = '\n';
    }
    buf[len] = '\0';
    return (int)len;
}

int log_flush(const char *tag)
{
    fs_file_t *f;
    unsigned i;
    int rc = LOG_OK;

    if (tag != NULL) {
        /* Flush markers follow the same line format as everything else. */
        log_printf("log flush (%s)", tag);
    }

    if (s_writer != NULL) {
        /* Target path: appended through the writer (the log file lives in
         * the device's own folder and is created at first boot). Lines leave
         * the ring only once written; the rest is kept for the retry. */
        char *text;
        unsigned cap = LOG_TEXT_BYTES, round;
#ifdef BOARD_AP30
        char small[LOG_STACK_BYTES];

        text = (char *)scratch_claim(SCRATCH_OWNER_LOG);
        if (text == NULL) {
            text = small;                /* region busy: a few lines a time */
            cap = sizeof small;
        }
#else
        text = s_text;
#endif
        /* Each round takes at least one line or the note, so this drains a
         * full ring; the bound stops a writer that logs as it writes. */
        for (round = 0; round <= (unsigned)LOG_BUFFER_LINES &&
                        (s_count > 0 || s_dropped > 0); round++) {
            unsigned lines;
            int note, len = assemble(text, cap, &lines, &note);

            if (len < 0 || s_writer(LOG_PATH, text, (unsigned)len) != 0) {
                rc = LOG_ERR_IO;
                break;
            }
            s_head = (s_head + lines) % (unsigned)LOG_BUFFER_LINES;
            s_count -= lines;
            if (note)
                s_dropped = 0;
        }
#ifdef BOARD_AP30
        if (text != small)
            scratch_release(SCRATCH_OWNER_LOG);
#endif
        if (s_count == 0)
            s_head = 0;
        return rc;
    }

    f = fs_open_append(LOG_PATH);
    if (f == NULL) {
        return LOG_ERR_OPEN;    /* keep the buffer; retry at next flush */
    }
    for (i = 0; i < s_count; i++) {
        const char *ln = s_lines[(s_head + i) % (unsigned)LOG_BUFFER_LINES];
        if (write_line(f, ln) != FS_OK) {
            rc = LOG_ERR_IO;
            break;
        }
    }
    if (rc == LOG_OK && s_dropped > 0) {
        /* Report the overflow at the point where it is recovered. */
        char drop_line[LOG_LINE_MAX];
        unsigned long ms = now_ms();
        (void)snprintf(drop_line, sizeof(drop_line),
                       "%lu.%03lu log: %lu lines dropped (buffer full)",
                       ms / 1000UL, ms % 1000UL, s_dropped);
        if (write_line(f, drop_line) != FS_OK) {
            rc = LOG_ERR_IO;
        }
    }
    fs_close(f);

    if (rc == LOG_OK) {
        s_head = 0;
        s_count = 0;
        s_dropped = 0;
    }
    return rc;
}
