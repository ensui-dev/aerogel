/*
 * test_fs_lookup.c — fs_target.c's positions inside folders (the listing
 * cursor and the path lookup hint) across writes.
 *
 * Usage: test_fs_lookup <fresh FAT16, FAT32 or exFAT image>  (run_tests.sh
 * makes them with mkfs.fat / mkfs.exfat). Everything is written through the
 * firmware's own writer: /SD/D with NFILES files, /SD/LOG. Then, as the index
 * walk and playback do, a write between every two lookups or listing steps
 * (an append that takes a new cluster: FAT and exFAT allocation, and on exFAT
 * the file's entry set rewritten):
 *  - every lookup and listing gives the same names and contents as with no
 *    writes in between;
 *  - the next file's lookup and the next listing step read at most a few
 *    sectors (the hint and the cursor survive those writes), also when a
 *    small folder (the LOG's) is looked up in between;
 *  - a new entry (create, mkdir) drops both: an entry made in a free slot
 *    before the listing cursor is listed at its place, nothing twice;
 *  - an unmount drops both: the first lookup after a remount reads the
 *    folder from its start.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "fs.h"
#include "fs_target.h"

#define NMAX   200u
#define NEAR   4u                  /* sector reads allowed per hinted step */

static FILE *s_img;
static unsigned s_reads;           /* sectors read through img_read() */
static int s_failures;
static unsigned NFILES = 60u;      /* exFAT: 60 long names; FAT: 200 8.3 */
static int s_short;                /* FAT: 8.3 names (one entry each) */

#define CHECK(c, m) do { if (c) printf("  PASS: %s\n", m); \
    else { printf("  FAIL: %s (line %d)\n", m, __LINE__); s_failures++; } } while (0)

static int img_read(uint32_t lba, uint32_t count, void *buf)
{
    s_reads += count;
    return fseek(s_img, (long)lba * 512L, SEEK_SET) ||
           fread(buf, 512, count, s_img) != count;
}

static int img_write(uint32_t lba, uint32_t count, const void *buf)
{
    return fseek(s_img, (long)lba * 512L, SEEK_SET) ||
           fwrite(buf, 512, count, s_img) != count;
}

static void name_of(char *out, size_t cap, unsigned i)
{
    if (s_short)
        snprintf(out, cap, "T%03u.TXT", i);
    else
        snprintf(out, cap, "Track %03u - a generated name of forty chars.txt", i);
}

static void path_of(char *out, size_t cap, unsigned i)
{
    char n[80];

    name_of(n, sizeof n, i);
    snprintf(out, cap, "/SD/D/%s", n);
}

static int mount(void)
{
    if (fs_target_mount(1, "SD", img_read, 0) != 0)
        return -1;
    return fs_target_set_writer(1, img_write);
}

/* File i holds "file <i>" (its first bytes). */
static int content_ok(const char *path, unsigned i)
{
    char want[16], got[16];
    fs_file_t *f = fs_open_read(path);
    long r;

    if (f == NULL)
        return 0;
    snprintf(want, sizeof want, "file %u", i);
    r = fs_read(f, got, (unsigned long)strlen(want));
    fs_close(f);
    return r == (long)strlen(want) && memcmp(got, want, (size_t)r) == 0;
}

/* A write that is no change of any folder: 4 KiB onto /SD/LOG (a new
 * cluster on 4 KiB clusters: FAT / bitmap writes; exFAT: the LOG's entry
 * set rewritten in place). */
static uint8_t s_blk[4096];

static int log_append(void)
{
    return fs_target_file_append("/SD/LOG", s_blk, sizeof s_blk) == FS_OK;
}

static fs_dirent_t s_ref[NMAX + 8];
static uint32_t s_nref;

static void list_ref(void)
{
    uint32_t total = 0;

    s_nref = 0;
    (void)fs_list_dir("/SD/D", 0, s_ref, NMAX + 8, &s_nref, &total);
}

/* Lists /SD/D one entry per call (the index walk's way) with a write before
 * every step; 1 = the same entries as s_ref and every step after the first
 * read at most NEAR sectors. */
static int list_stepwise(int write, unsigned *worst)
{
    fs_dirent_t e;
    uint32_t i, got;
    int ok = 1;

    *worst = 0;
    for (i = 0;; i++) {
        unsigned before;

        if (write && !log_append())
            return 0;
        before = s_reads;
        got = 0;
        if (fs_list_dir("/SD/D", i, &e, 1, &got, NULL) != 0)
            return 0;
        if (got == 0)
            break;
        if (i > 0 && s_reads - before > *worst)
            *worst = s_reads - before;
        if (i >= s_nref || strcmp(e.name, s_ref[i].name) != 0)
            ok = 0;
    }
    return ok && i == s_nref;
}

/* Marks file i's entry set free on the image (a deletion by a PC), if the
 * set lies inside one sector. 1 = done. */
static int raw_delete(unsigned i)
{
    char want[16];
    uint8_t sec[512];
    long at;

    snprintf(want, sizeof want, s_short ? "T%03u    TXT" : "Track %03u", i);
    for (at = 0; fseek(s_img, at, SEEK_SET) == 0 && fread(sec, 1, 512, s_img) == 512; at += 512) {
        for (unsigned o = 0; o < 512u; o += 32u) {
            static const uint8_t k_lfn[9] = { 1, 3, 5, 7, 9, 14, 16, 18, 20 };
            const uint8_t *q = sec + o;
            unsigned k, first = 0, n = 0;
            int match = 1, ex = q[0] == 0xC1;

            if (s_short) {
                if (q[11] == 0x0F || memcmp(q, want, 11) != 0)
                    continue;
                first = o;
                n = 1u;                                  /* 8.3 entry */
            } else if (q[0] == 0xC1 && o >= 64u && sec[o - 64] == 0x85 && sec[o - 32] == 0xC0) {
                for (k = 0; k < 9u; k++)
                    match &= q[2 + 2 * k] == (uint8_t)want[k] && q[3 + 2 * k] == 0;
                first = o - 64u;
                n = sec[o - 63] + 1u;                    /* exFAT set */
            } else if (q[11] == 0x0F && (q[0] & 0x3F) == 1u && o >= 96u) {
                for (k = 0; k < 9u; k++)
                    match &= q[k_lfn[k]] == (uint8_t)want[k] && q[k_lfn[k] + 1] == 0;
                first = o - 96u;
                n = 5u;                                  /* 4 LFN + short */
            } else {
                continue;
            }
            if (!match || first + 32u * n > 512u)
                continue;
            for (k = 0; k < n; k++) {
                if (ex)
                    sec[first + 32u * k] &= 0x7Fu;       /* in-use bit */
                else
                    sec[first + 32u * k] = 0xE5;
            }
            return fseek(s_img, at, SEEK_SET) == 0 && fwrite(sec, 1, 512, s_img) == 512;
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    char p[128], m[160];
    unsigned i, worst, cold, after;
    uint32_t total = 0, got = 0;
    int ok;

    if (argc != 2 || (s_img = fopen(argv[1], "r+b")) == NULL) {
        fprintf(stderr, "usage: test_fs_lookup <image>\n");
        return 2;
    }
    if (mount() != 0) {
        printf("  FAIL: mount\n");
        return 1;
    }
    printf("test_fs_lookup: %s\n", fs_target_type(1));
    if (strcmp(fs_target_type(1), "exFAT") != 0) {
        s_short = 1;
        NFILES = NMAX;
    }
    memset(s_blk, 'L', sizeof s_blk);

    CHECK(fs_target_mkdir("/SD/D") == FS_OK, "mkdir /SD/D");
    CHECK(fs_target_file_create("/SD/LOG", 4096u) == FS_OK, "create /SD/LOG");
    ok = 1;
    for (i = 0; i < NFILES; i++) {
        char text[16];

        path_of(p, sizeof p, i);
        snprintf(text, sizeof text, "file %u", i);
        ok &= fs_target_file_create(p, 512u) == FS_OK;
        ok &= fs_target_file_rewrite(p, text, (uint32_t)strlen(text)) == FS_OK;
    }
    CHECK(ok, s_short ? "200 files in /SD/D" : "60 files with 47-character names in /SD/D");

    /* Reference: one listing, cold lookup cost of the last file. */
    fs_target_unmount(1);
    CHECK(mount() == 0, "remount");
    list_ref();
    CHECK(s_nref == NFILES, "the listing has every file");
    path_of(p, sizeof p, NFILES - 1u);
    fs_target_unmount(1);
    (void)mount();
    s_reads = 0;
    CHECK(content_ok(p, NFILES - 1u), "the last file, cold");
    cold = s_reads;
    snprintf(m, sizeof m, "a cold lookup of the last file reads the folder (%u sectors)", cold);
    CHECK(cold > 2u * NEAR, m);

    /* Opens in folder order, each twice, with a write and a lookup in a
     * small folder (the LOG's) between them. */
    ok = 1;
    worst = 0;
    for (i = 0; i < NFILES; i++) {
        unsigned long sz;
        int k;

        path_of(p, sizeof p, i);
        for (k = 0; k < 2; k++) {
            unsigned before;

            ok &= log_append();
            ok &= fs_size_file("/SD/LOG", &sz) == FS_OK;
            before = s_reads;
            ok &= content_ok(p, i);
            if (i > 0 && s_reads - before > worst)
                worst = s_reads - before;
        }
    }
    CHECK(ok, "every file opened twice with writes between: right contents");
    snprintf(m, sizeof m, "each next lookup reads at most %u sectors (%u)", NEAR, worst);
    CHECK(worst <= NEAR, m);

    /* The same backwards: every lookup misses the hint and still finds. */
    ok = 1;
    for (i = NFILES; i-- > 0u;) {
        path_of(p, sizeof p, i);
        ok &= log_append() && content_ok(p, i);
    }
    CHECK(ok, "backwards (every lookup misses the hint): right contents");
    path_of(p, sizeof p, NFILES / 2u);
    (void)content_ok(p, NFILES / 2u);   /* the hint in the middle of D */
    s_reads = 0;
    CHECK(fs_open_read("/SD/D/Track 999 - missing.txt") == NULL, "a missing name is not found");
    snprintf(m, sizeof m, "and the folder is read once for it (%u sectors, cold %u)", s_reads, cold);
    CHECK(s_reads <= cold + 2u, m);

    /* Listing one entry per call with a write before each step. */
    ok = list_stepwise(1, &worst);
    CHECK(ok, "step-by-step listing with writes between: the same entries");
    snprintf(m, sizeof m, "each step reads at most %u sectors (%u)", NEAR, worst);
    CHECK(worst <= NEAR, m);

    /* A free slot before the cursor (a file deleted on a PC: its entries
     * marked free on the image, then a remount, as after USB storage), the
     * cursor at entry 30, then a new file that takes the slot: the listing
     * goes on with the entry that is 30th now. */
    {
        fs_dirent_t e;
        int hit = 0;

        fs_target_unmount(1);
        for (i = 3; i < 20u && !hit; i++)
            hit = raw_delete(i);
        CHECK(hit, "a file deleted on the image (raw)");
        CHECK(mount() == 0, "remount");
        list_ref();
        CHECK(s_nref == NFILES - 1u, "the listing has one file less");
        for (i = 0; i < 30u; i++)
            (void)fs_list_dir("/SD/D", i, &e, 1, &got, NULL);
        CHECK(fs_target_file_create("/SD/D/NEW.TXT", 512u) == FS_OK, "create /SD/D/NEW.TXT");
        list_ref();
        CHECK(s_nref == NFILES, "the listing has the new file");
        ok = 0;
        for (i = 0; i < 30u; i++)
            ok |= strcmp(s_ref[i].name, "NEW.TXT") == 0;
        CHECK(ok, "it took the free slot before the cursor");
        got = 0;
        CHECK(fs_list_dir("/SD/D", 30, &e, 1, &got, NULL) == 0 && got == 1 &&
              strcmp(e.name, s_ref[30].name) == 0,
              "the listing goes on with the entry that is 30th now");
        ok = 1;
        for (i = 31; i < s_nref; i++)
            ok &= fs_list_dir("/SD/D", i, &e, 1, &got, NULL) == 0 && got == 1 &&
                  strcmp(e.name, s_ref[i].name) == 0;
        CHECK(ok, "and to the end, nothing twice or lost");
        CHECK(fs_target_mkdir("/SD/D/Sub") == FS_OK, "mkdir /SD/D/Sub");
        list_ref();
        CHECK(s_nref == NFILES + 1u, "the listing has the new folder");
        ok = list_stepwise(1, &worst);
        CHECK(ok, "step-by-step listing after the mkdir: the same entries");
        {
            fs_file_t *f = fs_open_read("/SD/D/NEW.TXT");

            CHECK(f != NULL, "the new file is found");
            fs_close(f);
        }
    }

    /* Tracks of an album folder deep in a big /SD/M: each lookup walks M to
     * the album too. With a write and a small-folder lookup between the
     * opens, the folder hint keeps that walk short as well. */
    {
        unsigned nd = s_short ? 120u : 30u, a;
        char dir[96];

        ok = fs_target_mkdir("/SD/M") == FS_OK;
        for (a = 0; a < nd && ok; a++) {
            if (s_short)
                snprintf(dir, sizeof dir, "/SD/M/A%03u", a);
            else
                snprintf(dir, sizeof dir, "/SD/M/Album %02u - a generated folder name, 40 ch", a);
            ok = fs_target_mkdir(dir) == FS_OK;
        }
        for (i = 0; i < 5u && ok; i++) {
            char text[16];

            snprintf(p, sizeof p, "%s/T%u.TXT", dir, i);
            snprintf(text, sizeof text, "file %u", i);
            ok = fs_target_file_create(p, 512u) == FS_OK &&
                 fs_target_file_rewrite(p, text, (uint32_t)strlen(text)) == FS_OK;
        }
        CHECK(ok, "a big /SD/M with 5 tracks in its last album folder");
        fs_target_unmount(1);
        (void)mount();
        snprintf(p, sizeof p, "%s/T0.TXT", dir);
        s_reads = 0;
        CHECK(content_ok(p, 0u), "its first track, cold");
        cold = s_reads;
        worst = 0;
        ok = 1;
        for (i = 1; i < 5u; i++) {
            unsigned long sz;
            unsigned before;

            snprintf(p, sizeof p, "%s/T%u.TXT", dir, i);
            ok &= log_append() && fs_size_file("/SD/LOG", &sz) == FS_OK;
            before = s_reads;
            ok &= content_ok(p, i);
            if (s_reads - before > worst)
                worst = s_reads - before;
        }
        CHECK(ok, "the next tracks with writes between: right contents");
        snprintf(m, sizeof m, "each reads at most %u sectors (%u; cold %u)", NEAR, worst, cold);
        CHECK(worst <= NEAR && cold > 2u * NEAR, m);
    }

    /* A remount drops the hint: the same lookup reads as much as cold. */
    path_of(p, sizeof p, NFILES - 1u);
    (void)content_ok(p, NFILES - 1u);
    fs_target_unmount(1);
    (void)mount();
    s_reads = 0;
    CHECK(content_ok(p, NFILES - 1u), "the last file after a remount");
    after = s_reads;
    snprintf(m, sizeof m, "read from the folder's start after the remount (%u, cold %u)", after, cold);
    CHECK(after + 2u >= cold, m);

    /* A name that is not there, looked up from the hint in a folder of
     * several clusters whose last cluster is full (the walk ends at the end
     * of the chain, not at an end marker): "missing" for sure, so
     * fs_ensure_file() (which creates only after a walk read to the
     * folder's end) makes the file. */
    {
        unsigned long sz = 0;
        uint32_t got = 0, total = 0;
        fs_dirent_t e;

        for (i = 0; s_short && i < 300u; i++) {
            (void)fs_list_dir("/SD/D", 0, &e, 1, &got, &total);
            if (fs_target_dir_end == 'C')
                break;                  /* the last cluster is full */
            snprintf(m, sizeof m, "/SD/D/F%03u.TXT", i);
            (void)fs_target_file_create(m, 0u);
        }
        path_of(p, sizeof p, NFILES / 2u);
        (void)content_ok(p, NFILES / 2u);
        CHECK(fs_ensure_file("/SD/D/ENSURE.TXT", 512u, "x") == FS_OK &&
              fs_size_file("/SD/D/ENSURE.TXT", &sz) == FS_OK,
              "a missing name after a hinted lookup: created");
    }
    (void)total;

    fclose(s_img);
    printf("test_fs_lookup: %s\n", s_failures ? "FAILED" : "all passed");
    return s_failures ? 1 : 0;
}
