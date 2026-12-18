/*
 * test_log.c — host tests for the ring-buffered logger.
 *
 * Covers: "%lu.%03lu %s" line format, flush-with-tag marker, append-to-file
 * behavior, ring overflow with drop counter reporting, and the flush error
 * path (buffer kept for retry).
 */
#include "log.h"
#include "fs.h"
#include "fs_host.h"
#ifdef BOARD_AP30
#include "scratch.h"
#endif

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <sys/stat.h>

static int s_checks;
static int s_failures;

#define CHECK(cond) do {                                                   \
    s_checks++;                                                            \
    if (!(cond)) {                                                         \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);             \
        s_failures++;                                                      \
    }                                                                      \
} while (0)

/* Deterministic clock for timestamps. */
static unsigned long s_now_ms;
static unsigned long mock_clock(void)
{
    return s_now_ms;
}

/* LOG_PATH lives in the user-visible .rechord folder of the internal volume
 * (fs_host does not create parent directories). */
static const char *k_log_file = ".work/Internal/.rechord/LOG";

static void log_file_reset(void)
{
    (void)mkdir(".work/Internal", 0777);
    (void)mkdir(".work/Internal/.rechord", 0777);
    (void)remove(k_log_file);
}

static void read_log(char *buf, unsigned long cap)
{
    FILE *fp = fopen(k_log_file, "rb");
    long n;

    CHECK(fp != NULL);
    if (fp == NULL) {
        buf[0] = '\0';
        return;
    }
    n = (long)fread(buf, 1, (size_t)cap - 1, fp);
    CHECK(n >= 0);
    buf[(n > 0) ? n : 0] = '\0';
    (void)fclose(fp);
}

static int count_lines(const char *text)
{
    int n = 0;
    for (; *text != '\0'; text++) {
        if (*text == '\n') {
            n++;
        }
    }
    return n;
}

static void test_format_and_flush_tag(void)
{
    char buf[1024];

    log_file_reset();
    log_init(mock_clock);

    s_now_ms = 12345;
    log_printf("hello %s", "world");
    s_now_ms = 13000;
    log_printf("second %d", 2);
    CHECK(log_pending() == 2);
    CHECK(log_dropped() == 0);

    CHECK(log_flush("boot") == LOG_OK);
    CHECK(log_pending() == 0);
    CHECK(log_dropped() == 0);

    read_log(buf, sizeof(buf));
    /* Exact line format: seconds.milliseconds + space + message. */
    CHECK(strcmp(buf,
        "12.345 hello world\n"
        "13.000 second 2\n"
        "13.000 log flush (boot)\n") == 0);
}

static void test_append(void)
{
    char buf[1024];

    s_now_ms = 14000;
    log_printf("appended");
    CHECK(log_flush(NULL) == LOG_OK);   /* NULL tag: no marker line */

    read_log(buf, sizeof(buf));
    CHECK(strstr(buf, "14.000 appended\n") != NULL);
    CHECK(strstr(buf, "12.345 hello world\n") != NULL);   /* not truncated */
    CHECK(count_lines(buf) == 4);
}

static void test_overflow(void)
{
    char buf[4096];
    char expect[64];
    int i;

    log_file_reset();
    log_init(mock_clock);
    s_now_ms = 0;

    /* Fill the ring past capacity. */
    for (i = 0; i < LOG_BUFFER_LINES + 5; i++) {
        log_printf("msg %d", i);
    }
    CHECK(log_pending() == (unsigned)LOG_BUFFER_LINES);
    CHECK(log_dropped() == 5);

    CHECK(log_flush(NULL) == LOG_OK);
    CHECK(log_pending() == 0);
    CHECK(log_dropped() == 0);

    read_log(buf, sizeof(buf));
    /* 32 buffered lines + 1 drop-counter line. */
    CHECK(count_lines(buf) == LOG_BUFFER_LINES + 1);
    CHECK(strstr(buf, "0.000 msg 0\n") != NULL);
    snprintf(expect, sizeof(expect), "0.000 msg %d\n", LOG_BUFFER_LINES - 1);
    CHECK(strstr(buf, expect) != NULL);
    CHECK(strstr(buf, "msg 32") == NULL);          /* dropped, not written */
    CHECK(strstr(buf, "0.000 log: 5 lines dropped (buffer full)\n") != NULL);
}

static void test_flush_error_keeps_buffer(void)
{
    char buf[1024];
    char good_root[512];

    /* Copy: fs_host_set_root() rewrites the static buffer in place. */
    snprintf(good_root, sizeof(good_root), "%s", fs_host_get_root());

    log_file_reset();
    log_init(mock_clock);
    s_now_ms = 77000;
    log_printf("keepme");

    fs_host_set_root(".work/nonexistent-subdir");
    CHECK(log_flush("boot") == LOG_ERR_OPEN);
    /* Marker was buffered before the open failed; nothing is lost. */
    CHECK(log_pending() == 2);
    CHECK(log_dropped() == 0);

    fs_host_set_root(good_root);
    CHECK(log_flush(NULL) == LOG_OK);
    CHECK(log_pending() == 0);

    read_log(buf, sizeof(buf));
    CHECK(strcmp(buf,
        "77.000 keepme\n"
        "77.000 log flush (boot)\n") == 0);
}

/* Writer path (the target's): what reaches the writer, in order, and what
 * stays in the ring when a write fails. Built a second time with BOARD_AP30
 * (run_tests.sh), where the assembly buffer is the shared scratch region:
 * with the region held by another owner (an open Library list) the lines
 * must still go out, a few per call. */
static char s_wr_text[8192];
static unsigned s_wr_len;
static int s_wr_calls, s_wr_fail_at;

static int mock_writer(const char *path, const char *text, unsigned len)
{
    (void)path;
    if (++s_wr_calls == s_wr_fail_at)
        return -1;
    if (s_wr_len + len < sizeof s_wr_text) {
        memcpy(s_wr_text + s_wr_len, text, len);
        s_wr_len += len;
        s_wr_text[s_wr_len] = '\0';
    }
    return 0;
}

static void writer_case(int held, int fail_at)
{
    char expect[96];
    int i, calls;

    log_init(mock_clock);
    log_set_writer(mock_writer);
    s_wr_len = 0;
    s_wr_text[0] = '\0';
    s_wr_calls = 0;
    s_wr_fail_at = fail_at;
    s_now_ms = 5000;
#ifdef BOARD_AP30
    if (held)
        CHECK(scratch_claim(SCRATCH_OWNER_INDEX) != NULL);
#endif
    for (i = 0; i < LOG_BUFFER_LINES + 3; i++)
        log_printf("line %02d padded to a typical log line length ......", i);
    CHECK(log_pending() == (unsigned)LOG_BUFFER_LINES);
    CHECK(log_dropped() == 3);

    if (fail_at) {
        CHECK(log_flush(NULL) == LOG_ERR_IO);
        CHECK(log_pending() > 0);           /* the unwritten rest is kept */
        CHECK(log_dropped() == 3);
    }
    CHECK(log_flush(NULL) == LOG_OK);
    calls = s_wr_calls;
    CHECK(log_pending() == 0);
    CHECK(log_dropped() == 0);
    CHECK(count_lines(s_wr_text) == LOG_BUFFER_LINES + 1);
    for (i = 0; i < LOG_BUFFER_LINES; i++) {
        const char *at;

        snprintf(expect, sizeof expect, "5.000 line %02d padded", i);
        at = strstr(s_wr_text, expect);
        CHECK(at != NULL && strstr(at + 1, expect) == NULL);   /* once */
    }
    CHECK(strstr(s_wr_text, "lines dropped (buffer full), first: 5.000 line") != NULL);
#ifdef BOARD_AP30
    if (held) {
        CHECK(calls > 2);                   /* went out in pieces */
        scratch_release(SCRATCH_OWNER_INDEX);
    } else {
        CHECK(calls == (fail_at ? 2 : 1));
    }
#else
    CHECK(calls == (fail_at ? 2 : 1));
#endif
    log_set_writer(NULL);
}

static void test_writer(void)
{
    writer_case(0, 0);
    writer_case(0, 1);
#ifdef BOARD_AP30
    writer_case(1, 0);
    writer_case(1, 2);
#endif
}

static void test_args(void)
{
    log_printf(NULL);                   /* must not crash */
    CHECK(1);
}

int main(void)
{
    if (mkdir(".work", 0777) != 0 && errno != EEXIST) {
        printf("FAIL cannot create .work\n");
        return 1;
    }
    fs_host_set_root(".work");

    test_format_and_flush_tag();
    test_append();
    test_overflow();
    test_flush_error_keeps_buffer();
    test_writer();
    test_args();

    /* log_tail(): newest lines that fit, oldest of them first, no FS. */
    {
        char tail[64];
        int n;

        log_init(mock_clock);
        log_printf("one");
        log_printf("two");
        log_printf("three");
        n = log_tail(tail, (int)sizeof tail);
        CHECK(n > 0 && strstr(tail, "one\n") != 0 &&
              strstr(tail, "two\n") < strstr(tail, "three\n"));
        n = log_tail(tail, 20);
        CHECK(n < 20 && strstr(tail, "three\n") != 0 &&
              strstr(tail, "one") == 0);
        CHECK(log_tail(tail, 1) == 0 && tail[0] == '\0');
    }

    printf("test_log: %d checks, %d failures\n", s_checks, s_failures);
    return (s_failures == 0) ? 0 : 1;
}
