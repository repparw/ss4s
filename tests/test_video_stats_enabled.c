#define _POSIX_C_SOURCE 200809L
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ss4s.h"
#include "library.h"

static void sleep_us(long usec) {
    struct timespec ts = {.tv_sec = usec / 1000000L, .tv_nsec = (usec % 1000000L) * 1000L};
    nanosleep(&ts, NULL);
}

static int test_core_stats_gating(const char *driver) {
    SS4S_Config config = {.videoDriver = driver};
    SS4S_Init(0, NULL, &config);
    SS4S_PostInit(0, NULL);

    if (SS4S_GetVideoDriver() == NULL) {
        SS4S_Quit();
        fprintf(stderr, "Video driver '%s' unavailable, skipping\n", driver);
        return 127;
    }

    SS4S_Player *player = SS4S_PlayerOpen();
    assert(player != NULL);

    SS4S_VideoInfo info = {
        .codec = SS4S_VIDEO_H264,
        .width = 1280,
        .height = 720,
        .frameRateNumerator = 60,
        .frameRateDenominator = 1,
    };
    assert(SS4S_PlayerVideoOpen(player, &info) == SS4S_VIDEO_OPEN_OK);

    // Enabled by default; average skips the newest sample (existing behaviour), so report two
    assert(SS4S_VideoStatsIsEnabled(player));
    SS4S_VideoStatsReportFrame(player, 1000);
    SS4S_VideoStatsReportFrame(player, 1000);
    int latencyUs = 0;
    assert(SS4S_PlayerGetVideoLatency(player, 0, &latencyUs));
    assert(latencyUs == 1000);

    // Disabled: skip counter updates AND do not take player->mutex
    SS4S_PlayerSetVideoStatsEnabled(player, false);
    assert(!SS4S_VideoStatsIsEnabled(player));

    SS4S_MutexLock(player->mutex);
    uint32_t token = SS4S_VideoStatsBeginFrame(player);
    assert(token == SS4S_VIDEO_STATS_NO_TOKEN);
    SS4S_VideoStatsEndFrame(player, token);
    SS4S_VideoStatsReportFrame(player, 5000);
    SS4S_VideoStatsReportFrame(player, 5000);
    SS4S_MutexUnlock(player->mutex);

    // Re-enabling drops stale pre-disable samples
    SS4S_PlayerSetVideoStatsEnabled(player, true);
    assert(SS4S_VideoStatsIsEnabled(player));
    assert(!SS4S_PlayerGetVideoLatency(player, 0, &latencyUs));

    // New samples after re-enabling are recorded
    SS4S_VideoStatsReportFrame(player, 2500);
    SS4S_VideoStatsReportFrame(player, 2500);
    assert(SS4S_PlayerGetVideoLatency(player, 0, &latencyUs));
    assert(latencyUs == 2500);

    // NULL IsEnabled in full SS4S_LibraryContext defaults to enabled
    SS4S_LibraryContext compat_ctx;
    memset(&compat_ctx, 0, sizeof(compat_ctx));
    assert(SS4S_LibraryVideoStatsEnabled(&compat_ctx, player));

    SS4S_PlayerVideoClose(player);
    SS4S_PlayerClose(player);
    SS4S_Quit();
    return 0;
}

static int test_ndl_webos5_stats_gating(void) {
    setenv("APPID", "com.example.test", 1);
    SS4S_Config config = {.videoDriver = "ndl-webos5"};
    SS4S_Init(0, NULL, &config);
    SS4S_PostInit(0, NULL);

    if (SS4S_GetVideoDriver() == NULL) {
        SS4S_Quit();
        fprintf(stderr, "ndl-webos5 driver unavailable, skipping\n");
        return 127;
    }

    SS4S_Player *player = SS4S_PlayerOpen();
    assert(player != NULL);
    SS4S_PlayerSetVideoStatsEnabled(player, false);

    SS4S_VideoInfo info = {
        .codec = SS4S_VIDEO_H264,
        .width = 1920,
        .height = 1080,
        .frameRateNumerator = 60,
        .frameRateDenominator = 1,
    };
    assert(SS4S_PlayerVideoOpen(player, &info) == SS4S_VIDEO_OPEN_OK);

    unsigned char frame[16] = {0, 0, 0, 1, 0x65};
    int latencyUs = 0;

    // Feed frames while stats are disabled: no latency should be recorded
    for (int i = 0; i < 4; i++) {
        assert(SS4S_PlayerVideoFeed(player, frame, sizeof(frame),
                                    SS4S_VIDEO_FEED_DATA_FRAME_START | SS4S_VIDEO_FEED_DATA_FRAME_END) ==
               SS4S_VIDEO_FEED_OK);
        sleep_us(1000);
    }
    assert(!SS4S_PlayerGetVideoLatency(player, 0, &latencyUs));

    // Re-enable stats:
    // Frame 1 sets lastFrameTime (no stale delta from disabled period).
    // Frames 2 and 3 report two samples (average skips newest sample).
    SS4S_PlayerSetVideoStatsEnabled(player, true);
    assert(SS4S_PlayerVideoFeed(player, frame, sizeof(frame),
                                SS4S_VIDEO_FEED_DATA_FRAME_START | SS4S_VIDEO_FEED_DATA_FRAME_END) ==
           SS4S_VIDEO_FEED_OK);
    assert(!SS4S_PlayerGetVideoLatency(player, 0, &latencyUs));

    sleep_us(2000);
    assert(SS4S_PlayerVideoFeed(player, frame, sizeof(frame),
                                SS4S_VIDEO_FEED_DATA_FRAME_START | SS4S_VIDEO_FEED_DATA_FRAME_END) ==
           SS4S_VIDEO_FEED_OK);
    sleep_us(2000);
    assert(SS4S_PlayerVideoFeed(player, frame, sizeof(frame),
                                SS4S_VIDEO_FEED_DATA_FRAME_START | SS4S_VIDEO_FEED_DATA_FRAME_END) ==
           SS4S_VIDEO_FEED_OK);
    assert(SS4S_PlayerGetVideoLatency(player, 0, &latencyUs));
    assert(latencyUs > 0);
    assert(latencyUs < 500000); // Must not include the disabled period

    // Disable again and sleep, then re-enable: first frame must not report a stale spike
    SS4S_PlayerSetVideoStatsEnabled(player, false);
    assert(SS4S_PlayerVideoFeed(player, frame, sizeof(frame),
                                SS4S_VIDEO_FEED_DATA_FRAME_START | SS4S_VIDEO_FEED_DATA_FRAME_END) ==
           SS4S_VIDEO_FEED_OK);
    sleep_us(10000);
    SS4S_PlayerSetVideoStatsEnabled(player, true);
    assert(SS4S_PlayerVideoFeed(player, frame, sizeof(frame),
                                SS4S_VIDEO_FEED_DATA_FRAME_START | SS4S_VIDEO_FEED_DATA_FRAME_END) ==
           SS4S_VIDEO_FEED_OK);
    assert(!SS4S_PlayerGetVideoLatency(player, 0, &latencyUs));

    SS4S_PlayerVideoClose(player);
    SS4S_PlayerClose(player);
    SS4S_Quit();
    return 0;
}

int main(int argc, char *argv[]) {
    const char *driver = argc > 1 ? argv[1] : "dummy";
    if (strcmp(driver, "ndl-webos5") == 0) {
        return test_ndl_webos5_stats_gating();
    }
    return test_core_stats_gating(driver);
}
