/* Offline resource lifecycle test. Use a test-only include path:
 * cc -std=gnu11 -Wall -Wextra -Werror -Itests/lab/fake_ndl tests/lab/ndl_open.c -o ndl-test -pthread
 * Include the implementation to inject the resolved function table without exposing a test API in Hotaru. */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define HOTARU_HAVE_NDL 1
#include "../../src/media/ndl.c"

static int fail_at, last_stage, last_rc, last_width, last_height;
static char calls[24];
static unsigned used;
static stream_settings_t profile = { .codec = CODEC_H265, .width = 1920, .height = 1080, .fps = 60 };

static int record_call(char action, int stage) {
    assert(used + 1 < sizeof(calls));
    calls[used++] = action;
    calls[used] = 0;
    return stage == fail_at ? -7 : 0;
}

void log_msg(const char *fmt, ...) {
    if (strncmp(fmt, "HL connection ", 14)) return;
    char msg[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    int api;
    assert(sscanf(msg, "HL connection api=%d media_stage=%d rc=%d load_w=%d load_h=%d", &api, &last_stage, &last_rc,
                  &last_width, &last_height) == 5);
    assert(api == (int)g_api.kind);
}

void log_event(log_level_t level, const char *tag, const char *fmt, ...) {
    (void)level;
    (void)tag;
    (void)fmt;
}

static int init(const char *app_id, ResourceReleased cb) {
    assert(app_id && !cb);
    return record_call('I', MEDIA_INIT);
}
static int quit(void) { return record_call('Q', -1); }
static int load(NDL_DIRECTMEDIA_DATA_INFO_T *info, NDLMediaLoadCallback cb) {
    assert(cb && info->video.width == profile.width && info->video.height == profile.height);
    assert(info->video.type == (profile.codec == CODEC_H264 ? NDL_VIDEO_TYPE_H264 : NDL_VIDEO_TYPE_H265));
    assert(info->audio.pcm.sampleRate == 48000);
    return record_call('L', MEDIA_V2_LOAD);
}
static int unload(void) { return record_call('U', -1); }

bool ndl_v1_load(void *lib) {
    (void)lib;
    return false;
}
int ndl_v1_video_open(int width, int height) {
    assert(width == profile.width && height == profile.height);
    return record_call('V', MEDIA_V1_VIDEO);
}
void ndl_v1_video_area(int x, int y, int w, int h) { assert(!x && !y && w == 1920 && h == 1080); }
void ndl_v1_video_close(void) { record_call('v', -1); }
int ndl_v1_audio_open(int channels, int hz) {
    assert(channels == 2 && hz == 48000);
    return record_call('A', MEDIA_V1_AUDIO);
}
void ndl_v1_audio_close(void) { record_call('a', -1); }
int ndl_v1_video_play(const void *data, unsigned len) {
    (void)data;
    (void)len;
    assert(0 && "submission after failed open");
    return -1;
}
int ndl_v1_audio_play(const void *data, unsigned len) { return ndl_v1_video_play(data, len); }

static void attempt(int failure, const char *expected) {
    used = 0;
    fail_at = failure;
    last_stage = -1;
    bool ok = ndl_open(&profile);
    assert(ok == (failure == 0));
    if (ok) {
        assert(ndl_open(&profile)); /* idempotent, no second acquisition */
        assert(last_rc == 0);
        if (g_api.kind == NDL_V2) assert(last_width == profile.width && last_height == profile.height);
    } else {
        assert(last_stage == failure && last_rc == -7);
        assert(!g.initialized && !g.loaded); /* cleanup happened before returning to the session */
        uint8_t byte = 1;
        assert(!ndl_push_video(&byte, 1, 0) && !ndl_push_audio(&byte, 1, 0));
    }
    ndl_close();
    ndl_close();
    assert(!g.initialized && !g.loaded && !strcmp(calls, expected));
}

int main(void) {
    assert(!ndl_open(&profile) && last_stage == MEDIA_API && last_rc == -1);
    g_api.common.init = init;
    g_api.common.quit = quit;
    g_api.kind = NDL_V1;
    profile.codec = CODEC_H264;
    attempt(MEDIA_INIT, "I");
    attempt(MEDIA_V1_VIDEO, "IVQ");
    attempt(MEDIA_V1_AUDIO, "IVAvQ");
    attempt(0, "IVAavQ");
    g_api.kind = NDL_V2;
    g_api.api.load = load;
    g_api.api.unload = unload;
    attempt(MEDIA_INIT, "I");
    attempt(MEDIA_V2_LOAD, "ILQ");
    attempt(0, "ILUQ");
    profile.codec = CODEC_H265;
    attempt(0, "ILUQ");
    profile.codec = CODEC_H265_HDR;
    attempt(0, "ILUQ");
    profile.width = 1280;
    profile.height = 720;
    attempt(0, "ILUQ");
    puts("NDL open failures, cleanup, reopen and unchanged load sizes passed");
    return 0;
}
