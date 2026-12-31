/* Test-only shape for the fields accessed by ndl.c. Never used by the app or linked to a TV library. */
#pragma once

typedef void (*ResourceReleased)(void);
typedef void (*NDLMediaLoadCallback)(int, long long, const char *);
typedef struct {
    struct { int width, height, type; } video;
    struct {
        int type;
        struct { int type, format, channelMode, sampleRate; } pcm;
    } audio;
} NDL_DIRECTMEDIA_DATA_INFO_T;

enum {
    NDL_VIDEO_TYPE_H264,
    NDL_VIDEO_TYPE_H265,
    NDL_AUDIO_TYPE_PCM,
    NDL_DIRECTMEDIA_AUDIO_PCM_FORMAT_S16LE,
    NDL_DIRECTMEDIA_AUDIO_PCM_MODE_STEREO
};
#define NDL_DIRECTMEDIA_AUDIO_PCM_SAMPLE_RATE_OF(hz) (hz)
