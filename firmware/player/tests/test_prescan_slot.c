/*
 * test_prescan_slot.c - the FLAC geometry slot behind ipc_b_set_prescan().
 *
 * The slot is filled when the AP opens a track and read at the next
 * OPEN/NEXT. A user skip and a cold start stop/start Core B in between, so
 * the geometry must survive until then (dropping it cost a ~0.65 s header
 * walk per skip on an AP30) and must never be handed out for another file.
 */
#include "test_util.h"
#include "prescan_slot.h"

int main(void)
{
    prescan_slot_t s = {{0, 0, 0}, 0, 0};
    codec_prescan_t a = {4096, 2, 180};
    codec_prescan_t b = {1152, 1, 0};
    const codec_prescan_t *g;

    TEST("prescan slot: empty");
    CHECK(prescan_slot_get(&s, "/SD/a.flac") == 0, "empty slot gives nothing");

    TEST("prescan slot: same file");
    prescan_slot_set(&s, &a, "/SD/a.flac");
    g = prescan_slot_get(&s, "/SD/a.flac");
    CHECK(g != 0, "geometry returned for the file it was read from");
    CHECK_EQI(g ? g->max_block : 0, 4096, "max block kept");
    CHECK_EQI(g ? g->channels : 0, 2, "channels kept");
    CHECK_EQI(g ? g->seektable_bytes : 0, 180, "seektable bytes kept");
    CHECK(prescan_slot_get(&s, "/SD/a.flac") != 0, "a second read still works");

    TEST("prescan slot: another file");
    CHECK(prescan_slot_get(&s, "/SD/b.flac") == 0, "other path gets nothing");
    CHECK(prescan_slot_get(&s, 0) == 0, "NULL path gets nothing");

    TEST("prescan slot: replace and clear");
    prescan_slot_set(&s, &b, "/SD/b.flac");
    g = prescan_slot_get(&s, "/SD/b.flac");
    CHECK_EQI(g ? g->max_block : 0, 1152, "new geometry replaces the old");
    CHECK(prescan_slot_get(&s, "/SD/a.flac") == 0, "old path no longer matches");
    prescan_slot_set(&s, 0, 0);
    CHECK(prescan_slot_get(&s, "/SD/b.flac") == 0, "NULL clears");
    prescan_slot_set(&s, &a, 0);
    CHECK(prescan_slot_get(&s, "/SD/a.flac") == 0, "no path stores nothing");

    if (failures == 0) {
        printf("test_prescan_slot: OK\n");
        return 0;
    }
    printf("test_prescan_slot: %d FAILURE(S)\n", failures);
    return failures;
}
