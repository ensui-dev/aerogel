/*
 * test_player_skip.c — an unplayable file must not kill playback.
 *
 * Two field regressions (BRNOMT-106, "format not supported" after 1-2 shuffled
 * tracks):
 *   1. A pre-open failure must be non-fatal: the current track keeps playing.
 *   2. At the boundary, advance_playlist() must skip the bad entry and play
 *      the next one instead of stopping with an error.
 */
#include "player.h"
#include "mock_codec.h"
#include "ipc_b_mock.h"
#include "ipc_b.h"
#include "playlist.h"
#include "test_util.h"

#include <stdio.h>
#include <string.h>

static const char *k_paths[] = { "a.mock", "b.mock", "c.mock" };

static int resolver(uint16_t idx, char *path, int cap)
{
    if (idx >= 3)
        return -1;
    snprintf(path, (size_t)cap, "%s", k_paths[idx]);
    return 0;
}

static void fresh_player(void)
{
    mock_codec_cfg_t cfg = {0};

    cfg.total_frames = 4096;         /* duration < 3 s: pre-open immediately */
    cfg.sample_rate = 44100;
    cfg.channels = 2;
    cfg.fail_at_frame = -1;
    strcpy(cfg.fail_open_match, "b.mock");   /* one bad file in the middle */
    mock_codec_configure(&cfg);

    ipc_b_mock_set_frames_per_tick(512);
    ipc_b_init();
    player_init();
    player_register_codec("mock", mock_codec_get());
    player_set_resolver(resolver);
}

static void drain_to_stop(unsigned max_iters)
{
    unsigned it = 0;

    while (player_get_state() == PLAYER_PLAYING && it < max_iters) {
        player_process();
        it++;
    }
}

/* AP-decodes path: the boundary opens b.mock, fails, skips to c.mock. */
static void test_skip_on_advance(void)
{
    uint16_t list[3] = { 0, 1, 2 };
    track_info_t ti;

    fresh_player();

    CHECK_EQI(player_play_list(list, 3, 0), PLAYER_OK, "skip: play list");
    CHECK_EQI(player_get_state(), PLAYER_PLAYING, "skip: A playing");

    drain_to_stop(200000);

    CHECK_EQI(player_get_state(), PLAYER_STOPPED,
              "skip: list ended without an error");
    CHECK_EQI(player_get_track(&ti), PLAYER_OK, "skip: track query");
    CHECK(strcmp(ti.path, "c.mock") == 0,
          "skip: unplayable B skipped, played C");
}

/* B-decodes path: pre-open B fails; A must keep playing (no ERROR), and the
 * B-EOF hand-off skips to C. */
static void test_preopen_failure_is_not_fatal(void)
{
    uint16_t list[3] = { 0, 1, 2 };
    track_info_t ti;

    fresh_player();
    ipc_b_mock_set_b_decodes(1);
    ipc_b_mock_set_b_eof(0);

    CHECK_EQI(player_play_list(list, 3, 0), PLAYER_OK, "preopen: play list");

    /* The mock reports a short track, so this pass pre-opens B and fails. */
    CHECK_EQI(player_process(), PLAYER_OK, "preopen: process");
    CHECK_EQI(player_get_state(), PLAYER_PLAYING,
              "preopen: bad next track does not stop playback");
    CHECK_EQI(player_get_track(&ti), PLAYER_OK, "preopen: still has A");
    CHECK(strcmp(ti.path, "a.mock") == 0, "preopen: A still current");
    CHECK(ipc_b_mock_preopen_path() != 0 &&
          strcmp(ipc_b_mock_preopen_path(), "b.mock") == 0,
          "preopen: ring pre-open still names B");

    /* B drains. The ring holds the unplayable B, and C was never pre-opened,
     * so the live hand-off MUST be refused (bfs_preopen_ready) and the player
     * falls back to the hard path — which still lands on C. */
    ipc_b_mock_set_b_eof(1);
    CHECK_EQI(player_process(), PLAYER_OK, "preopen: B EOF process");
    CHECK_EQI(ipc_b_next_count(), 0,
              "preopen: hand-off refused without a matching pre-open");
    CHECK_EQI(player_get_track(&ti), PLAYER_OK, "preopen: track query");
    CHECK(strcmp(ti.path, "c.mock") == 0, "preopen: skipped to C");
}

/* Core B refuses the next track after a rate change (its deferred hard
 * start fails, e.g. a Vorbis file too large for B's heap): the list goes on
 * with the next entry instead of ending in PLAYER_ERROR. */
static const char *k_rate_paths[] = { "a.mock", "b48k.mock", "c.mock" };

static int rate_resolver(uint16_t idx, char *path, int cap)
{
    if (idx >= 3)
        return -1;
    snprintf(path, (size_t)cap, "%s", k_rate_paths[idx]);
    return 0;
}

static void run_list(unsigned max_iters)
{
    unsigned it;

    for (it = 0; it < max_iters && player_get_state() == PLAYER_PLAYING; it++) {
        ipc_b_mock_set_b_eof(1);
        player_process();
    }
}

static void test_b_refuses_after_rate_change(void)
{
    uint16_t list[3] = { 0, 1, 2 };
    track_info_t ti;

    fresh_player();
    mock_codec_configure(0);            /* every file opens on the AP */
    player_set_resolver(rate_resolver);
    ipc_b_mock_set_b_decodes(1);
    ipc_b_mock_set_b_eof(0);
    ipc_b_mock_set_refuse("b48k");

    CHECK_EQI(player_play_list(list, 3, 0), PLAYER_OK, "refuse: play list");
    CHECK_EQI(player_process(), PLAYER_OK, "refuse: pre-open pass");
    ipc_b_mock_set_b_eof(1);
    CHECK_EQI(player_process(), PLAYER_OK, "refuse: A ends, B deferred");
    player_process();                   /* drained: the deferred start */
    CHECK_EQI(ipc_b_mock_refused_count(), 1, "refuse: B refused once");
    CHECK_EQI(player_get_state(), PLAYER_PLAYING,
              "refuse: the list goes on after the refused track");
    CHECK_EQI(player_get_track(&ti), PLAYER_OK, "refuse: track query");
    CHECK(strcmp(ti.path, "c.mock") == 0, "refuse: skipped to C");
}

/* Every later track refused, repeat all: the list stops after a bounded
 * number of tries instead of opening the files forever. */
static void test_all_refused_repeat_all_stops(void)
{
    uint16_t list[3] = { 0, 1, 2 };

    fresh_player();
    mock_codec_configure(0);
    player_set_resolver(rate_resolver);
    ipc_b_mock_set_b_decodes(1);
    ipc_b_mock_set_b_eof(0);
    player_set_repeat(PLAYLIST_REPEAT_ALL);

    CHECK_EQI(player_play_list(list, 3, 0), PLAYER_OK, "all: play list");
    ipc_b_mock_set_refuse(".mock");     /* A plays, then B refuses all */
    run_list(1000);
    CHECK(player_get_state() != PLAYER_PLAYING, "all: playback stopped");
    CHECK(ipc_b_mock_refused_count() >= 3 && ipc_b_mock_refused_count() <= 20,
          "all: a bounded number of tries");
    player_set_repeat(PLAYLIST_REPEAT_OFF);
}

int main(void)
{
    TEST("player skip unplayable");
    test_skip_on_advance();
    test_preopen_failure_is_not_fatal();
    test_b_refuses_after_rate_change();
    test_all_refused_repeat_all_stops();
    if (failures == 0) {
        printf("test_player_skip: OK\n");
        return 0;
    }
    printf("test_player_skip: %d FAILURE(S)\n", failures);
    return failures;
}
