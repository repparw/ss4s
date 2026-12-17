/* Unit and concurrency tests for webOS5 NDL audio driver (ndl_audio.c).
 *
 * Verifies:
 * 1. Passthrough 5.1 OpusHead (4 streams, 2 coupled, mapping {0,1,4,5,2,3})
 *    passes IsOpusPassthroughSupported and never enables opusFix or logs the
 *    re-encoding warning.
 * 2. Uncoupled 6-stream OpusHead enables opusFix and executes
 *    SS4S_NDLOpusFixProcess outside SS4S_NDL_webOS5_Lock so concurrent video
 *    or media threads can acquire SS4S_NDL_webOS5_Lock during transcoding.
 * 3. Concurrent FeedAudio, CloseAudio, OpenAudio, and SS4S_NDL_webOS5_Lock
 *    contention pass cleanly under ASan and TSan with zero races or UAFs. */

#include <assert.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ndl_common.h"
#include "opus_empty.h"
#include "opus_fix.h"

/* Globals expected by ndl_audio.c */
pthread_mutex_t SS4S_NDL_webOS5_Lock = PTHREAD_MUTEX_INITIALIZER;
const SS4S_LibraryContext *SS4S_NDL_webOS5_Lib = NULL;

static atomic_bool g_reencode_warn_logged = false;
static atomic_int g_opus_fix_create_calls = 0;
static atomic_int g_opus_fix_process_calls = 0;
static atomic_int g_audio_play_calls = 0;

/* Optional hook to block inside SS4S_NDLOpusFixProcess while another thread
 * acquires SS4S_NDL_webOS5_Lock, proving the lock is not held during transcode. */
static pthread_mutex_t g_hook_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_hook_cv = PTHREAD_COND_INITIALIZER;
static bool g_hook_enabled = false;
static bool g_in_opus_fix = false;
static bool g_release_opus_fix = false;

static void mock_log(SS4S_LogLevel level, const char *tag, const char *fmt, ...) {
    (void) tag;
    char buf[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (level == SS4S_LogLevelWarn && strstr(buf, "enabling re-encoding") != NULL) {
        atomic_store(&g_reencode_warn_logged, true);
    }
}

SS4S_LoggingFunction *SS4S_NDL_webOS5_Log = mock_log;

static const SS4S_LibraryContext g_mock_lib = {
    .Log = mock_log,
};

struct SS4S_OpusEmpty {
    int dummy;
};

struct SS4S_NDLOpusFix {
    uint8_t output[64];
    uint32_t magic;
};

SS4S_OpusEmpty *SS4S_OpusEmptyCreate(uint32_t channels, uint32_t streams, uint32_t coupled) {
    (void) channels;
    (void) streams;
    (void) coupled;
    return calloc(1, sizeof(SS4S_OpusEmpty));
}

void SS4S_OpusEmptyDestroy(SS4S_OpusEmpty *instance) {
    free(instance);
}

SS4S_NDLOpusFix *SS4S_NDLOpusFixCreate(const OpusConfig *config) {
    (void) config;
    atomic_fetch_add(&g_opus_fix_create_calls, 1);
    SS4S_NDLOpusFix *fix = calloc(1, sizeof(SS4S_NDLOpusFix));
    assert(fix != NULL);
    fix->magic = 0x5A5A5A5Au;
    return fix;
}

int SS4S_NDLOpusFixProcess(SS4S_NDLOpusFix *instance, const unsigned char *data, size_t size) {
    assert(instance != NULL);
    assert(instance->magic == 0x5A5A5A5Au);
    atomic_fetch_add(&g_opus_fix_process_calls, 1);

    pthread_mutex_lock(&g_hook_mu);
    if (g_hook_enabled) {
        g_in_opus_fix = true;
        pthread_cond_broadcast(&g_hook_cv);
        while (!g_release_opus_fix) {
            pthread_cond_wait(&g_hook_cv, &g_hook_mu);
        }
    }
    pthread_mutex_unlock(&g_hook_mu);

    size_t copy_len = size < sizeof(instance->output) ? size : sizeof(instance->output);
    memcpy(instance->output, data, copy_len);
    if (copy_len > 0) {
        instance->output[0] ^= 0xFFu;
    }
    return (int) copy_len;
}

const uint8_t *SS4S_NDLOpusFixGetBuffer(SS4S_NDLOpusFix *instance) {
    assert(instance != NULL);
    assert(instance->magic == 0x5A5A5A5Au);
    return instance->output;
}

void SS4S_NDLOpusFixDestroy(SS4S_NDLOpusFix *instance) {
    assert(instance != NULL);
    assert(instance->magic == 0x5A5A5A5Au);
    instance->magic = 0;
    free(instance);
}

int SS4S_NDL_webOS5_ReloadMedia(SS4S_PlayerContext *context) {
    context->mediaLoaded = true;
    return 0;
}

int SS4S_NDL_webOS5_UnloadMedia(SS4S_PlayerContext *context) {
    context->mediaLoaded = false;
    return 0;
}

uint64_t SS4S_NDL_webOS5_GetPts(const SS4S_PlayerContext *context) {
    (void) context;
    return 1234;
}

int SS4S_NDL_webOS5_Driver_PostInit(int argc, char *argv[]) {
    (void) argc;
    (void) argv;
    return 0;
}

void SS4S_NDL_webOS5_Driver_Quit(void) {}

static atomic_uint g_last_played_first_byte = 0;

int NDL_DirectAudioPlay(void *buffer, unsigned int size, long long pts) {
    (void) pts;
    atomic_fetch_add(&g_audio_play_calls, 1);
    if (size > 0 && buffer != NULL) {
        atomic_store(&g_last_played_first_byte, ((const unsigned char *) buffer)[0]);
    }
    return 0;
}

const char *NDL_DirectMediaGetError(void) {
    return "mock error";
}

/* Serialize an OpusHead matching moonlight-tv's opus_head_serialize(). */
static size_t build_opus_head(unsigned char *out, uint8_t channels, uint32_t sample_rate,
                              uint8_t streams, uint8_t coupled, const uint8_t *mapping) {
    unsigned char *p = out;
    memcpy(p, "OpusHead", 8);
    p += 8;
    *p++ = 1; /* version */
    *p++ = channels;
    *p++ = 0;
    *p++ = 0; /* pre-skip LE16 */
    p[0] = (unsigned char) (sample_rate & 0xFFu);
    p[1] = (unsigned char) ((sample_rate >> 8) & 0xFFu);
    p[2] = (unsigned char) ((sample_rate >> 16) & 0xFFu);
    p[3] = (unsigned char) ((sample_rate >> 24) & 0xFFu);
    p += 4;
    *p++ = 0;
    *p++ = 0; /* output gain LE16 */
    *p++ = 1; /* channel mapping family */
    *p++ = streams;
    *p++ = coupled;
    memcpy(p, mapping, channels);
    p += channels;
    return (size_t) (p - out);
}

static void init_context(SS4S_PlayerContext *ctx) {
    memset(ctx, 0, sizeof(*ctx));
    pthread_mutex_init(&ctx->opusFixLock, NULL);
}

static void deinit_context(SS4S_PlayerContext *ctx) {
    pthread_mutex_destroy(&ctx->opusFixLock);
}

static void test_51_passthrough_skips_opus_fix_and_warning(void) {
    atomic_store(&g_reencode_warn_logged, false);
    atomic_store(&g_opus_fix_create_calls, 0);
    atomic_store(&g_opus_fix_process_calls, 0);
    atomic_store(&g_audio_play_calls, 0);

    static const uint8_t passthrough_mapping[6] = {0, 1, 4, 5, 2, 3};
    unsigned char opus_head[32];
    size_t head_len = build_opus_head(opus_head, 6, 48000, 4, 2, passthrough_mapping);

    SS4S_PlayerContext ctx;
    init_context(&ctx);
    SS4S_AudioInfo info = {
        .codec = SS4S_AUDIO_OPUS,
        .sampleRate = 48000,
        .numOfChannels = 6,
        .codecData = opus_head,
        .codecDataLen = head_len,
    };
    SS4S_AudioInstance *inst = NULL;
    assert(SS4S_NDL_webOS5_AudioDriver.Open(&info, &inst, &ctx) == SS4S_AUDIO_OPEN_OK);
    assert(inst != NULL);
    assert(ctx.opusFix == NULL);
    assert(atomic_load(&g_opus_fix_create_calls) == 0);
    assert(!atomic_load(&g_reencode_warn_logged));

    unsigned char packet[8] = {0x42, 1, 2, 3, 4, 5, 6, 7};
    assert(SS4S_NDL_webOS5_AudioDriver.Feed(inst, packet, sizeof(packet)) == SS4S_AUDIO_FEED_OK);
    assert(atomic_load(&g_opus_fix_process_calls) == 0);
    assert(atomic_load(&g_audio_play_calls) == 1);
    assert(atomic_load(&g_last_played_first_byte) == 0x42u);

    SS4S_NDL_webOS5_AudioDriver.Close(inst);
    deinit_context(&ctx);
}

typedef struct {
    SS4S_AudioInstance *inst;
    SS4S_AudioFeedResult result;
} feed_once_ctx_t;

static void *feed_once_thread(void *arg) {
    feed_once_ctx_t *f = arg;
    unsigned char packet[8] = {0x12, 0x34, 0x56, 0x78, 0, 0, 0, 0};
    f->result = SS4S_NDL_webOS5_AudioDriver.Feed(f->inst, packet, sizeof(packet));
    return NULL;
}

static void test_opus_fix_runs_outside_ndl_lock(void) {
    atomic_store(&g_reencode_warn_logged, false);
    atomic_store(&g_opus_fix_create_calls, 0);
    atomic_store(&g_opus_fix_process_calls, 0);
    atomic_store(&g_audio_play_calls, 0);

    static const uint8_t uncoupled_mapping[6] = {0, 1, 2, 3, 4, 5};
    unsigned char opus_head[32];
    size_t head_len = build_opus_head(opus_head, 6, 48000, 6, 0, uncoupled_mapping);

    SS4S_PlayerContext ctx;
    init_context(&ctx);
    SS4S_AudioInfo info = {
        .codec = SS4S_AUDIO_OPUS,
        .sampleRate = 48000,
        .numOfChannels = 6,
        .codecData = opus_head,
        .codecDataLen = head_len,
    };
    SS4S_AudioInstance *inst = NULL;
    assert(SS4S_NDL_webOS5_AudioDriver.Open(&info, &inst, &ctx) == SS4S_AUDIO_OPEN_OK);
    assert(ctx.opusFix != NULL);
    assert(atomic_load(&g_opus_fix_create_calls) == 1);
    assert(atomic_load(&g_reencode_warn_logged));

    /* Arm hook so SS4S_NDLOpusFixProcess pauses mid-transcode. */
    pthread_mutex_lock(&g_hook_mu);
    g_hook_enabled = true;
    g_in_opus_fix = false;
    g_release_opus_fix = false;
    pthread_mutex_unlock(&g_hook_mu);

    feed_once_ctx_t feed_ctx = {.inst = inst, .result = SS4S_AUDIO_FEED_ERROR};
    pthread_t feeder;
    assert(pthread_create(&feeder, NULL, feed_once_thread, &feed_ctx) == 0);

    /* Wait until FeedAudio is inside SS4S_NDLOpusFixProcess. */
    pthread_mutex_lock(&g_hook_mu);
    while (!g_in_opus_fix) {
        pthread_cond_wait(&g_hook_cv, &g_hook_mu);
    }
    pthread_mutex_unlock(&g_hook_mu);

    /* SS4S_NDL_webOS5_Lock MUST be free while SS4S_NDLOpusFixProcess is running. */
    assert(pthread_mutex_trylock(&SS4S_NDL_webOS5_Lock) == 0);
    pthread_mutex_unlock(&SS4S_NDL_webOS5_Lock);

    /* Let SS4S_NDLOpusFixProcess complete. */
    pthread_mutex_lock(&g_hook_mu);
    g_release_opus_fix = true;
    g_hook_enabled = false;
    pthread_cond_broadcast(&g_hook_cv);
    pthread_mutex_unlock(&g_hook_mu);

    pthread_join(feeder, NULL);
    assert(feed_ctx.result == SS4S_AUDIO_FEED_OK);
    assert(atomic_load(&g_opus_fix_process_calls) == 1);
    assert(atomic_load(&g_audio_play_calls) == 1);
    assert(atomic_load(&g_last_played_first_byte) == (0x12u ^ 0xFFu));

    SS4S_NDL_webOS5_AudioDriver.Close(inst);
    deinit_context(&ctx);
}

typedef struct {
    SS4S_AudioInstance *inst;
    atomic_bool *stop;
} stress_ctx_t;

static void *stress_feeder(void *arg) {
    stress_ctx_t *s = arg;
    unsigned char packet[16] = {0x55, 1, 2, 3, 4, 5, 6, 7};
    while (!atomic_load(s->stop)) {
        SS4S_AudioFeedResult r = SS4S_NDL_webOS5_AudioDriver.Feed(s->inst, packet, sizeof(packet));
        assert(r == SS4S_AUDIO_FEED_OK || r == SS4S_AUDIO_FEED_NOT_READY);
    }
    return NULL;
}

static void *stress_video_lock(void *arg) {
    atomic_bool *stop = arg;
    while (!atomic_load(stop)) {
        pthread_mutex_lock(&SS4S_NDL_webOS5_Lock);
        pthread_mutex_unlock(&SS4S_NDL_webOS5_Lock);
    }
    return NULL;
}

static void test_concurrent_feed_and_close_with_opus_fix(void) {
    static const uint8_t uncoupled_mapping[6] = {0, 1, 2, 3, 4, 5};
    unsigned char opus_head[32];
    size_t head_len = build_opus_head(opus_head, 6, 48000, 6, 0, uncoupled_mapping);

    SS4S_PlayerContext ctx;
    init_context(&ctx);
    SS4S_AudioInfo info = {
        .codec = SS4S_AUDIO_OPUS,
        .sampleRate = 48000,
        .numOfChannels = 6,
        .codecData = opus_head,
        .codecDataLen = head_len,
    };
    SS4S_AudioInstance *inst = NULL;
    assert(SS4S_NDL_webOS5_AudioDriver.Open(&info, &inst, &ctx) == SS4S_AUDIO_OPEN_OK);

    atomic_bool stop = false;
    stress_ctx_t sctx = {.inst = inst, .stop = &stop};
    pthread_t feeders[4];
    pthread_t video;
    for (int i = 0; i < 4; i++) {
        assert(pthread_create(&feeders[i], NULL, stress_feeder, &sctx) == 0);
    }
    assert(pthread_create(&video, NULL, stress_video_lock, &stop) == 0);

    for (int iter = 0; iter < 50; iter++) {
        usleep(500);
        SS4S_NDL_webOS5_AudioDriver.Close(inst);
        usleep(200);
        assert(SS4S_NDL_webOS5_AudioDriver.Open(&info, &inst, &ctx) == SS4S_AUDIO_OPEN_OK);
    }

    atomic_store(&stop, true);
    for (int i = 0; i < 4; i++) {
        pthread_join(feeders[i], NULL);
    }
    pthread_join(video, NULL);

    SS4S_NDL_webOS5_AudioDriver.Close(inst);
    deinit_context(&ctx);
}

int main(void) {
    SS4S_NDL_webOS5_Lib = &g_mock_lib;

    test_51_passthrough_skips_opus_fix_and_warning();
    printf("test_51_passthrough_skips_opus_fix_and_warning: OK\n");
    test_opus_fix_runs_outside_ndl_lock();
    printf("test_opus_fix_runs_outside_ndl_lock: OK\n");
    test_concurrent_feed_and_close_with_opus_fix();
    printf("test_concurrent_feed_and_close_with_opus_fix: OK\n");
    return 0;
}
