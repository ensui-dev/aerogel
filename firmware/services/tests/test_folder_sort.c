/*
 * test_folder_sort.c — host test for the Files browser order (folder_sort.h).
 *
 * The host backend lists in readdir order, which is not alphabetical, so the
 * plain listing is a fair stand-in for a card a PC filled in random order.
 * Checks: folders first, case-insensitive natural order, paging, the order
 * stored in SORT.IDX and reused, a changed folder sorted again, the volume
 * list and a busy scratch region served in listing order.
 */
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "fs.h"
#include "fs_host.h"
#include "folder_sort.h"
#include "scratch.h"

static int s_checks;
static int s_failures;

#define CHECK(cond) do {                                                   \
    s_checks++;                                                            \
    if (!(cond)) {                                                         \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);             \
        s_failures++;                                                      \
    }                                                                      \
} while (0)

static void put(const char *path)
{
    fs_file_t *f = fs_open_write(path);

    if (f != 0) {
        (void)fs_write(f, "x", 1);
        fs_close(f);
    } else {
        printf("FAIL setup: cannot create %s\n", path);
    }
}

static const char *const k_sorted[] = {
    "alpha", "Beta", "zeta",                      /* folders first */
    "1 one.flac", "2 two.flac", "10 ten.flac",
    "apple.mp3", "Banana.mp3", "cherry.mp3",
};
#define N_SORTED (sizeof k_sorted / sizeof k_sorted[0])

/* SORT.IDX as the host backend stores it, whole: a visit that rewrote any
 * slot shows up as a difference. */
static unsigned char s_idx_a[FSORT_SLOTS * (512u + FSORT_MAX * 2u)];
static unsigned char s_idx_b[sizeof s_idx_a];

static void read_idx(unsigned char *buf)
{
    FILE *fp = fopen(".work/Internal/.rechord/SORT.IDX", "rb");

    CHECK(fp != NULL && fread(buf, 1, sizeof s_idx_a, fp) == sizeof s_idx_a);
    if (fp != NULL)
        fclose(fp);
}

/* FNV-1a of a path, the hash SORT.IDX picks slots by. */
static uint32_t path_hash(const char *s)
{
    uint32_t h = 2166136261u;

    while (*s != '\0') {
        h ^= (uint8_t)*s++;
        h *= 16777619u;
    }
    return h;
}

static fs_dirent_t s_page[12];
static uint16_t    s_raw[12];

/* The whole folder through fsort_list, `page` entries at a time. */
static int read_all(const char *dir, uint32_t page, char names[][32],
                    uint32_t *total, int *sorted)
{
    uint32_t pos = 0, got, k;

    *sorted = 1;
    do {
        int r = fsort_list(dir, pos, s_page, s_raw, page, &got, total);

        if (r < 0)
            return r;
        if (r == 0)
            *sorted = 0;
        for (k = 0; k < got; k++)
            snprintf(names[pos + k], 32, "%s", s_page[k].name);
        pos += got;
    } while (got > 0 && pos < *total);
    return (int)pos;
}

static void check_sorted(const char *dir, uint32_t page)
{
    char names[16][32];
    uint32_t total = 0, i;
    int sorted = 0;
    int n = read_all(dir, page, names, &total, &sorted);

    CHECK(sorted == 1);
    CHECK(n == (int)N_SORTED);
    CHECK(total == N_SORTED);
    for (i = 0; i < N_SORTED && i < (uint32_t)n; i++) {
        if (strcmp(names[i], k_sorted[i]) != 0)
            printf("  at %u: got '%s', want '%s'\n", (unsigned)i, names[i],
                   k_sorted[i]);
        CHECK(strcmp(names[i], k_sorted[i]) == 0);
    }
}

int main(void)
{
    static uint8_t work[SCRATCH_BYTES];
    unsigned long size = 0;
    uint32_t n = 0, got = 0, total = 0, i;
    fs_dirent_t one;

    (void)mkdir(".work", 0777);
    (void)mkdir(".work/Internal", 0777);
    (void)mkdir(".work/Internal/.rechord", 0777);
    (void)mkdir(".work/SD", 0777);
    (void)mkdir(".work/SD/Mix", 0777);
    fs_host_set_root(".work");

    /* Created in an order that is neither sorted nor reversed. */
    put("/SD/Mix/cherry.mp3");
    (void)mkdir(".work/SD/Mix/zeta", 0777);
    put("/SD/Mix/10 ten.flac");
    put("/SD/Mix/apple.mp3");
    (void)mkdir(".work/SD/Mix/alpha", 0777);
    put("/SD/Mix/2 two.flac");
    put("/SD/Mix/Banana.mp3");
    (void)mkdir(".work/SD/Mix/Beta", 0777);
    put("/SD/Mix/1 one.flac");

    /* First open sorts and stores; pages of 4 cover the page boundaries. */
    check_sorted("/SD/Mix", 4);
    CHECK(fs_size_file(FSORT_PATH, &size) == FS_OK);
    CHECK(size == (unsigned long)FSORT_SLOTS * (512u + FSORT_MAX * 2u));
    CHECK(scratch_owner() == SCRATCH_OWNER_NONE);

    /* raw[] names the entry's position in the plain listing. */
    CHECK(fsort_list("/SD/Mix", 3, s_page, s_raw, 1, &got, &total) == 1);
    CHECK(got == 1);
    CHECK(fs_list_dir("/SD/Mix", s_raw[0], &one, 1, &got, 0) == 0);
    CHECK(strcmp(one.name, "1 one.flac") == 0);

    /* Stored order reused: same result, page size 1 and 12. */
    check_sorted("/SD/Mix", 1);
    check_sorted("/SD/Mix", 12);

    /* fsort_order with the caller's memory gives the same order. */
    CHECK(fsort_order("/SD/Mix", work, sizeof work, &n) == 0);
    CHECK(n == N_SORTED);
    for (i = 0; i < n; i++) {
        CHECK(fs_list_dir("/SD/Mix", ((uint16_t *)(void *)work)[i], &one, 1,
                          &got, 0) == 0);
        CHECK(strcmp(one.name, k_sorted[i]) == 0);
    }

    /* A stored order for a folder that changed is not trusted: a new file
     * lands in its place, a removed one disappears. */
    put("/SD/Mix/Apricot.mp3");
    {
        char names[16][32];
        int sorted = 0;
        int r = read_all("/SD/Mix", 5, names, &total, &sorted);

        CHECK(r == (int)N_SORTED + 1);
        CHECK(sorted == 1);
        CHECK(strcmp(names[6], "apple.mp3") == 0);
        CHECK(strcmp(names[7], "Apricot.mp3") == 0);
        CHECK(strcmp(names[8], "Banana.mp3") == 0);
    }
    (void)remove(".work/SD/Mix/Apricot.mp3");
    check_sorted("/SD/Mix", 4);

    /* Two folders whose paths hash to the same slot both keep their order:
     * going back and forth between them rewrites nothing. */
    {
        char other[32];
        uint32_t want = path_hash("/SD/Mix") % FSORT_SLOTS, k = 0;

        do
            snprintf(other, sizeof other, "/SD/C%u", (unsigned)k++);
        while (path_hash(other) % FSORT_SLOTS != want);
        {
            char host[48], file[48];

            snprintf(host, sizeof host, ".work%s", other);
            (void)mkdir(host, 0777);
            snprintf(file, sizeof file, "%s/b.mp3", other);
            put(file);
            snprintf(file, sizeof file, "%s/a.mp3", other);
            put(file);
        }
        CHECK(fsort_list(other, 0, s_page, s_raw, 12, &got, &total) == 1);
        CHECK(got == 2 && strcmp(s_page[0].name, "a.mp3") == 0);
        check_sorted("/SD/Mix", 12);
        read_idx(s_idx_a);
        CHECK(fsort_list(other, 0, s_page, s_raw, 12, &got, &total) == 1);
        CHECK(got == 2 && strcmp(s_page[0].name, "a.mp3") == 0);
        read_idx(s_idx_b);
        CHECK(memcmp(s_idx_a, s_idx_b, sizeof s_idx_a) == 0);
        check_sorted("/SD/Mix", 4);
        read_idx(s_idx_b);
        CHECK(memcmp(s_idx_a, s_idx_b, sizeof s_idx_a) == 0);
    }

    /* The volume list is not a folder on the card: listing order. */
    CHECK(fsort_list("/", 0, s_page, s_raw, 12, &got, &total) == 0);
    CHECK(s_raw[0] == 0);

    /* Scratch busy (an index build): listing order, nothing claimed. */
    CHECK(scratch_claim(SCRATCH_OWNER_INDEX) != 0);
    CHECK(fsort_list("/SD/Mix", 0, s_page, s_raw, 12, &got, &total) == 0);
    CHECK(got == N_SORTED && total == N_SORTED);
    CHECK(s_raw[5] == 5);
    scratch_release(SCRATCH_OWNER_INDEX);

    /* A big folder compares a name prefix only: a number cut at the end of
     * the prefix must still sort after the numbers that fit ("Track 1000"
     * after "Track 999", not with "Track 100"). The prefix length is what
     * build() gives each key: the region after the order array and the
     * listing chunk (8 entries), shared by FSORT_MAX keys, minus the folder
     * flag and the NUL. */
    {
        uint32_t room = (SCRATCH_BYTES - FSORT_MAX * 2u -
                         8u * (uint32_t)sizeof(fs_dirent_t)) / FSORT_MAX - 2u;
        char fits[64] = "/SD/Big/Track ", cut[64] = "/SD/Big/Track 1";
        char path[64];
        size_t base = strlen("Track ");

        (void)mkdir(".work/SD/Big", 0777);
        for (i = base; i < room; i++)          /* "Track 99..9": just fits */
            strcat(fits, "9");
        for (i = base + 1; i <= room; i++)     /* "Track 100..0": one more */
            strcat(cut, "0");
        put(cut);
        put("/SD/Big/Track a");
        put(fits);
        put("/SD/Big/Track 5");
        for (i = 0; i < FSORT_MAX - 4u; i++) {
            snprintf(path, sizeof path, "/SD/Big/zz%04u", (unsigned)i);
            put(path);
        }
        CHECK(fsort_list("/SD/Big", 0, s_page, s_raw, 4, &got, &total) == 1);
        CHECK(got == 4 && total == FSORT_MAX);
        CHECK(strcmp(s_page[0].name, "Track 5") == 0);
        CHECK(strcmp(s_page[1].name, fits + strlen("/SD/Big/")) == 0);
        CHECK(strcmp(s_page[2].name, cut + strlen("/SD/Big/")) == 0);
        CHECK(strcmp(s_page[3].name, "Track a") == 0);
    }

    /* A number that starts exactly at the cut leaves no digit in the key:
     * no ':' then, and the character before the cut still counts
     * ("mm.. 12" before "mm..-x": ' ' < '-'). */
    {
        uint32_t room = (SCRATCH_BYTES - FSORT_MAX * 2u -
                         8u * (uint32_t)sizeof(fs_dirent_t)) / FSORT_MAX - 2u;
        char a[64] = "/SD/Big2/", b[64], path[64];

        (void)mkdir(".work/SD/Big2", 0777);
        for (i = 1; i < room; i++)
            strcat(a, "m");
        strcpy(b, a);
        strcat(a, " 12");
        strcat(b, "-x");
        put(b);
        put(a);
        for (i = 0; i < FSORT_MAX - 2u; i++) {
            snprintf(path, sizeof path, "/SD/Big2/zz%04u", (unsigned)i);
            put(path);
        }
        CHECK(fsort_list("/SD/Big2", 0, s_page, s_raw, 2, &got, &total) == 1);
        CHECK(strcmp(s_page[0].name, a + strlen("/SD/Big2/")) == 0);
        CHECK(strcmp(s_page[1].name, b + strlen("/SD/Big2/")) == 0);
    }

    /* Empty folder and a missing one. */
    (void)mkdir(".work/SD/Empty", 0777);
    CHECK(fsort_list("/SD/Empty", 0, s_page, s_raw, 12, &got, &total) == 1);
    CHECK(got == 0 && total == 0);
    CHECK(fsort_list("/SD/Nope", 0, s_page, s_raw, 12, &got, &total) < 0);
    CHECK(scratch_owner() == SCRATCH_OWNER_NONE);

    printf("test_folder_sort: %d checks, %d failures\n", s_checks, s_failures);
    return s_failures ? 1 : 0;
}
