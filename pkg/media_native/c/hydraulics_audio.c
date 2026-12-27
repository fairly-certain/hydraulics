#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#  define _DARWIN_C_SOURCE
#elif !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif

#include "hydraulics_audio.h"

#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__linux__)
#  include <sys/socket.h>
#  include <sys/un.h>
#  include <pipewire/pipewire.h>
#  include <spa/param/audio/format-utils.h>
#  include <spa/param/audio/raw.h>
#  include <spa/pod/builder.h>
#elif defined(__APPLE__)
#  include <AudioToolbox/AudioToolbox.h>
#  include <CoreAudio/CoreAudio.h>
#endif

#include <opus/opus.h>
#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_init.h>
#include <libavcodec/avcodec.h>
#include <libavcodec/codec_id.h>
#include <libavcodec/defs.h>
#include <libavcodec/packet.h>
#include <libavcodec/version_major.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
#include <libavutil/samplefmt.h>
#include <libavutil/version.h>

#define HYD_STR_HELPER(x) #x
#define HYD_STR(x)        HYD_STR_HELPER(x)

#define HYD_ADEC_MAX_SLOTS     32u
#define HYD_AOUT_MAX_SLOTS     16u
#define HYD_MAX_EXTRADATA_SIZE (16u * 1024u * 1024u)
#define HYD_MIN_RING_FRAMES    4096u
#define HYD_MAX_RING_FRAMES    262144u

static int hyd_load_sym(void *lib, const char *name, void *out_fn) {
    void *sym = dlsym(lib, name);
    if (sym == NULL) {
        return -1;
    }
    memcpy(out_fn, &sym, sizeof(void *));
    return 0;
}

#if defined(__APPLE__)
static void *hyd_dlopen_first(const char *const *candidates) {
    for (size_t i = 0; candidates[i] != NULL; i++) {
        void *lib = dlopen(candidates[i], RTLD_LAZY | RTLD_LOCAL);
        if (lib != NULL) {
            return lib;
        }
    }
    return NULL;
}

static void *hyd_dlopen_av_checked(const char *const *candidates,
                                   const char *ver_sym,
                                   unsigned expected_major) {
    for (size_t i = 0; candidates[i] != NULL; i++) {
        void *lib = dlopen(candidates[i], RTLD_LAZY | RTLD_LOCAL);
        if (lib == NULL) {
            continue;
        }
        unsigned (*ver_fn)(void) = NULL;
        if (hyd_load_sym(lib, ver_sym, &ver_fn) == 0 &&
            (ver_fn() >> 16) == expected_major) {
            return lib;
        }
        dlclose(lib);
    }
    return NULL;
}
#else
#  define HYD_OPUS_SONAME    "libopus.so.0"
#  define HYD_SDL3_SONAME    "libSDL3.so.0"
#  define HYD_AVCODEC_SONAME "libavcodec.so." HYD_STR(LIBAVCODEC_VERSION_MAJOR)
#  define HYD_AVUTIL_SONAME  "libavutil.so." HYD_STR(LIBAVUTIL_VERSION_MAJOR)
#endif

/* --------------------------------------------------------------------------
 * Dynamically loaded libopus.so.0
 * -------------------------------------------------------------------------- */

typedef OpusDecoder *(*hyd_opus_decoder_create_fn)(opus_int32 fs, int channels,
                                                   int *error);
typedef int (*hyd_opus_decode_fn)(OpusDecoder *st, const unsigned char *data,
                                  opus_int32 len, opus_int16 *pcm,
                                  int frame_size, int decode_fec);
typedef void (*hyd_opus_decoder_destroy_fn)(OpusDecoder *st);

typedef struct HydOpusApi {
    void *lib;
    bool ok;
    hyd_opus_decoder_create_fn decoder_create;
    hyd_opus_decode_fn decode;
    hyd_opus_decoder_destroy_fn decoder_destroy;
} HydOpusApi;

static pthread_once_t g_opus_once = PTHREAD_ONCE_INIT;
static HydOpusApi g_opus;

static void hyd_opus_init_once(void) {
#if defined(__APPLE__)
    static const char *const k_opus_candidates[] = {
        "/opt/homebrew/lib/libopus.0.dylib",
        "/opt/homebrew/lib/libopus.dylib",
        "/usr/local/lib/libopus.0.dylib",
        "/usr/local/lib/libopus.dylib",
        "libopus.0.dylib",
        "libopus.dylib",
        NULL,
    };
    void *lib = hyd_dlopen_first(k_opus_candidates);
#else
    void *lib = dlopen(HYD_OPUS_SONAME, RTLD_LAZY | RTLD_LOCAL);
#endif
    if (lib == NULL) {
        return;
    }
    if (hyd_load_sym(lib, "opus_decoder_create", &g_opus.decoder_create) != 0 ||
        hyd_load_sym(lib, "opus_decode", &g_opus.decode) != 0 ||
        hyd_load_sym(lib, "opus_decoder_destroy", &g_opus.decoder_destroy) != 0) {
        dlclose(lib);
        memset(&g_opus, 0, sizeof(g_opus));
        return;
    }
    g_opus.lib = lib;
    g_opus.ok = true;
}

static const HydOpusApi *hyd_opus_api(void) {
    pthread_once(&g_opus_once, hyd_opus_init_once);
    return g_opus.ok ? &g_opus : NULL;
}

/* --------------------------------------------------------------------------
 * Dynamically loaded libavcodec.so.<major> + libavutil.so.<major>
 * -------------------------------------------------------------------------- */

typedef unsigned (*hyd_av_version_fn)(void);
typedef const AVCodec *(*hyd_avcodec_find_decoder_fn)(enum AVCodecID id);
typedef AVCodecContext *(*hyd_avcodec_alloc_context3_fn)(const AVCodec *codec);
typedef int (*hyd_avcodec_open2_fn)(AVCodecContext *avctx, const AVCodec *codec,
                                    AVDictionary **options);
typedef int (*hyd_avcodec_send_packet_fn)(AVCodecContext *avctx,
                                          const AVPacket *avpkt);
typedef int (*hyd_avcodec_receive_frame_fn)(AVCodecContext *avctx,
                                            AVFrame *frame);
typedef void (*hyd_avcodec_free_context_fn)(AVCodecContext **avctx);
typedef AVPacket *(*hyd_av_packet_alloc_fn)(void);
typedef void (*hyd_av_packet_free_fn)(AVPacket **pkt);
typedef AVFrame *(*hyd_av_frame_alloc_fn)(void);
typedef void (*hyd_av_frame_free_fn)(AVFrame **frame);
typedef void (*hyd_av_frame_unref_fn)(AVFrame *frame);
typedef void *(*hyd_av_mallocz_fn)(size_t size);
typedef void (*hyd_av_freep_fn)(void *ptr);

typedef struct HydFfmpegApi {
    void *avcodec_lib;
    void *avutil_lib;
    bool ok;
    hyd_av_version_fn avcodec_version;
    hyd_av_version_fn avutil_version;
    hyd_avcodec_find_decoder_fn find_decoder;
    hyd_avcodec_alloc_context3_fn alloc_context3;
    hyd_avcodec_open2_fn open2;
    hyd_avcodec_send_packet_fn send_packet;
    hyd_avcodec_receive_frame_fn receive_frame;
    hyd_avcodec_free_context_fn free_context;
    hyd_av_packet_alloc_fn packet_alloc;
    hyd_av_packet_free_fn packet_free;
    hyd_av_frame_alloc_fn frame_alloc;
    hyd_av_frame_free_fn frame_free;
    hyd_av_frame_unref_fn frame_unref;
    hyd_av_mallocz_fn mallocz;
    hyd_av_freep_fn freep;
} HydFfmpegApi;

static pthread_once_t g_ff_once = PTHREAD_ONCE_INIT;
static HydFfmpegApi g_ff;
static _Atomic int32_t g_ff_loaded = 0;

static void hyd_ffmpeg_init_once(void) {
#if defined(__APPLE__)
    static const char *const k_avutil_candidates[] = {
        "libavutil." HYD_STR(LIBAVUTIL_VERSION_MAJOR) ".dylib",
        "/opt/homebrew/lib/libavutil." HYD_STR(LIBAVUTIL_VERSION_MAJOR) ".dylib",
        "/usr/local/lib/libavutil." HYD_STR(LIBAVUTIL_VERSION_MAJOR) ".dylib",
        "libavutil.dylib",
        "/opt/homebrew/lib/libavutil.dylib",
        "/usr/local/lib/libavutil.dylib",
        NULL,
    };
    static const char *const k_avcodec_candidates[] = {
        "libavcodec." HYD_STR(LIBAVCODEC_VERSION_MAJOR) ".dylib",
        "/opt/homebrew/lib/libavcodec." HYD_STR(LIBAVCODEC_VERSION_MAJOR) ".dylib",
        "/usr/local/lib/libavcodec." HYD_STR(LIBAVCODEC_VERSION_MAJOR) ".dylib",
        "libavcodec.dylib",
        "/opt/homebrew/lib/libavcodec.dylib",
        "/usr/local/lib/libavcodec.dylib",
        NULL,
    };
    void *avutil_lib = hyd_dlopen_av_checked(
        k_avutil_candidates, "avutil_version", LIBAVUTIL_VERSION_MAJOR);
    if (avutil_lib == NULL) {
        return;
    }
    void *avcodec_lib = hyd_dlopen_av_checked(
        k_avcodec_candidates, "avcodec_version", LIBAVCODEC_VERSION_MAJOR);
#else
    void *avutil_lib = dlopen(HYD_AVUTIL_SONAME, RTLD_LAZY | RTLD_LOCAL);
    if (avutil_lib == NULL) {
        return;
    }
    void *avcodec_lib = dlopen(HYD_AVCODEC_SONAME, RTLD_LAZY | RTLD_LOCAL);
#endif
    if (avcodec_lib == NULL) {
        dlclose(avutil_lib);
        return;
    }

    if (hyd_load_sym(avutil_lib, "avutil_version", &g_ff.avutil_version) != 0 ||
        hyd_load_sym(avutil_lib, "av_frame_alloc", &g_ff.frame_alloc) != 0 ||
        hyd_load_sym(avutil_lib, "av_frame_free", &g_ff.frame_free) != 0 ||
        hyd_load_sym(avutil_lib, "av_frame_unref", &g_ff.frame_unref) != 0 ||
        hyd_load_sym(avutil_lib, "av_mallocz", &g_ff.mallocz) != 0 ||
        hyd_load_sym(avutil_lib, "av_freep", &g_ff.freep) != 0 ||
        hyd_load_sym(avcodec_lib, "avcodec_version", &g_ff.avcodec_version) != 0 ||
        hyd_load_sym(avcodec_lib, "avcodec_find_decoder", &g_ff.find_decoder) != 0 ||
        hyd_load_sym(avcodec_lib, "avcodec_alloc_context3", &g_ff.alloc_context3) != 0 ||
        hyd_load_sym(avcodec_lib, "avcodec_open2", &g_ff.open2) != 0 ||
        hyd_load_sym(avcodec_lib, "avcodec_send_packet", &g_ff.send_packet) != 0 ||
        hyd_load_sym(avcodec_lib, "avcodec_receive_frame", &g_ff.receive_frame) != 0 ||
        hyd_load_sym(avcodec_lib, "avcodec_free_context", &g_ff.free_context) != 0 ||
        hyd_load_sym(avcodec_lib, "av_packet_alloc", &g_ff.packet_alloc) != 0 ||
        hyd_load_sym(avcodec_lib, "av_packet_free", &g_ff.packet_free) != 0) {
        dlclose(avcodec_lib);
        dlclose(avutil_lib);
        memset(&g_ff, 0, sizeof(g_ff));
        return;
    }

    if ((g_ff.avcodec_version() >> 16) != LIBAVCODEC_VERSION_MAJOR ||
        (g_ff.avutil_version() >> 16) != LIBAVUTIL_VERSION_MAJOR) {
        dlclose(avcodec_lib);
        dlclose(avutil_lib);
        memset(&g_ff, 0, sizeof(g_ff));
        return;
    }

    g_ff.avcodec_lib = avcodec_lib;
    g_ff.avutil_lib = avutil_lib;
    g_ff.ok = true;
    atomic_store_explicit(&g_ff_loaded, 1, memory_order_release);
}

static const HydFfmpegApi *hyd_ffmpeg_api(void) {
    pthread_once(&g_ff_once, hyd_ffmpeg_init_once);
    return g_ff.ok ? &g_ff : NULL;
}

int32_t hyd_audio_is_ffmpeg_loaded(void) {
    return atomic_load_explicit(&g_ff_loaded, memory_order_acquire) ? 1 : 0;
}

/* --------------------------------------------------------------------------
 * Dynamically loaded libSDL3.so.0 audio API
 * -------------------------------------------------------------------------- */

typedef bool (*hyd_sdl_init_subsystem_fn)(SDL_InitFlags flags);
typedef void (*hyd_sdl_quit_subsystem_fn)(SDL_InitFlags flags);
typedef SDL_InitFlags (*hyd_sdl_was_init_fn)(SDL_InitFlags flags);
typedef void (*hyd_sdl_quit_fn)(void);
typedef SDL_AudioStream *(*hyd_sdl_open_audio_device_stream_fn)(
    SDL_AudioDeviceID devid, const SDL_AudioSpec *spec,
    SDL_AudioStreamCallback callback, void *userdata);
typedef SDL_AudioDeviceID (*hyd_sdl_get_audio_stream_device_fn)(
    SDL_AudioStream *stream);
typedef bool (*hyd_sdl_resume_audio_device_fn)(SDL_AudioDeviceID devid);
typedef bool (*hyd_sdl_put_audio_stream_data_fn)(SDL_AudioStream *stream,
                                                 const void *buf, int len);
typedef int (*hyd_sdl_get_audio_stream_queued_fn)(SDL_AudioStream *stream);
typedef void (*hyd_sdl_destroy_audio_stream_fn)(SDL_AudioStream *stream);

typedef struct HydSdlAudioApi {
    void *lib;
    bool ok;
    hyd_sdl_init_subsystem_fn init_subsystem;
    hyd_sdl_quit_subsystem_fn quit_subsystem;
    hyd_sdl_was_init_fn was_init;
    hyd_sdl_quit_fn quit;
    hyd_sdl_open_audio_device_stream_fn open_device_stream;
    hyd_sdl_get_audio_stream_device_fn get_stream_device;
    hyd_sdl_resume_audio_device_fn resume_device;
    hyd_sdl_put_audio_stream_data_fn put_stream_data;
    hyd_sdl_get_audio_stream_queued_fn get_stream_queued;
    hyd_sdl_destroy_audio_stream_fn destroy_stream;
} HydSdlAudioApi;

static pthread_once_t g_sdl_audio_once = PTHREAD_ONCE_INIT;
static HydSdlAudioApi g_sdl_audio;
static _Atomic int32_t g_sdl_audio_loaded = 0;

static void hyd_sdl_audio_init_once(void) {
#if defined(__APPLE__)
    static const char *const k_sdl3_candidates[] = {
        "/opt/homebrew/lib/libSDL3.0.dylib",
        "/opt/homebrew/lib/libSDL3.dylib",
        "/usr/local/lib/libSDL3.0.dylib",
        "/usr/local/lib/libSDL3.dylib",
        "libSDL3.0.dylib",
        "libSDL3.dylib",
        NULL,
    };
    void *lib = hyd_dlopen_first(k_sdl3_candidates);
#else
    void *lib = dlopen(HYD_SDL3_SONAME, RTLD_LAZY | RTLD_LOCAL);
#endif
    if (lib == NULL) {
        return;
    }
    if (hyd_load_sym(lib, "SDL_InitSubSystem", &g_sdl_audio.init_subsystem) != 0 ||
        hyd_load_sym(lib, "SDL_QuitSubSystem", &g_sdl_audio.quit_subsystem) != 0 ||
        hyd_load_sym(lib, "SDL_WasInit", &g_sdl_audio.was_init) != 0 ||
        hyd_load_sym(lib, "SDL_Quit", &g_sdl_audio.quit) != 0 ||
        hyd_load_sym(lib, "SDL_OpenAudioDeviceStream", &g_sdl_audio.open_device_stream) != 0 ||
        hyd_load_sym(lib, "SDL_GetAudioStreamDevice", &g_sdl_audio.get_stream_device) != 0 ||
        hyd_load_sym(lib, "SDL_ResumeAudioDevice", &g_sdl_audio.resume_device) != 0 ||
        hyd_load_sym(lib, "SDL_PutAudioStreamData", &g_sdl_audio.put_stream_data) != 0 ||
        hyd_load_sym(lib, "SDL_GetAudioStreamQueued", &g_sdl_audio.get_stream_queued) != 0 ||
        hyd_load_sym(lib, "SDL_DestroyAudioStream", &g_sdl_audio.destroy_stream) != 0) {
        dlclose(lib);
        memset(&g_sdl_audio, 0, sizeof(g_sdl_audio));
        return;
    }
    g_sdl_audio.lib = lib;
    g_sdl_audio.ok = true;
    atomic_store_explicit(&g_sdl_audio_loaded, 1, memory_order_release);
}

static const HydSdlAudioApi *hyd_sdl_audio_api(void) {
    pthread_once(&g_sdl_audio_once, hyd_sdl_audio_init_once);
    return g_sdl_audio.ok ? &g_sdl_audio : NULL;
}

int32_t hyd_audio_is_sdl3_loaded(void) {
    return atomic_load_explicit(&g_sdl_audio_loaded, memory_order_acquire) ? 1 : 0;
}

/* --------------------------------------------------------------------------
 * Audio decoder implementation (hyd_adec_*)
 * -------------------------------------------------------------------------- */

typedef struct HydAdecCtx {
    uint32_t codec_id;
    pthread_mutex_t op_lock;

    OpusDecoder *opus_dec;

#if defined(__APPLE__)
    bool use_audiotoolbox;
    AudioConverterRef ca_conv;
    UInt32 ca_in_rate;
    UInt32 ca_in_channels;
    UInt32 ca_frames_per_packet;
    int16_t *ca_out_pcm;
    size_t ca_out_cap_frames;
#endif

    const HydFfmpegApi *ff;
    const AVCodec *avcodec;
    AVCodecContext *avctx;
    AVPacket *avpkt;
    AVFrame *avframe;
    uint8_t *pkt_buf;
    size_t pkt_cap;

    int16_t *staging_pcm;
    size_t staging_cap_frames;
    size_t staging_read_frames;
    size_t staging_write_frames;
} HydAdecCtx;

typedef struct HydAdecSlot {
    uint64_t handle;
    bool in_use;
    bool closing;
    uint32_t active_ops;
    HydAdecCtx *ctx;
} HydAdecSlot;

static pthread_mutex_t g_adec_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_adec_cond = PTHREAD_COND_INITIALIZER;
static uint64_t g_adec_next_gen = 1u;
static HydAdecSlot g_adec_slots[HYD_ADEC_MAX_SLOTS];

static uint64_t hyd_make_handle(uint64_t *next_gen, uint32_t slot_idx) {
    uint64_t gen = *next_gen;
    *next_gen = (gen == 0x0000FFFFFFFFFFFFULL) ? 1u : (gen + 1u);
    return (gen << 16u) | (uint64_t)(slot_idx + 1u);
}

static HydAdecCtx *hyd_adec_acquire(uint64_t handle, uint32_t *out_slot) {
    if (handle == 0u) {
        return NULL;
    }
    uint32_t slot_idx = (uint32_t)((handle & 0xFFFFu) - 1u);
    if (slot_idx >= HYD_ADEC_MAX_SLOTS) {
        return NULL;
    }
    pthread_mutex_lock(&g_adec_lock);
    HydAdecSlot *slot = &g_adec_slots[slot_idx];
    if (!slot->in_use || slot->closing || slot->handle != handle || slot->ctx == NULL) {
        pthread_mutex_unlock(&g_adec_lock);
        return NULL;
    }
    slot->active_ops += 1u;
    HydAdecCtx *ctx = slot->ctx;
    pthread_mutex_unlock(&g_adec_lock);
    *out_slot = slot_idx;
    return ctx;
}

static void hyd_adec_release(uint32_t slot_idx) {
    pthread_mutex_lock(&g_adec_lock);
    HydAdecSlot *slot = &g_adec_slots[slot_idx];
    if (slot->active_ops > 0u) {
        slot->active_ops -= 1u;
        if (slot->active_ops == 0u && slot->closing) {
            pthread_cond_broadcast(&g_adec_cond);
        }
    }
    pthread_mutex_unlock(&g_adec_lock);
}

static int16_t hyd_f32_to_s16(float sample) {
    if (!(sample == sample)) {
        return 0;
    }
    if (sample >= 1.0f) {
        return 32767;
    }
    if (sample <= -1.0f) {
        return -32768;
    }
    long v = lrintf(sample * 32767.0f);
    if (v > 32767L) {
        return 32767;
    }
    if (v < -32768L) {
        return -32768;
    }
    return (int16_t)v;
}

static int16_t hyd_s32_to_s16(int32_t sample) {
    return (int16_t)(sample / 65536);
}

static int hyd_convert_frame_range(const AVFrame *frame, int start_frame,
                                   int count, int16_t *dst) {
    if (count <= 0) {
        return 0;
    }
    int channels = frame->ch_layout.nb_channels;
    if (channels <= 0) {
        return -1;
    }
    uint8_t *const *planes =
        (frame->extended_data != NULL) ? frame->extended_data : frame->data;
    if (planes == NULL || planes[0] == NULL) {
        return -1;
    }

    switch ((enum AVSampleFormat)frame->format) {
    case AV_SAMPLE_FMT_FLTP: {
        const float *l = (const float *)planes[0];
        const float *r = (channels >= 2 && planes[1] != NULL)
                             ? (const float *)planes[1]
                             : l;
        for (int i = 0; i < count; i++) {
            int idx = start_frame + i;
            dst[i * 2] = hyd_f32_to_s16(l[idx]);
            dst[i * 2 + 1] = hyd_f32_to_s16(r[idx]);
        }
        return 0;
    }
    case AV_SAMPLE_FMT_FLT: {
        const float *src = (const float *)planes[0];
        for (int i = 0; i < count; i++) {
            size_t base = (size_t)(start_frame + i) * (size_t)channels;
            float lv = src[base];
            float rv = (channels >= 2) ? src[base + 1u] : lv;
            dst[i * 2] = hyd_f32_to_s16(lv);
            dst[i * 2 + 1] = hyd_f32_to_s16(rv);
        }
        return 0;
    }
    case AV_SAMPLE_FMT_S16: {
        const int16_t *src = (const int16_t *)planes[0];
        if (channels == 2) {
            memcpy(dst, src + (size_t)start_frame * 2u,
                   (size_t)count * HYD_AUDIO_FRAME_BYTES);
            return 0;
        }
        for (int i = 0; i < count; i++) {
            size_t base = (size_t)(start_frame + i) * (size_t)channels;
            int16_t lv = src[base];
            int16_t rv = (channels >= 2) ? src[base + 1u] : lv;
            dst[i * 2] = lv;
            dst[i * 2 + 1] = rv;
        }
        return 0;
    }
    case AV_SAMPLE_FMT_S16P: {
        const int16_t *l = (const int16_t *)planes[0];
        const int16_t *r = (channels >= 2 && planes[1] != NULL)
                               ? (const int16_t *)planes[1]
                               : l;
        for (int i = 0; i < count; i++) {
            int idx = start_frame + i;
            dst[i * 2] = l[idx];
            dst[i * 2 + 1] = r[idx];
        }
        return 0;
    }
    case AV_SAMPLE_FMT_S32: {
        const int32_t *src = (const int32_t *)planes[0];
        for (int i = 0; i < count; i++) {
            size_t base = (size_t)(start_frame + i) * (size_t)channels;
            int32_t lv = src[base];
            int32_t rv = (channels >= 2) ? src[base + 1u] : lv;
            dst[i * 2] = hyd_s32_to_s16(lv);
            dst[i * 2 + 1] = hyd_s32_to_s16(rv);
        }
        return 0;
    }
    case AV_SAMPLE_FMT_S32P: {
        const int32_t *l = (const int32_t *)planes[0];
        const int32_t *r = (channels >= 2 && planes[1] != NULL)
                               ? (const int32_t *)planes[1]
                               : l;
        for (int i = 0; i < count; i++) {
            int idx = start_frame + i;
            dst[i * 2] = hyd_s32_to_s16(l[idx]);
            dst[i * 2 + 1] = hyd_s32_to_s16(r[idx]);
        }
        return 0;
    }
    case AV_SAMPLE_FMT_U8: {
        const uint8_t *src = planes[0];
        for (int i = 0; i < count; i++) {
            size_t base = (size_t)(start_frame + i) * (size_t)channels;
            int16_t lv = (int16_t)(((int)src[base] - 128) * 256);
            int16_t rv = (channels >= 2)
                             ? (int16_t)(((int)src[base + 1u] - 128) * 256)
                             : lv;
            dst[i * 2] = lv;
            dst[i * 2 + 1] = rv;
        }
        return 0;
    }
    case AV_SAMPLE_FMT_U8P: {
        const uint8_t *l = planes[0];
        const uint8_t *r = (channels >= 2 && planes[1] != NULL) ? planes[1] : l;
        for (int i = 0; i < count; i++) {
            int idx = start_frame + i;
            dst[i * 2] = (int16_t)(((int)l[idx] - 128) * 256);
            dst[i * 2 + 1] = (int16_t)(((int)r[idx] - 128) * 256);
        }
        return 0;
    }
    default:
        return -1;
    }
}

static size_t hyd_staging_drain(HydAdecCtx *ctx, int16_t *pcm_out,
                                size_t max_frames) {
    size_t avail = ctx->staging_write_frames - ctx->staging_read_frames;
    if (avail == 0u || max_frames == 0u) {
        return 0u;
    }
    size_t take = (avail < max_frames) ? avail : max_frames;
    memcpy(pcm_out, ctx->staging_pcm + ctx->staging_read_frames * HYD_AUDIO_CHANNELS,
           take * HYD_AUDIO_FRAME_BYTES);
    ctx->staging_read_frames += take;
    if (ctx->staging_read_frames == ctx->staging_write_frames) {
        ctx->staging_read_frames = 0u;
        ctx->staging_write_frames = 0u;
    }
    return take;
}

static int hyd_staging_reserve(HydAdecCtx *ctx, size_t add, int16_t **out_dst) {
    size_t queued = ctx->staging_write_frames - ctx->staging_read_frames;
    if (ctx->staging_read_frames > 0u && queued > 0u) {
        memmove(ctx->staging_pcm,
                ctx->staging_pcm + ctx->staging_read_frames * HYD_AUDIO_CHANNELS,
                queued * HYD_AUDIO_FRAME_BYTES);
        ctx->staging_read_frames = 0u;
        ctx->staging_write_frames = queued;
    } else if (queued == 0u) {
        ctx->staging_read_frames = 0u;
        ctx->staging_write_frames = 0u;
    }

    if (add > SIZE_MAX - ctx->staging_write_frames) {
        return HYD_AUDIO_ERR_FAILED;
    }
    size_t need = ctx->staging_write_frames + add;
    if (need > ctx->staging_cap_frames) {
        size_t new_cap = (ctx->staging_cap_frames == 0u) ? 4096u : ctx->staging_cap_frames;
        while (new_cap < need) {
            if (new_cap > SIZE_MAX / 2u) {
                return HYD_AUDIO_ERR_FAILED;
            }
            new_cap *= 2u;
        }
        int16_t *new_buf = (int16_t *)realloc(ctx->staging_pcm,
                                              new_cap * HYD_AUDIO_FRAME_BYTES);
        if (new_buf == NULL) {
            return HYD_AUDIO_ERR_FAILED;
        }
        ctx->staging_pcm = new_buf;
        ctx->staging_cap_frames = new_cap;
    }
    *out_dst = ctx->staging_pcm + ctx->staging_write_frames * HYD_AUDIO_CHANNELS;
    return 0;
}

static int hyd_staging_append_frame(HydAdecCtx *ctx, const AVFrame *frame,
                                    int start_frame, int count) {
    if (count <= 0) {
        return 0;
    }
    size_t add = (size_t)count;
    int16_t *dst = NULL;
    int rc = hyd_staging_reserve(ctx, add, &dst);
    if (rc < 0) {
        return rc;
    }
    if (hyd_convert_frame_range(frame, start_frame, count, dst) != 0) {
        return HYD_AUDIO_ERR_FAILED;
    }
    ctx->staging_write_frames += add;
    return 0;
}

#if defined(__APPLE__)
#  define HYD_CA_ERR_NO_MORE_DATA ((OSStatus)0x6879644Eu) /* 'hydN' */

static int hyd_staging_append_s16(HydAdecCtx *ctx, const int16_t *src,
                                  size_t count) {
    if (count == 0u) {
        return 0;
    }
    int16_t *dst = NULL;
    int rc = hyd_staging_reserve(ctx, count, &dst);
    if (rc < 0) {
        return rc;
    }
    memcpy(dst, src, count * HYD_AUDIO_FRAME_BYTES);
    ctx->staging_write_frames += count;
    return 0;
}

typedef struct HydBitReader {
    const uint8_t *data;
    size_t len;
    size_t bit_pos;
} HydBitReader;

static bool hyd_br_read(HydBitReader *br, uint32_t bits, uint32_t *out) {
    if (bits == 0u || bits > 32u) {
        return false;
    }
    if (br->len > SIZE_MAX / 8u || br->bit_pos > br->len * 8u ||
        (size_t)bits > br->len * 8u - br->bit_pos) {
        return false;
    }
    uint32_t val = 0u;
    for (uint32_t i = 0u; i < bits; i++) {
        size_t pos = br->bit_pos + (size_t)i;
        uint32_t bit = (uint32_t)((br->data[pos >> 3u] >> (7u - (pos & 7u))) & 1u);
        val = (val << 1u) | bit;
    }
    br->bit_pos += (size_t)bits;
    *out = val;
    return true;
}

static bool hyd_asc_read_freq(HydBitReader *br, uint32_t *out_rate) {
    static const uint32_t k_freq_table[13] = {
        96000u, 88200u, 64000u, 48000u, 44100u, 32000u, 24000u,
        22050u, 16000u, 12000u, 11025u, 8000u, 7350u,
    };
    uint32_t idx = 0u;
    if (!hyd_br_read(br, 4u, &idx)) {
        return false;
    }
    if (idx == 0x0Fu) {
        uint32_t rate = 0u;
        if (!hyd_br_read(br, 24u, &rate) || rate == 0u || rate > 192000u) {
            return false;
        }
        *out_rate = rate;
        return true;
    }
    if (idx < 13u) {
        *out_rate = k_freq_table[idx];
        return true;
    }
    return false;
}

typedef struct HydAacAscInfo {
    uint32_t aot;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t frames_per_packet;
} HydAacAscInfo;

static bool hyd_parse_aac_asc(const uint8_t *extradata, size_t extradata_len,
                              HydAacAscInfo *out) {
    out->aot = 2u; /* AAC-LC */
    out->sample_rate = HYD_AUDIO_SAMPLE_RATE;
    out->channels = HYD_AUDIO_CHANNELS;
    out->frames_per_packet = 1024u;
    if (extradata == NULL || extradata_len == 0u) {
        return true;
    }

    HydBitReader br = { extradata, extradata_len, 0u };
    uint32_t aot = 0u;
    if (!hyd_br_read(&br, 5u, &aot) || aot == 0u) {
        return false;
    }
    if (aot == 31u) {
        uint32_t ext_aot = 0u;
        if (!hyd_br_read(&br, 6u, &ext_aot)) {
            return false;
        }
        aot = 32u + ext_aot;
    }

    uint32_t core_rate = 0u;
    if (!hyd_asc_read_freq(&br, &core_rate)) {
        return false;
    }

    uint32_t ch_cfg = 0u;
    if (!hyd_br_read(&br, 4u, &ch_cfg)) {
        return false;
    }
    uint32_t channels = HYD_AUDIO_CHANNELS;
    if (ch_cfg >= 1u && ch_cfg <= 6u) {
        channels = ch_cfg;
    } else if (ch_cfg == 7u) {
        channels = 8u;
    } else if (ch_cfg > 7u) {
        return false;
    }

    uint32_t out_rate = core_rate;
    uint32_t frames_per_pkt = 1024u;
    if (aot == 5u || aot == 29u) {
        frames_per_pkt = 2048u;
        uint32_t ext_rate = 0u;
        if (hyd_asc_read_freq(&br, &ext_rate)) {
            out_rate = ext_rate;
        } else if (core_rate <= 96000u) {
            out_rate = core_rate * 2u;
        }
    }

    out->aot = aot;
    out->sample_rate = out_rate;
    out->channels = channels;
    out->frames_per_packet = frames_per_pkt;
    return true;
}

static size_t hyd_esds_len_size(size_t len) {
    if (len < 0x80u) {
        return 1u;
    }
    if (len < 0x4000u) {
        return 2u;
    }
    if (len < 0x200000u) {
        return 3u;
    }
    return 4u;
}

static size_t hyd_esds_write_len(uint8_t *dst, size_t len) {
    size_t n = hyd_esds_len_size(len);
    for (size_t i = 0u; i < n; i++) {
        size_t shift = (n - 1u - i) * 7u;
        uint8_t b = (uint8_t)((len >> shift) & 0x7Fu);
        if (i + 1u < n) {
            b |= 0x80u;
        }
        dst[i] = b;
    }
    return n;
}

/* Builds an ISO 14496-1 ESDescriptor (starting at tag 0x03) wrapping an
 * ISO 14496-3 AudioSpecificConfig for kAudioConverterDecompressionMagicCookie. */
static uint8_t *hyd_build_aac_esds(const uint8_t *asc, size_t asc_len,
                                   size_t *out_len) {
    if (asc == NULL || asc_len == 0u || asc_len > 0x0FFFFFFFu) {
        return NULL;
    }
    size_t dsi_total = 1u + hyd_esds_len_size(asc_len) + asc_len;
    size_t dec_cfg_body = 13u + dsi_total;
    size_t dec_cfg_total = 1u + hyd_esds_len_size(dec_cfg_body) + dec_cfg_body;
    size_t sl_total = 3u;
    size_t es_body = 3u + dec_cfg_total + sl_total;
    size_t total = 1u + hyd_esds_len_size(es_body) + es_body;

    uint8_t *buf = (uint8_t *)malloc(total);
    if (buf == NULL) {
        return NULL;
    }
    size_t p = 0u;
    buf[p++] = 0x03u; /* ES_DescrTag */
    p += hyd_esds_write_len(buf + p, es_body);
    buf[p++] = 0x00u; /* ES_ID high */
    buf[p++] = 0x01u; /* ES_ID low */
    buf[p++] = 0x00u; /* flags */

    buf[p++] = 0x04u; /* DecoderConfigDescrTag */
    p += hyd_esds_write_len(buf + p, dec_cfg_body);
    buf[p++] = 0x40u; /* objectTypeIndication: Audio ISO/IEC 14496-3 */
    buf[p++] = 0x15u; /* streamType: audio (5 << 2) | 1 */
    buf[p++] = 0x00u; /* bufferSizeDB */
    buf[p++] = 0x00u;
    buf[p++] = 0x00u;
    buf[p++] = 0x00u; /* maxBitrate */
    buf[p++] = 0x00u;
    buf[p++] = 0x00u;
    buf[p++] = 0x00u;
    buf[p++] = 0x00u; /* avgBitrate */
    buf[p++] = 0x00u;
    buf[p++] = 0x00u;
    buf[p++] = 0x00u;

    buf[p++] = 0x05u; /* DecSpecificInfoTag */
    p += hyd_esds_write_len(buf + p, asc_len);
    memcpy(buf + p, asc, asc_len);
    p += asc_len;

    buf[p++] = 0x06u; /* SLConfigDescrTag */
    buf[p++] = 0x01u;
    buf[p++] = 0x02u; /* predefined: MP4 */

    *out_len = p;
    return buf;
}

static void hyd_strip_adts_if_present(const uint8_t *data, size_t len,
                                      const uint8_t **out_data,
                                      size_t *out_len) {
    *out_data = data;
    *out_len = len;
    if (len < 7u || data[0] != 0xFFu || (data[1] & 0xF0u) != 0xF0u ||
        (data[1] & 0x06u) != 0x00u) {
        return;
    }
    size_t header_len = ((data[1] & 0x01u) == 0u) ? 9u : 7u;
    size_t frame_len = (((size_t)(data[3] & 0x03u)) << 11u) |
                       ((size_t)data[4] << 3u) |
                       ((size_t)(data[5] >> 5u));
    if (frame_len > header_len && frame_len <= len) {
        *out_data = data + header_len;
        *out_len = frame_len - header_len;
    }
}

static int hyd_adec_create_ca_aac(const uint8_t *extradata,
                                  size_t extradata_len,
                                  AudioConverterRef *out_conv,
                                  HydAacAscInfo *out_info) {
    HydAacAscInfo info;
    if (!hyd_parse_aac_asc(extradata, extradata_len, &info)) {
        return -1;
    }

    AudioStreamBasicDescription in_asbd;
    memset(&in_asbd, 0, sizeof(in_asbd));
    in_asbd.mSampleRate = (Float64)info.sample_rate;
    in_asbd.mChannelsPerFrame = (UInt32)info.channels;
    in_asbd.mFramesPerPacket = (UInt32)info.frames_per_packet;
    if (info.aot == 5u) {
        in_asbd.mFormatID = kAudioFormatMPEG4AAC_HE;
        in_asbd.mFormatFlags = 0u;
    } else if (info.aot == 29u) {
        in_asbd.mFormatID = kAudioFormatMPEG4AAC_HE_V2;
        in_asbd.mFormatFlags = 0u;
    } else {
        in_asbd.mFormatID = kAudioFormatMPEG4AAC;
        in_asbd.mFormatFlags = (info.aot == 2u) ? kMPEG4Object_AAC_LC : 0u;
    }

    AudioStreamBasicDescription out_asbd;
    memset(&out_asbd, 0, sizeof(out_asbd));
    out_asbd.mSampleRate = (Float64)HYD_AUDIO_SAMPLE_RATE;
    out_asbd.mFormatID = kAudioFormatLinearPCM;
    out_asbd.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked;
    out_asbd.mBytesPerPacket = HYD_AUDIO_FRAME_BYTES;
    out_asbd.mFramesPerPacket = 1u;
    out_asbd.mBytesPerFrame = HYD_AUDIO_FRAME_BYTES;
    out_asbd.mChannelsPerFrame = HYD_AUDIO_CHANNELS;
    out_asbd.mBitsPerChannel = 16u;

    AudioConverterRef conv = NULL;
    OSStatus st = AudioConverterNew(&in_asbd, &out_asbd, &conv);
    if (st != noErr || conv == NULL) {
        return -1;
    }

    if (extradata != NULL && extradata_len > 0u) {
        size_t esds_len = 0u;
        uint8_t *esds = hyd_build_aac_esds(extradata, extradata_len, &esds_len);
        if (esds == NULL || esds_len > (size_t)UINT32_MAX) {
            free(esds);
            (void)AudioConverterDispose(conv);
            return -1;
        }
        st = AudioConverterSetProperty(conv,
                                       kAudioConverterDecompressionMagicCookie,
                                       (UInt32)esds_len, esds);
        free(esds);
        if (st != noErr) {
            (void)AudioConverterDispose(conv);
            return -1;
        }
    }

    if (info.channels == 1u && HYD_AUDIO_CHANNELS == 2u) {
        SInt32 ch_map[2] = { 0, 0 };
        st = AudioConverterSetProperty(conv, kAudioConverterChannelMap,
                                       (UInt32)sizeof(ch_map), ch_map);
        if (st != noErr) {
            (void)AudioConverterDispose(conv);
            return -1;
        }
    }

    *out_conv = conv;
    *out_info = info;
    return 0;
}

static int hyd_adec_open_audiotoolbox_aac(HydAdecCtx *ctx,
                                          const uint8_t *extradata,
                                          size_t extradata_len) {
    AudioConverterRef conv = NULL;
    HydAacAscInfo info;
    if (hyd_adec_create_ca_aac(extradata, extradata_len, &conv, &info) != 0) {
        return -1;
    }
    ctx->ca_conv = conv;
    ctx->ca_in_rate = (UInt32)info.sample_rate;
    ctx->ca_in_channels = (UInt32)info.channels;
    ctx->ca_frames_per_packet = (UInt32)info.frames_per_packet;
    ctx->use_audiotoolbox = true;
    return 0;
}

static int hyd_adec_reopen_audiotoolbox_aac(HydAdecCtx *ctx,
                                            const uint8_t *extradata,
                                            size_t extradata_len) {
    AudioConverterRef new_conv = NULL;
    HydAacAscInfo info;
    if (hyd_adec_create_ca_aac(extradata, extradata_len, &new_conv, &info) != 0) {
        return HYD_AUDIO_ERR_FAILED;
    }
    if (ctx->ca_conv != NULL) {
        (void)AudioConverterDispose(ctx->ca_conv);
    }
    ctx->ca_conv = new_conv;
    ctx->ca_in_rate = (UInt32)info.sample_rate;
    ctx->ca_in_channels = (UInt32)info.channels;
    ctx->ca_frames_per_packet = (UInt32)info.frames_per_packet;
    ctx->staging_read_frames = 0u;
    ctx->staging_write_frames = 0u;
    return 0;
}

typedef struct HydCaInputCtx {
    const uint8_t *data;
    UInt32 len;
    UInt32 channels;
    bool consumed;
    AudioStreamPacketDescription pkt_desc;
} HydCaInputCtx;

static OSStatus hyd_ca_input_cb(AudioConverterRef converter,
                                UInt32 *ioNumberDataPackets,
                                AudioBufferList *ioData,
                                AudioStreamPacketDescription **outDataPacketDescription,
                                void *inUserData) {
    (void)converter;
    HydCaInputCtx *in = (HydCaInputCtx *)inUserData;
    if (in == NULL || in->consumed || in->len == 0u) {
        *ioNumberDataPackets = 0u;
        if (outDataPacketDescription != NULL) {
            *outDataPacketDescription = NULL;
        }
        return HYD_CA_ERR_NO_MORE_DATA;
    }
    in->consumed = true;
    ioData->mNumberBuffers = 1u;
    ioData->mBuffers[0].mNumberChannels = in->channels;
    ioData->mBuffers[0].mDataByteSize = in->len;
    ioData->mBuffers[0].mData = (void *)(uintptr_t)in->data;
    *ioNumberDataPackets = 1u;
    if (outDataPacketDescription != NULL) {
        in->pkt_desc.mStartOffset = 0;
        in->pkt_desc.mVariableFramesInPacket = 0u;
        in->pkt_desc.mDataByteSize = in->len;
        *outDataPacketDescription = &in->pkt_desc;
    }
    return noErr;
}

/* Validates AudioConverterFillComplexBuffer status and output byte/packet counts.
 * Rejects any OSStatus other than noErr or HYD_CA_ERR_NO_MORE_DATA, and verifies
 * produced PCM frames against out_byte_size rather than trusting pre-filled capacity. */
int32_t hyd_audio_validate_ca_fill_result(OSStatus st, UInt32 out_packets,
                                          UInt32 out_byte_size, size_t dst_cap,
                                          size_t *out_frames) {
    if (out_frames == NULL) {
        return HYD_AUDIO_ERR_INVALID_ARG;
    }
    *out_frames = 0u;
    if (st != noErr && st != HYD_CA_ERR_NO_MORE_DATA) {
        return HYD_AUDIO_ERR_FAILED;
    }
    if ((size_t)out_packets > dst_cap) {
        return HYD_AUDIO_ERR_FAILED;
    }
    if (out_packets == 0u) {
        return 0;
    }
    if ((out_byte_size % HYD_AUDIO_FRAME_BYTES) != 0u) {
        return HYD_AUDIO_ERR_FAILED;
    }
    size_t byte_frames = (size_t)(out_byte_size / HYD_AUDIO_FRAME_BYTES);
    if (byte_frames > dst_cap || byte_frames != (size_t)out_packets) {
        return HYD_AUDIO_ERR_FAILED;
    }
    *out_frames = byte_frames;
    return 0;
}

static int32_t hyd_adec_decode_audiotoolbox_aac(HydAdecCtx *ctx,
                                                const uint8_t *data, size_t len,
                                                int16_t *pcm_out,
                                                uint32_t max_frames) {
    if (ctx->ca_conv == NULL) {
        return HYD_AUDIO_ERR_UNAVAILABLE;
    }
    size_t written = hyd_staging_drain(ctx, pcm_out, (size_t)max_frames);
    if (len == 0u) {
        return (int32_t)written;
    }

    const uint8_t *in_data = data;
    size_t in_len = len;
    hyd_strip_adts_if_present(data, len, &in_data, &in_len);
    if (in_len == 0u || in_len > (size_t)UINT32_MAX) {
        return (written > 0u) ? (int32_t)written : HYD_AUDIO_ERR_INVALID_ARG;
    }

    size_t chunk_frames = (ctx->ca_frames_per_packet > 0u)
                              ? (size_t)ctx->ca_frames_per_packet
                              : 1024u;
    if (ctx->ca_in_rate > 0u && ctx->ca_in_rate < HYD_AUDIO_SAMPLE_RATE) {
        uint64_t scaled = ((uint64_t)chunk_frames * (uint64_t)HYD_AUDIO_SAMPLE_RATE +
                           (uint64_t)ctx->ca_in_rate - 1u) /
                          (uint64_t)ctx->ca_in_rate;
        chunk_frames = (scaled > 16384u) ? 16384u : (size_t)scaled;
    }
    chunk_frames += 256u;
    if (chunk_frames < 2048u) {
        chunk_frames = 2048u;
    }

    HydCaInputCtx in_ctx;
    memset(&in_ctx, 0, sizeof(in_ctx));
    in_ctx.data = in_data;
    in_ctx.len = (UInt32)in_len;
    in_ctx.channels = (ctx->ca_in_channels > 0u) ? ctx->ca_in_channels : HYD_AUDIO_CHANNELS;
    in_ctx.consumed = false;

    for (int iter = 0; iter < 8; iter++) {
        size_t avail_out = ((size_t)max_frames > written)
                               ? ((size_t)max_frames - written)
                               : 0u;
        bool direct = (avail_out >= chunk_frames);
        int16_t *dst = NULL;
        size_t dst_cap = 0u;
        if (direct) {
            dst = pcm_out + written * HYD_AUDIO_CHANNELS;
            dst_cap = chunk_frames;
        } else {
            if (ctx->ca_out_cap_frames < chunk_frames) {
                int16_t *nbuf = (int16_t *)realloc(
                    ctx->ca_out_pcm, chunk_frames * HYD_AUDIO_FRAME_BYTES);
                if (nbuf == NULL) {
                    return (written > 0u) ? (int32_t)written : HYD_AUDIO_ERR_FAILED;
                }
                ctx->ca_out_pcm = nbuf;
                ctx->ca_out_cap_frames = chunk_frames;
            }
            dst = ctx->ca_out_pcm;
            dst_cap = chunk_frames;
        }

        UInt32 out_packets = (UInt32)dst_cap;
        AudioBufferList out_abl;
        out_abl.mNumberBuffers = 1u;
        out_abl.mBuffers[0].mNumberChannels = HYD_AUDIO_CHANNELS;
        out_abl.mBuffers[0].mDataByteSize = (UInt32)(dst_cap * HYD_AUDIO_FRAME_BYTES);
        out_abl.mBuffers[0].mData = dst;

        OSStatus st = AudioConverterFillComplexBuffer(
            ctx->ca_conv, hyd_ca_input_cb, &in_ctx, &out_packets, &out_abl, NULL);
        size_t got = 0u;
        int32_t val_rc = hyd_audio_validate_ca_fill_result(
            st, out_packets, out_abl.mBuffers[0].mDataByteSize, dst_cap, &got);
        if (val_rc < 0) {
            return val_rc;
        }
        if (got > 0u) {
            if (direct) {
                written += got;
            } else {
                size_t copy_n = (got < avail_out) ? got : avail_out;
                if (copy_n > 0u) {
                    memcpy(pcm_out + written * HYD_AUDIO_CHANNELS, dst,
                           copy_n * HYD_AUDIO_FRAME_BYTES);
                    written += copy_n;
                }
                if (copy_n < got) {
                    int s_rc = hyd_staging_append_s16(ctx,
                                                      dst + copy_n * HYD_AUDIO_CHANNELS,
                                                      got - copy_n);
                    if (s_rc < 0) {
                        return (written > 0u) ? (int32_t)written : s_rc;
                    }
                }
            }
        }

        if (st == HYD_CA_ERR_NO_MORE_DATA || got == 0u ||
            (in_ctx.consumed && got < dst_cap)) {
            break;
        }
    }

    return (int32_t)written;
}
#endif

static int hyd_adec_reopen_ffmpeg(HydAdecCtx *ctx, const uint8_t *extradata,
                                  size_t extradata_len) {
    const HydFfmpegApi *ff = ctx->ff;
    if (ff == NULL || ctx->avcodec == NULL) {
        return HYD_AUDIO_ERR_UNAVAILABLE;
    }
    if (ctx->avctx != NULL) {
        ff->free_context(&ctx->avctx);
    }
    ctx->staging_read_frames = 0u;
    ctx->staging_write_frames = 0u;

    AVCodecContext *avctx = ff->alloc_context3(ctx->avcodec);
    if (avctx == NULL) {
        return HYD_AUDIO_ERR_FAILED;
    }
    avctx->sample_rate = (int)HYD_AUDIO_SAMPLE_RATE;
    avctx->ch_layout.order = AV_CHANNEL_ORDER_NATIVE;
    avctx->ch_layout.nb_channels = (int)HYD_AUDIO_CHANNELS;
    avctx->ch_layout.u.mask = AV_CH_LAYOUT_STEREO;
    avctx->ch_layout.opaque = NULL;

    if (extradata != NULL && extradata_len > 0u) {
        uint8_t *extra = (uint8_t *)ff->mallocz(extradata_len + AV_INPUT_BUFFER_PADDING_SIZE);
        if (extra == NULL) {
            ff->free_context(&avctx);
            return HYD_AUDIO_ERR_FAILED;
        }
        memcpy(extra, extradata, extradata_len);
        avctx->extradata = extra;
        avctx->extradata_size = (int)extradata_len;
    }

    if (ff->open2(avctx, ctx->avcodec, NULL) < 0) {
        ff->free_context(&avctx);
        return HYD_AUDIO_ERR_FAILED;
    }
    ctx->avctx = avctx;
    return 0;
}

static void hyd_adec_destroy_ctx(HydAdecCtx *ctx) {
    if (ctx == NULL) {
        return;
    }
    if (ctx->opus_dec != NULL) {
        const HydOpusApi *opus = hyd_opus_api();
        if (opus != NULL) {
            opus->decoder_destroy(ctx->opus_dec);
        }
        ctx->opus_dec = NULL;
    }
#if defined(__APPLE__)
    if (ctx->ca_conv != NULL) {
        (void)AudioConverterDispose(ctx->ca_conv);
        ctx->ca_conv = NULL;
    }
    free(ctx->ca_out_pcm);
    ctx->ca_out_pcm = NULL;
#endif
    if (ctx->ff != NULL) {
        if (ctx->avctx != NULL) {
            ctx->ff->free_context(&ctx->avctx);
        }
        if (ctx->avpkt != NULL) {
            ctx->ff->packet_free(&ctx->avpkt);
        }
        if (ctx->avframe != NULL) {
            ctx->ff->frame_free(&ctx->avframe);
        }
    }
    free(ctx->pkt_buf);
    free(ctx->staging_pcm);
    pthread_mutex_destroy(&ctx->op_lock);
    free(ctx);
}

static int hyd_adec_drain_ffmpeg(HydAdecCtx *ctx, int16_t *pcm_out,
                                 size_t max_frames, size_t *io_written) {
    const HydFfmpegApi *ff = ctx->ff;
    while (true) {
        int rc = ff->receive_frame(ctx->avctx, ctx->avframe);
        if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) {
            return 0;
        }
        if (rc < 0) {
            ff->frame_unref(ctx->avframe);
            return HYD_AUDIO_ERR_FAILED;
        }

        int nb = ctx->avframe->nb_samples;
        if (nb > 0) {
            size_t avail_out = (max_frames > *io_written)
                                   ? (max_frames - *io_written)
                                   : 0u;
            int direct = ((size_t)nb < avail_out) ? nb : (int)avail_out;
            if (direct > 0) {
                if (hyd_convert_frame_range(
                        ctx->avframe, 0, direct,
                        pcm_out + (*io_written) * HYD_AUDIO_CHANNELS) != 0) {
                    ff->frame_unref(ctx->avframe);
                    return HYD_AUDIO_ERR_FAILED;
                }
                *io_written += (size_t)direct;
            }
            if (direct < nb) {
                int s_rc = hyd_staging_append_frame(ctx, ctx->avframe, direct,
                                                    nb - direct);
                if (s_rc < 0) {
                    ff->frame_unref(ctx->avframe);
                    return s_rc;
                }
            }
        }
        ff->frame_unref(ctx->avframe);
    }
}

uint64_t hyd_adec_open(uint32_t codec_id, const uint8_t *extradata,
                       size_t extradata_len) {
    if (extradata == NULL && extradata_len > 0u) {
        return 0u;
    }
    if (extradata_len > HYD_MAX_EXTRADATA_SIZE) {
        return 0u;
    }
    if (codec_id != HYD_AUDIO_OPUS && codec_id != HYD_AUDIO_RAW &&
        codec_id != HYD_AUDIO_AAC && codec_id != HYD_AUDIO_FLAC) {
        return 0u;
    }

    HydAdecCtx *ctx = (HydAdecCtx *)calloc(1u, sizeof(*ctx));
    if (ctx == NULL) {
        return 0u;
    }
    ctx->codec_id = codec_id;
    if (pthread_mutex_init(&ctx->op_lock, NULL) != 0) {
        free(ctx);
        return 0u;
    }

    if (codec_id == HYD_AUDIO_OPUS) {
        const HydOpusApi *opus = hyd_opus_api();
        if (opus == NULL) {
            hyd_adec_destroy_ctx(ctx);
            return 0u;
        }
        int err = OPUS_OK;
        ctx->opus_dec = opus->decoder_create((opus_int32)HYD_AUDIO_SAMPLE_RATE,
                                             (int)HYD_AUDIO_CHANNELS, &err);
        if (ctx->opus_dec == NULL || err != OPUS_OK) {
            hyd_adec_destroy_ctx(ctx);
            return 0u;
        }
    } else if (codec_id == HYD_AUDIO_AAC || codec_id == HYD_AUDIO_FLAC) {
        bool opened_native = false;
#if defined(__APPLE__)
        if (codec_id == HYD_AUDIO_AAC) {
            if (hyd_adec_open_audiotoolbox_aac(ctx, extradata, extradata_len) == 0) {
                opened_native = true;
            }
        }
#endif
        if (!opened_native) {
            const HydFfmpegApi *ff = hyd_ffmpeg_api();
            if (ff == NULL) {
                hyd_adec_destroy_ctx(ctx);
                return 0u;
            }
            ctx->ff = ff;
            enum AVCodecID ff_id = (codec_id == HYD_AUDIO_AAC)
                                       ? AV_CODEC_ID_AAC
                                       : AV_CODEC_ID_FLAC;
            ctx->avcodec = ff->find_decoder(ff_id);
            ctx->avpkt = ff->packet_alloc();
            ctx->avframe = ff->frame_alloc();
            if (ctx->avcodec == NULL || ctx->avpkt == NULL || ctx->avframe == NULL) {
                hyd_adec_destroy_ctx(ctx);
                return 0u;
            }
            if (hyd_adec_reopen_ffmpeg(ctx, extradata, extradata_len) != 0) {
                hyd_adec_destroy_ctx(ctx);
                return 0u;
            }
        }
    }

    pthread_mutex_lock(&g_adec_lock);
    uint64_t handle = 0u;
    for (uint32_t i = 0u; i < HYD_ADEC_MAX_SLOTS; i++) {
        if (!g_adec_slots[i].in_use) {
            handle = hyd_make_handle(&g_adec_next_gen, i);
            g_adec_slots[i].handle = handle;
            g_adec_slots[i].in_use = true;
            g_adec_slots[i].closing = false;
            g_adec_slots[i].active_ops = 0u;
            g_adec_slots[i].ctx = ctx;
            break;
        }
    }
    pthread_mutex_unlock(&g_adec_lock);

    if (handle == 0u) {
        hyd_adec_destroy_ctx(ctx);
        return 0u;
    }
    return handle;
}

int32_t hyd_adec_set_extradata(uint64_t handle, const uint8_t *extradata,
                               size_t extradata_len) {
    if (extradata == NULL && extradata_len > 0u) {
        return HYD_AUDIO_ERR_INVALID_ARG;
    }
    if (extradata_len > HYD_MAX_EXTRADATA_SIZE) {
        return HYD_AUDIO_ERR_INVALID_ARG;
    }
    uint32_t slot_idx = 0u;
    HydAdecCtx *ctx = hyd_adec_acquire(handle, &slot_idx);
    if (ctx == NULL) {
        return HYD_AUDIO_ERR_INVALID_HANDLE;
    }

    int32_t rc = 0;
    pthread_mutex_lock(&ctx->op_lock);
#if defined(__APPLE__)
    if (ctx->codec_id == HYD_AUDIO_AAC && ctx->use_audiotoolbox) {
        rc = hyd_adec_reopen_audiotoolbox_aac(ctx, extradata, extradata_len);
    } else
#endif
    if (ctx->codec_id == HYD_AUDIO_AAC || ctx->codec_id == HYD_AUDIO_FLAC) {
        rc = hyd_adec_reopen_ffmpeg(ctx, extradata, extradata_len);
    }
    pthread_mutex_unlock(&ctx->op_lock);
    hyd_adec_release(slot_idx);
    return rc;
}

int32_t hyd_adec_decode(uint64_t handle, const uint8_t *data, size_t len,
                        int16_t *pcm_out, uint32_t max_frames) {
    if (data == NULL || pcm_out == NULL || max_frames == 0u ||
        len > (size_t)INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE ||
        max_frames > (uint32_t)(INT_MAX / 2)) {
        return HYD_AUDIO_ERR_INVALID_ARG;
    }

    uint32_t slot_idx = 0u;
    HydAdecCtx *ctx = hyd_adec_acquire(handle, &slot_idx);
    if (ctx == NULL) {
        return HYD_AUDIO_ERR_INVALID_HANDLE;
    }

    int32_t result = 0;
    pthread_mutex_lock(&ctx->op_lock);

    if (ctx->codec_id == HYD_AUDIO_RAW) {
        if ((len % HYD_AUDIO_FRAME_BYTES) != 0u) {
            result = HYD_AUDIO_ERR_INVALID_ARG;
        } else {
            size_t frames = len / HYD_AUDIO_FRAME_BYTES;
            if (frames > (size_t)max_frames) {
                result = HYD_AUDIO_ERR_BUFFER_TOO_SMALL;
            } else {
                if (frames > 0u) {
                    memcpy(pcm_out, data, frames * HYD_AUDIO_FRAME_BYTES);
                }
                result = (int32_t)frames;
            }
        }
    } else if (ctx->codec_id == HYD_AUDIO_OPUS) {
        if (len == 0u) {
            result = 0;
        } else {
            const HydOpusApi *opus = hyd_opus_api();
            if (opus == NULL || ctx->opus_dec == NULL) {
                result = HYD_AUDIO_ERR_UNAVAILABLE;
            } else {
                int decoded = opus->decode(ctx->opus_dec, data, (opus_int32)len,
                                           pcm_out, (int)max_frames, 0);
                if (decoded == OPUS_BUFFER_TOO_SMALL) {
                    result = HYD_AUDIO_ERR_BUFFER_TOO_SMALL;
                } else if (decoded < 0) {
                    result = HYD_AUDIO_ERR_FAILED;
                } else if ((uint32_t)decoded > max_frames) {
                    result = HYD_AUDIO_ERR_BUFFER_TOO_SMALL;
                } else {
                    result = (int32_t)decoded;
                }
            }
        }
    } else if (ctx->codec_id == HYD_AUDIO_AAC || ctx->codec_id == HYD_AUDIO_FLAC) {
#if defined(__APPLE__)
        if (ctx->codec_id == HYD_AUDIO_AAC && ctx->use_audiotoolbox) {
            result = hyd_adec_decode_audiotoolbox_aac(ctx, data, len,
                                                      pcm_out, max_frames);
            goto done;
        }
#endif
        if (ctx->avctx == NULL || ctx->ff == NULL) {
            result = HYD_AUDIO_ERR_UNAVAILABLE;
        } else {
            size_t written = hyd_staging_drain(ctx, pcm_out, (size_t)max_frames);
            if (len == 0u) {
                int d_rc = hyd_adec_drain_ffmpeg(ctx, pcm_out, (size_t)max_frames,
                                                 &written);
                result = (d_rc < 0 && written == 0u) ? d_rc : (int32_t)written;
            } else {
                size_t need = len + AV_INPUT_BUFFER_PADDING_SIZE;
                if (need > ctx->pkt_cap) {
                    uint8_t *new_buf = (uint8_t *)realloc(ctx->pkt_buf, need);
                    if (new_buf == NULL) {
                        result = HYD_AUDIO_ERR_FAILED;
                        goto done;
                    }
                    ctx->pkt_buf = new_buf;
                    ctx->pkt_cap = need;
                }
                memcpy(ctx->pkt_buf, data, len);
                memset(ctx->pkt_buf + len, 0, AV_INPUT_BUFFER_PADDING_SIZE);

                ctx->avpkt->data = ctx->pkt_buf;
                ctx->avpkt->size = (int)len;
                int send_rc = ctx->ff->send_packet(ctx->avctx, ctx->avpkt);
                if (send_rc == AVERROR(EAGAIN)) {
                    int d_rc = hyd_adec_drain_ffmpeg(ctx, pcm_out,
                                                     (size_t)max_frames,
                                                     &written);
                    if (d_rc < 0) {
                        ctx->avpkt->data = NULL;
                        ctx->avpkt->size = 0;
                        result = d_rc;
                        goto done;
                    }
                    send_rc = ctx->ff->send_packet(ctx->avctx, ctx->avpkt);
                }
                ctx->avpkt->data = NULL;
                ctx->avpkt->size = 0;

                if (send_rc < 0 && send_rc != AVERROR(EAGAIN)) {
                    result = HYD_AUDIO_ERR_FAILED;
                } else {
                    int d_rc = hyd_adec_drain_ffmpeg(ctx, pcm_out,
                                                     (size_t)max_frames,
                                                     &written);
                    result = (d_rc < 0 && written == 0u)
                                 ? d_rc
                                 : (int32_t)written;
                }
            }
        }
    } else {
        result = HYD_AUDIO_ERR_INVALID_ARG;
    }

done:
    pthread_mutex_unlock(&ctx->op_lock);
    hyd_adec_release(slot_idx);
    return result;
}

void hyd_adec_close(uint64_t handle) {
    if (handle == 0u) {
        return;
    }
    uint32_t slot_idx = (uint32_t)((handle & 0xFFFFu) - 1u);
    if (slot_idx >= HYD_ADEC_MAX_SLOTS) {
        return;
    }

    pthread_mutex_lock(&g_adec_lock);
    HydAdecSlot *slot = &g_adec_slots[slot_idx];
    if (!slot->in_use || slot->closing || slot->handle != handle) {
        pthread_mutex_unlock(&g_adec_lock);
        return;
    }
    slot->closing = true;
    slot->handle = 0u;
    while (slot->active_ops > 0u) {
        pthread_cond_wait(&g_adec_cond, &g_adec_lock);
    }
    HydAdecCtx *ctx = slot->ctx;
    slot->ctx = NULL;
    slot->in_use = false;
    slot->closing = false;
    pthread_mutex_unlock(&g_adec_lock);

    hyd_adec_destroy_ctx(ctx);
}

/* --------------------------------------------------------------------------
 * Atomic lock-free SPSC ring buffer (single copy into ring -> RT copy out)
 * -------------------------------------------------------------------------- */

typedef struct HydSpscRing {
    int16_t *samples;
    uint32_t cap_frames;
    uint32_t mask;
    uint32_t start_threshold_frames;

    /* Producer-written atomics isolated on their own 64-byte cache line. */
    _Alignas(64) _Atomic uint64_t write_pos;
    _Atomic uint64_t frames_pushed;
    _Atomic uint64_t frames_dropped;

    /* Consumer-written atomics isolated on their own 64-byte cache line. */
    _Alignas(64) _Atomic uint64_t read_pos;
    _Atomic uint64_t frames_played;
    _Atomic uint64_t underrun_events;
    _Atomic uint64_t underrun_frames;
    bool rt_started;
} HydSpscRing;

static uint32_t hyd_calc_ring_cap_frames(uint32_t target_buffer_ms) {
    uint32_t ms = (target_buffer_ms == 0u) ? 50u : target_buffer_ms;
    if (ms < 5u) {
        ms = 5u;
    }
    if (ms > 2000u) {
        ms = 2000u;
    }
    uint64_t target_frames = ((uint64_t)HYD_AUDIO_SAMPLE_RATE * ms) / 1000u;
    uint64_t desired = target_frames * 2u;
    if (desired < HYD_MIN_RING_FRAMES) {
        desired = HYD_MIN_RING_FRAMES;
    }
    if (desired > HYD_MAX_RING_FRAMES) {
        desired = HYD_MAX_RING_FRAMES;
    }
    uint32_t cap = 1u;
    while ((uint64_t)cap < desired) {
        cap <<= 1u;
    }
    return cap;
}

static int hyd_spsc_init(HydSpscRing *ring, uint32_t cap_frames) {
    int16_t *samples = (int16_t *)calloc((size_t)cap_frames * HYD_AUDIO_CHANNELS,
                                         sizeof(int16_t));
    if (samples == NULL) {
        return -1;
    }
    ring->samples = samples;
    ring->cap_frames = cap_frames;
    ring->mask = cap_frames - 1u;
    ring->start_threshold_frames = 0u;
    ring->rt_started = false;
    atomic_init(&ring->write_pos, 0u);
    atomic_init(&ring->read_pos, 0u);
    atomic_init(&ring->frames_pushed, 0u);
    atomic_init(&ring->frames_played, 0u);
    atomic_init(&ring->frames_dropped, 0u);
    atomic_init(&ring->underrun_events, 0u);
    atomic_init(&ring->underrun_frames, 0u);
    return 0;
}

static uint32_t hyd_spsc_write(HydSpscRing *ring, const int16_t *pcm,
                               uint32_t frames) {
    uint64_t w = atomic_load_explicit(&ring->write_pos, memory_order_relaxed);
    uint64_t rd = atomic_load_explicit(&ring->read_pos, memory_order_acquire);
    uint64_t used = (w >= rd) ? (w - rd) : 0u;
    uint64_t free_frames = (used < (uint64_t)ring->cap_frames)
                               ? ((uint64_t)ring->cap_frames - used)
                               : 0u;
    uint32_t to_write = ((uint64_t)frames < free_frames)
                            ? frames
                            : (uint32_t)free_frames;

    if (to_write > 0u) {
        uint32_t offset = (uint32_t)(w & (uint64_t)ring->mask);
        uint32_t first = ring->cap_frames - offset;
        if (first > to_write) {
            first = to_write;
        }
        memcpy(ring->samples + (size_t)offset * HYD_AUDIO_CHANNELS, pcm,
               (size_t)first * HYD_AUDIO_FRAME_BYTES);
        uint32_t second = to_write - first;
        if (second > 0u) {
            memcpy(ring->samples, pcm + (size_t)first * HYD_AUDIO_CHANNELS,
                   (size_t)second * HYD_AUDIO_FRAME_BYTES);
        }
        atomic_store_explicit(&ring->write_pos, w + to_write,
                              memory_order_release);
        atomic_fetch_add_explicit(&ring->frames_pushed, to_write,
                                  memory_order_relaxed);
    }
    if (to_write < frames) {
        atomic_fetch_add_explicit(&ring->frames_dropped, frames - to_write,
                                  memory_order_relaxed);
    }
    return to_write;
}

#if defined(__linux__) || defined(__APPLE__)
static uint32_t hyd_calc_start_threshold_frames(uint32_t target_buffer_ms,
                                                uint32_t cap_frames) {
    if (target_buffer_ms == 0u) {
        /* Explicit 0 ms target disables startup prefill gate so playback never deadlocks. */
        return 0u;
    }
    uint64_t half_cap = (uint64_t)cap_frames / 2u;
    uint32_t gate_ms = (target_buffer_ms > 2000u) ? 2000u : target_buffer_ms;
    uint64_t gate64 = ((uint64_t)HYD_AUDIO_SAMPLE_RATE * (uint64_t)gate_ms) / 1000u;
    return (uint32_t)((gate64 < half_cap) ? gate64 : half_cap);
}

static void hyd_spsc_read_rt(HydSpscRing *ring, int16_t *dst,
                             uint32_t want_frames) {
    uint64_t rd = atomic_load_explicit(&ring->read_pos, memory_order_relaxed);
    uint64_t w = atomic_load_explicit(&ring->write_pos, memory_order_acquire);
    uint64_t avail = (w >= rd) ? (w - rd) : 0u;
    if (!ring->rt_started) {
        if (avail < (uint64_t)ring->start_threshold_frames) {
            memset(dst, 0, (size_t)want_frames * HYD_AUDIO_FRAME_BYTES);
            return;
        }
        ring->rt_started = true;
    }
    uint32_t to_read = ((uint64_t)want_frames < avail)
                           ? want_frames
                           : (uint32_t)avail;

    if (to_read > 0u) {
        uint32_t offset = (uint32_t)(rd & (uint64_t)ring->mask);
        uint32_t first = ring->cap_frames - offset;
        if (first > to_read) {
            first = to_read;
        }
        memcpy(dst, ring->samples + (size_t)offset * HYD_AUDIO_CHANNELS,
               (size_t)first * HYD_AUDIO_FRAME_BYTES);
        uint32_t second = to_read - first;
        if (second > 0u) {
            memcpy(dst + (size_t)first * HYD_AUDIO_CHANNELS, ring->samples,
                   (size_t)second * HYD_AUDIO_FRAME_BYTES);
        }
        atomic_store_explicit(&ring->read_pos, rd + to_read,
                              memory_order_release);
        atomic_fetch_add_explicit(&ring->frames_played, to_read,
                                  memory_order_relaxed);
    }
    if (to_read < want_frames) {
        uint32_t missing = want_frames - to_read;
        memset(dst + (size_t)to_read * HYD_AUDIO_CHANNELS, 0,
               (size_t)missing * HYD_AUDIO_FRAME_BYTES);
        atomic_fetch_add_explicit(&ring->underrun_events, 1u,
                                  memory_order_relaxed);
        atomic_fetch_add_explicit(&ring->underrun_frames, missing,
                                  memory_order_release);
    }
}
#endif

static uint32_t hyd_spsc_queued(const HydSpscRing *ring) {
    uint64_t w = atomic_load_explicit(&ring->write_pos, memory_order_acquire);
    uint64_t rd = atomic_load_explicit(&ring->read_pos, memory_order_acquire);
    if (w <= rd) {
        return 0u;
    }
    uint64_t q = w - rd;
    if (q > (uint64_t)ring->cap_frames) {
        return ring->cap_frames;
    }
    return (uint32_t)q;
}

/* --------------------------------------------------------------------------
 * Low-latency audio output implementation (hyd_aout_*)
 * -------------------------------------------------------------------------- */

typedef struct HydAoutCtx {
    uint32_t backend;
    pthread_mutex_t producer_lock;
    HydSpscRing ring;

#if defined(__linux__)
    struct pw_thread_loop *pw_loop;
    struct pw_stream *pw_stream;
    bool pw_loop_started;
    _Atomic int32_t pw_stream_error;
#elif defined(__APPLE__)
    AudioComponentInstance ca_unit;
    bool ca_initialized;
    bool ca_started;
#endif

    SDL_AudioStream *sdl_stream;
    bool sdl_audio_init;
    uint32_t sdl_max_queued_frames;
} HydAoutCtx;

typedef struct HydAoutSlot {
    uint64_t handle;
    bool in_use;
    bool closing;
    uint32_t active_ops;
    HydAoutCtx *ctx;
} HydAoutSlot;

static pthread_mutex_t g_aout_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_aout_cond = PTHREAD_COND_INITIALIZER;
static uint64_t g_aout_next_gen = 1u;
static HydAoutSlot g_aout_slots[HYD_AOUT_MAX_SLOTS];

#if defined(__linux__)
static pthread_mutex_t g_pw_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_pw_initialized = false;
static uint32_t g_pw_refs = 0u;

static void hyd_pw_acquire(void) {
    pthread_mutex_lock(&g_pw_lock);
    if (!g_pw_initialized) {
        pw_init(NULL, NULL);
        g_pw_initialized = true;
    }
    g_pw_refs += 1u;
    pthread_mutex_unlock(&g_pw_lock);
}

static void hyd_pw_release(void) {
    pthread_mutex_lock(&g_pw_lock);
    if (g_pw_refs > 0u) {
        g_pw_refs -= 1u;
    }
    pthread_mutex_unlock(&g_pw_lock);
}
#endif

static HydAoutCtx *hyd_aout_acquire(uint64_t handle, uint32_t *out_slot) {
    if (handle == 0u) {
        return NULL;
    }
    uint32_t slot_idx = (uint32_t)((handle & 0xFFFFu) - 1u);
    if (slot_idx >= HYD_AOUT_MAX_SLOTS) {
        return NULL;
    }
    pthread_mutex_lock(&g_aout_lock);
    HydAoutSlot *slot = &g_aout_slots[slot_idx];
    if (!slot->in_use || slot->closing || slot->handle != handle || slot->ctx == NULL) {
        pthread_mutex_unlock(&g_aout_lock);
        return NULL;
    }
    slot->active_ops += 1u;
    HydAoutCtx *ctx = slot->ctx;
    pthread_mutex_unlock(&g_aout_lock);
    *out_slot = slot_idx;
    return ctx;
}

static void hyd_aout_release(uint32_t slot_idx) {
    pthread_mutex_lock(&g_aout_lock);
    HydAoutSlot *slot = &g_aout_slots[slot_idx];
    if (slot->active_ops > 0u) {
        slot->active_ops -= 1u;
        if (slot->active_ops == 0u && slot->closing) {
            pthread_cond_broadcast(&g_aout_cond);
        }
    }
    pthread_mutex_unlock(&g_aout_lock);
}

#if defined(__linux__)
static void on_pw_state_changed(void *userdata, enum pw_stream_state old_state,
                                enum pw_stream_state state, const char *error) {
    (void)old_state;
    (void)error;
    HydAoutCtx *ctx = (HydAoutCtx *)userdata;
    if (state == PW_STREAM_STATE_ERROR) {
        atomic_store_explicit(&ctx->pw_stream_error, 1, memory_order_release);
    }
}

/* Realtime PipeWire audio callback: zero heap allocations, zero locks. */
static void on_pw_process(void *userdata) {
    HydAoutCtx *ctx = (HydAoutCtx *)userdata;
    struct pw_buffer *buf = pw_stream_dequeue_buffer(ctx->pw_stream);
    if (buf == NULL) {
        return;
    }
    if (buf->buffer == NULL || buf->buffer->n_datas < 1u) {
        (void)pw_stream_queue_buffer(ctx->pw_stream, buf);
        return;
    }
    struct spa_data *d = &buf->buffer->datas[0];
    if (d->data == NULL || d->chunk == NULL ||
        d->maxsize < HYD_AUDIO_FRAME_BYTES) {
        (void)pw_stream_queue_buffer(ctx->pw_stream, buf);
        return;
    }

    uint32_t max_frames = d->maxsize / HYD_AUDIO_FRAME_BYTES;
    uint32_t want_frames = max_frames;
    if (buf->requested > 0u && buf->requested < (uint64_t)want_frames) {
        want_frames = (uint32_t)buf->requested;
    }
    if (want_frames == 0u) {
        d->chunk->offset = 0u;
        d->chunk->stride = (int32_t)HYD_AUDIO_FRAME_BYTES;
        d->chunk->size = 0u;
        buf->size = 0u;
        (void)pw_stream_queue_buffer(ctx->pw_stream, buf);
        return;
    }

    hyd_spsc_read_rt(&ctx->ring, (int16_t *)d->data, want_frames);
    d->chunk->offset = 0u;
    d->chunk->stride = (int32_t)HYD_AUDIO_FRAME_BYTES;
    d->chunk->size = want_frames * HYD_AUDIO_FRAME_BYTES;
    buf->size = want_frames;
    (void)pw_stream_queue_buffer(ctx->pw_stream, buf);
}

static const struct pw_stream_events g_pw_stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_pw_state_changed,
    .process = on_pw_process,
};

int32_t hyd_aout_probe_pipewire(void) {
    const char *remote = getenv("PIPEWIRE_REMOTE");
    if (remote == NULL || remote[0] == '\0') {
        remote = "pipewire-0";
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;

    int written = 0;
    if (remote[0] == '/') {
        written = snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", remote);
    } else {
        const char *rt_dir = getenv("PIPEWIRE_RUNTIME_DIR");
        if (rt_dir == NULL || rt_dir[0] == '\0') {
            rt_dir = getenv("XDG_RUNTIME_DIR");
        }
        if (rt_dir == NULL || rt_dir[0] == '\0') {
            return 0;
        }
        written = snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/%s",
                           rt_dir, remote);
    }
    if (written <= 0 || (size_t)written >= sizeof(addr.sun_path)) {
        return 0;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return 0;
    }
    int rc = connect(fd, (const struct sockaddr *)&addr, sizeof(addr));
    close(fd);
    return (rc == 0) ? 1 : 0;
}
#else
int32_t hyd_aout_probe_pipewire(void) {
    return 0;
}
#endif

#if defined(__APPLE__)
int32_t hyd_aout_probe_coreaudio(void) {
    AudioDeviceID dev_id = kAudioObjectUnknown;
    UInt32 size = (UInt32)sizeof(dev_id);
    AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        0u, /* kAudioObjectPropertyElementMain */
    };
    OSStatus st = AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr,
                                             0u, NULL, &size, &dev_id);
    if (st != noErr || dev_id == kAudioObjectUnknown) {
        return 0;
    }

    AudioComponentDescription desc;
    memset(&desc, 0, sizeof(desc));
    desc.componentType = kAudioUnitType_Output;
    desc.componentSubType = kAudioUnitSubType_DefaultOutput;
    desc.componentManufacturer = kAudioUnitManufacturer_Apple;
    AudioComponent comp = AudioComponentFindNext(NULL, &desc);
    return (comp != NULL) ? 1 : 0;
}

/* Realtime CoreAudio render callback: zero heap allocations, zero locks. */
static OSStatus hyd_ca_render_cb(void *inRefCon,
                                 AudioUnitRenderActionFlags *ioActionFlags,
                                 const AudioTimeStamp *inTimeStamp,
                                 UInt32 inBusNumber,
                                 UInt32 inNumberFrames,
                                 AudioBufferList *ioData) {
    (void)ioActionFlags;
    (void)inTimeStamp;
    (void)inBusNumber;
    HydAoutCtx *ctx = (HydAoutCtx *)inRefCon;
    if (ctx == NULL || ioData == NULL || ioData->mNumberBuffers < 1u) {
        return noErr;
    }
    AudioBuffer *buf0 = &ioData->mBuffers[0];
    if (buf0->mData != NULL && buf0->mDataByteSize >= HYD_AUDIO_FRAME_BYTES) {
        UInt32 cap_frames = buf0->mDataByteSize / HYD_AUDIO_FRAME_BYTES;
        UInt32 want = (inNumberFrames < cap_frames) ? inNumberFrames : cap_frames;
        if (want > 0u) {
            hyd_spsc_read_rt(&ctx->ring, (int16_t *)buf0->mData, (uint32_t)want);
        }
        buf0->mDataByteSize = want * HYD_AUDIO_FRAME_BYTES;
    } else if (buf0->mData != NULL && buf0->mDataByteSize > 0u) {
        memset(buf0->mData, 0, buf0->mDataByteSize);
    }
    for (UInt32 i = 1u; i < ioData->mNumberBuffers; i++) {
        if (ioData->mBuffers[i].mData != NULL &&
            ioData->mBuffers[i].mDataByteSize > 0u) {
            memset(ioData->mBuffers[i].mData, 0,
                   ioData->mBuffers[i].mDataByteSize);
        }
    }
    return noErr;
}
#else
int32_t hyd_aout_probe_coreaudio(void) {
    return 0;
}
#endif

static void hyd_aout_destroy_ctx(HydAoutCtx *ctx) {
    if (ctx == NULL) {
        return;
    }
#if defined(__linux__)
    if (ctx->backend == HYD_AOUT_PIPEWIRE) {
        if (ctx->pw_loop != NULL) {
            if (ctx->pw_loop_started) {
                pw_thread_loop_stop(ctx->pw_loop);
                ctx->pw_loop_started = false;
            }
            if (ctx->pw_stream != NULL) {
                pw_stream_destroy(ctx->pw_stream);
                ctx->pw_stream = NULL;
            }
            pw_thread_loop_destroy(ctx->pw_loop);
            ctx->pw_loop = NULL;
        } else if (ctx->pw_stream != NULL) {
            pw_stream_destroy(ctx->pw_stream);
            ctx->pw_stream = NULL;
        }
        hyd_pw_release();
    } else
#elif defined(__APPLE__)
    if (ctx->backend == HYD_AOUT_COREAUDIO) {
        if (ctx->ca_unit != NULL) {
            if (ctx->ca_started) {
                (void)AudioOutputUnitStop(ctx->ca_unit);
                ctx->ca_started = false;
            }
            if (ctx->ca_initialized) {
                (void)AudioUnitUninitialize(ctx->ca_unit);
                ctx->ca_initialized = false;
            }
            (void)AudioComponentInstanceDispose(ctx->ca_unit);
            ctx->ca_unit = NULL;
        }
    } else
#endif
    if (ctx->backend == HYD_AOUT_SDL3 || ctx->sdl_audio_init) {
        const HydSdlAudioApi *sdl = hyd_sdl_audio_api();
        if (sdl != NULL) {
            if (ctx->sdl_stream != NULL) {
                sdl->destroy_stream(ctx->sdl_stream);
                ctx->sdl_stream = NULL;
            }
            if (ctx->sdl_audio_init) {
                sdl->quit_subsystem(SDL_INIT_AUDIO);
                ctx->sdl_audio_init = false;
                if (sdl->was_init(0u) == 0u) {
                    sdl->quit();
                }
            }
        }
    }
    free(ctx->ring.samples);
    pthread_mutex_destroy(&ctx->producer_lock);
    free(ctx);
}

#if defined(__linux__)
static int hyd_aout_open_pipewire(HydAoutCtx *ctx, const char *app_name,
                                  uint32_t target_buffer_ms) {
    uint32_t cap_frames = hyd_calc_ring_cap_frames(target_buffer_ms);
    if (hyd_spsc_init(&ctx->ring, cap_frames) != 0) {
        return -1;
    }

    uint32_t eff_ms = (target_buffer_ms == 0u) ? 50u : target_buffer_ms;
    if (eff_ms < 5u) {
        eff_ms = 5u;
    }
    if (eff_ms > 2000u) {
        eff_ms = 2000u;
    }
    ctx->ring.start_threshold_frames =
        hyd_calc_start_threshold_frames(target_buffer_ms, cap_frames);
    uint64_t q64 = ((uint64_t)HYD_AUDIO_SAMPLE_RATE * (uint64_t)eff_ms) / 1000u;
    if (q64 < 128u) {
        q64 = 128u;
    }
    if (q64 > 4096u) {
        q64 = 4096u;
    }
    uint32_t quantum_frames = (uint32_t)q64;

    hyd_pw_acquire();
    ctx->backend = HYD_AOUT_PIPEWIRE;
    atomic_init(&ctx->pw_stream_error, 0);

    ctx->pw_loop = pw_thread_loop_new("hydraulics-audio", NULL);
    if (ctx->pw_loop == NULL) {
        goto fail;
    }

    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio",
        PW_KEY_MEDIA_CATEGORY, "Playback",
        PW_KEY_MEDIA_ROLE, "Game",
        PW_KEY_APP_NAME, app_name,
        PW_KEY_NODE_NAME, app_name,
        NULL);
    if (props == NULL) {
        goto fail;
    }
    pw_properties_setf(props, PW_KEY_NODE_LATENCY, "%u/%u",
                       quantum_frames, HYD_AUDIO_SAMPLE_RATE);

    pw_thread_loop_lock(ctx->pw_loop);
    ctx->pw_stream = pw_stream_new_simple(
        pw_thread_loop_get_loop(ctx->pw_loop),
        app_name,
        props,
        &g_pw_stream_events,
        ctx);
    if (ctx->pw_stream == NULL) {
        pw_thread_loop_unlock(ctx->pw_loop);
        goto fail;
    }

    uint8_t pod_buf[256];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
    struct spa_audio_info_raw info;
    memset(&info, 0, sizeof(info));
    info.format = SPA_AUDIO_FORMAT_S16;
    info.rate = HYD_AUDIO_SAMPLE_RATE;
    info.channels = HYD_AUDIO_CHANNELS;
    info.position[0] = SPA_AUDIO_CHANNEL_FL;
    info.position[1] = SPA_AUDIO_CHANNEL_FR;
    const struct spa_pod *params[1];
    params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info);
    if (params[0] == NULL) {
        pw_thread_loop_unlock(ctx->pw_loop);
        goto fail;
    }

    int conn_rc = pw_stream_connect(
        ctx->pw_stream,
        PW_DIRECTION_OUTPUT,
        PW_ID_ANY,
        (enum pw_stream_flags)(PW_STREAM_FLAG_AUTOCONNECT |
                               PW_STREAM_FLAG_MAP_BUFFERS |
                               PW_STREAM_FLAG_RT_PROCESS),
        params,
        1u);
    if (conn_rc < 0) {
        pw_thread_loop_unlock(ctx->pw_loop);
        goto fail;
    }

    if (pw_thread_loop_start(ctx->pw_loop) < 0) {
        pw_thread_loop_unlock(ctx->pw_loop);
        goto fail;
    }
    ctx->pw_loop_started = true;
    pw_thread_loop_unlock(ctx->pw_loop);
    return 0;

fail:
    if (ctx->pw_stream != NULL) {
        pw_stream_destroy(ctx->pw_stream);
        ctx->pw_stream = NULL;
    }
    if (ctx->pw_loop != NULL) {
        pw_thread_loop_destroy(ctx->pw_loop);
        ctx->pw_loop = NULL;
    }
    hyd_pw_release();
    free(ctx->ring.samples);
    ctx->ring.samples = NULL;
    ctx->backend = HYD_AOUT_AUTO;
    return -1;
}
#endif

#if defined(__APPLE__)
static int hyd_aout_open_coreaudio(HydAoutCtx *ctx, uint32_t target_buffer_ms) {
    if (hyd_aout_probe_coreaudio() != 1) {
        return -1;
    }
    uint32_t cap_frames = hyd_calc_ring_cap_frames(target_buffer_ms);
    if (hyd_spsc_init(&ctx->ring, cap_frames) != 0) {
        return -1;
    }
    ctx->ring.start_threshold_frames =
        hyd_calc_start_threshold_frames(target_buffer_ms, cap_frames);

    AudioComponentDescription desc;
    memset(&desc, 0, sizeof(desc));
    desc.componentType = kAudioUnitType_Output;
    desc.componentSubType = kAudioUnitSubType_DefaultOutput;
    desc.componentManufacturer = kAudioUnitManufacturer_Apple;
    AudioComponent comp = AudioComponentFindNext(NULL, &desc);
    if (comp == NULL) {
        goto fail;
    }

    AudioComponentInstance unit = NULL;
    if (AudioComponentInstanceNew(comp, &unit) != noErr || unit == NULL) {
        goto fail;
    }
    ctx->ca_unit = unit;

    AudioStreamBasicDescription asbd;
    memset(&asbd, 0, sizeof(asbd));
    asbd.mSampleRate = (Float64)HYD_AUDIO_SAMPLE_RATE;
    asbd.mFormatID = kAudioFormatLinearPCM;
    asbd.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked;
    asbd.mBytesPerPacket = HYD_AUDIO_FRAME_BYTES;
    asbd.mFramesPerPacket = 1u;
    asbd.mBytesPerFrame = HYD_AUDIO_FRAME_BYTES;
    asbd.mChannelsPerFrame = HYD_AUDIO_CHANNELS;
    asbd.mBitsPerChannel = 16u;

    OSStatus st = AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat,
                                       kAudioUnitScope_Input, 0u,
                                       &asbd, (UInt32)sizeof(asbd));
    if (st != noErr) {
        goto fail;
    }

    AURenderCallbackStruct cb;
    memset(&cb, 0, sizeof(cb));
    cb.inputProc = hyd_ca_render_cb;
    cb.inputProcRefCon = ctx;
    st = AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback,
                              kAudioUnitScope_Input, 0u,
                              &cb, (UInt32)sizeof(cb));
    if (st != noErr) {
        goto fail;
    }

    st = AudioUnitInitialize(unit);
    if (st != noErr) {
        goto fail;
    }
    ctx->ca_initialized = true;

    st = AudioOutputUnitStart(unit);
    if (st != noErr) {
        goto fail;
    }
    ctx->ca_started = true;
    ctx->backend = HYD_AOUT_COREAUDIO;
    return 0;

fail:
    if (ctx->ca_unit != NULL) {
        if (ctx->ca_started) {
            (void)AudioOutputUnitStop(ctx->ca_unit);
            ctx->ca_started = false;
        }
        if (ctx->ca_initialized) {
            (void)AudioUnitUninitialize(ctx->ca_unit);
            ctx->ca_initialized = false;
        }
        (void)AudioComponentInstanceDispose(ctx->ca_unit);
        ctx->ca_unit = NULL;
    }
    free(ctx->ring.samples);
    ctx->ring.samples = NULL;
    ctx->backend = HYD_AOUT_AUTO;
    return -1;
}
#endif

static int hyd_aout_open_sdl3(HydAoutCtx *ctx, uint32_t target_buffer_ms) {
    const HydSdlAudioApi *sdl = hyd_sdl_audio_api();
    if (sdl == NULL) {
        return -1;
    }
    if (!sdl->init_subsystem(SDL_INIT_AUDIO)) {
        return -1;
    }
    ctx->sdl_audio_init = true;

    SDL_AudioSpec spec;
    spec.format = SDL_AUDIO_S16;
    spec.channels = (int)HYD_AUDIO_CHANNELS;
    spec.freq = (int)HYD_AUDIO_SAMPLE_RATE;

    SDL_AudioStream *stream = sdl->open_device_stream(
        SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
    if (stream == NULL) {
        sdl->quit_subsystem(SDL_INIT_AUDIO);
        ctx->sdl_audio_init = false;
        if (sdl->was_init(0u) == 0u) {
            sdl->quit();
        }
        return -1;
    }
    SDL_AudioDeviceID dev = sdl->get_stream_device(stream);
    if (dev == 0u || !sdl->resume_device(dev)) {
        sdl->destroy_stream(stream);
        sdl->quit_subsystem(SDL_INIT_AUDIO);
        ctx->sdl_audio_init = false;
        if (sdl->was_init(0u) == 0u) {
            sdl->quit();
        }
        return -1;
    }

    ctx->backend = HYD_AOUT_SDL3;
    ctx->sdl_stream = stream;
    ctx->sdl_max_queued_frames = hyd_calc_ring_cap_frames(target_buffer_ms);
    ctx->ring.cap_frames = ctx->sdl_max_queued_frames;
    atomic_init(&ctx->ring.frames_pushed, 0u);
    atomic_init(&ctx->ring.frames_played, 0u);
    atomic_init(&ctx->ring.frames_dropped, 0u);
    atomic_init(&ctx->ring.underrun_events, 0u);
    atomic_init(&ctx->ring.underrun_frames, 0u);
    return 0;
}

static int hyd_aout_open_null(HydAoutCtx *ctx, uint32_t target_buffer_ms) {
    uint32_t cap_frames = hyd_calc_ring_cap_frames(target_buffer_ms);
    if (hyd_spsc_init(&ctx->ring, cap_frames) != 0) {
        return -1;
    }
    ctx->backend = HYD_AOUT_NULL;
    return 0;
}

uint64_t hyd_aout_open(const char *app_name, uint32_t requested_backend,
                       uint32_t target_buffer_ms,
                       uint32_t *out_active_backend) {
    if (out_active_backend != NULL) {
        *out_active_backend = 0u;
    }
    if (requested_backend > (uint32_t)HYD_AOUT_COREAUDIO) {
        return 0u;
    }
#if defined(__linux__)
    const char *safe_name = (app_name != NULL && app_name[0] != '\0')
                                ? app_name
                                : "hydraulics";
#else
    (void)app_name;
#endif

    HydAoutCtx *ctx = NULL;
    if (posix_memalign((void **)&ctx, 64u, sizeof(*ctx)) != 0 || ctx == NULL) {
        return 0u;
    }
    memset(ctx, 0, sizeof(*ctx));
    if (pthread_mutex_init(&ctx->producer_lock, NULL) != 0) {
        free(ctx);
        return 0u;
    }

    int rc = -1;
    if (requested_backend == (uint32_t)HYD_AOUT_AUTO) {
#if defined(__linux__)
        if (hyd_aout_probe_pipewire() == 1) {
            rc = hyd_aout_open_pipewire(ctx, safe_name, target_buffer_ms);
        }
#elif defined(__APPLE__)
        if (hyd_aout_probe_coreaudio() == 1) {
            rc = hyd_aout_open_coreaudio(ctx, target_buffer_ms);
        }
#endif
        if (rc != 0) {
            rc = hyd_aout_open_sdl3(ctx, target_buffer_ms);
        }
    } else if (requested_backend == (uint32_t)HYD_AOUT_PIPEWIRE) {
#if defined(__linux__)
        if (hyd_aout_probe_pipewire() == 1) {
            rc = hyd_aout_open_pipewire(ctx, safe_name, target_buffer_ms);
        }
#endif
    } else if (requested_backend == (uint32_t)HYD_AOUT_COREAUDIO) {
#if defined(__APPLE__)
        rc = hyd_aout_open_coreaudio(ctx, target_buffer_ms);
#endif
    } else if (requested_backend == (uint32_t)HYD_AOUT_SDL3) {
        rc = hyd_aout_open_sdl3(ctx, target_buffer_ms);
    } else if (requested_backend == (uint32_t)HYD_AOUT_NULL) {
        rc = hyd_aout_open_null(ctx, target_buffer_ms);
    }

    if (rc != 0) {
        pthread_mutex_destroy(&ctx->producer_lock);
        free(ctx);
        return 0u;
    }

    pthread_mutex_lock(&g_aout_lock);
    uint64_t handle = 0u;
    for (uint32_t i = 0u; i < HYD_AOUT_MAX_SLOTS; i++) {
        if (!g_aout_slots[i].in_use) {
            handle = hyd_make_handle(&g_aout_next_gen, i);
            g_aout_slots[i].handle = handle;
            g_aout_slots[i].in_use = true;
            g_aout_slots[i].closing = false;
            g_aout_slots[i].active_ops = 0u;
            g_aout_slots[i].ctx = ctx;
            break;
        }
    }
    pthread_mutex_unlock(&g_aout_lock);

    if (handle == 0u) {
        hyd_aout_destroy_ctx(ctx);
        return 0u;
    }
    if (out_active_backend != NULL) {
        *out_active_backend = ctx->backend;
    }
    return handle;
}

int32_t hyd_aout_push_pcm(uint64_t handle, const int16_t *pcm,
                          uint32_t frames) {
    if (pcm == NULL && frames > 0u) {
        return HYD_AUDIO_ERR_INVALID_ARG;
    }
    if (frames > (uint32_t)(INT_MAX / (int)HYD_AUDIO_FRAME_BYTES)) {
        return HYD_AUDIO_ERR_INVALID_ARG;
    }

    uint32_t slot_idx = 0u;
    HydAoutCtx *ctx = hyd_aout_acquire(handle, &slot_idx);
    if (ctx == NULL) {
        return HYD_AUDIO_ERR_INVALID_HANDLE;
    }
    if (frames == 0u) {
        hyd_aout_release(slot_idx);
        return 0;
    }

    int32_t result = 0;
    pthread_mutex_lock(&ctx->producer_lock);
#if defined(__linux__)
    if (ctx->backend == HYD_AOUT_PIPEWIRE) {
        if (atomic_load_explicit(&ctx->pw_stream_error, memory_order_acquire) != 0) {
            result = HYD_AUDIO_ERR_FAILED;
            goto done;
        }
        uint32_t accepted = hyd_spsc_write(&ctx->ring, pcm, frames);
        result = (int32_t)accepted;
    } else
#elif defined(__APPLE__)
    if (ctx->backend == HYD_AOUT_COREAUDIO) {
        uint32_t accepted = hyd_spsc_write(&ctx->ring, pcm, frames);
        result = (int32_t)accepted;
    } else
#endif
    if (ctx->backend == HYD_AOUT_NULL) {
        uint32_t accepted = hyd_spsc_write(&ctx->ring, pcm, frames);
        result = (int32_t)accepted;
    } else if (ctx->backend == HYD_AOUT_SDL3) {
        const HydSdlAudioApi *sdl = hyd_sdl_audio_api();
        if (sdl == NULL || ctx->sdl_stream == NULL) {
            result = HYD_AUDIO_ERR_UNAVAILABLE;
        } else {
            int queued_bytes = sdl->get_stream_queued(ctx->sdl_stream);
            if (queued_bytes < 0) {
                queued_bytes = 0;
            }
            uint32_t queued_frames = (uint32_t)queued_bytes / HYD_AUDIO_FRAME_BYTES;
            uint32_t free_frames = (queued_frames < ctx->sdl_max_queued_frames)
                                       ? (ctx->sdl_max_queued_frames - queued_frames)
                                       : 0u;
            uint32_t to_write = (frames < free_frames) ? frames : free_frames;
            if (to_write > 0u) {
                if (!sdl->put_stream_data(ctx->sdl_stream, pcm,
                                          (int)(to_write * HYD_AUDIO_FRAME_BYTES))) {
                    result = HYD_AUDIO_ERR_FAILED;
                    goto done;
                }
                atomic_fetch_add_explicit(&ctx->ring.frames_pushed, to_write,
                                          memory_order_relaxed);
            }
            if (to_write < frames) {
                atomic_fetch_add_explicit(&ctx->ring.frames_dropped,
                                          frames - to_write,
                                          memory_order_relaxed);
            }
            result = (int32_t)to_write;
        }
    } else {
        result = HYD_AUDIO_ERR_UNAVAILABLE;
    }

done:
    pthread_mutex_unlock(&ctx->producer_lock);
    hyd_aout_release(slot_idx);
    return result;
}

int32_t hyd_aout_queued_frames(uint64_t handle) {
    uint32_t slot_idx = 0u;
    HydAoutCtx *ctx = hyd_aout_acquire(handle, &slot_idx);
    if (ctx == NULL) {
        return HYD_AUDIO_ERR_INVALID_HANDLE;
    }

    int32_t queued = 0;
    if (ctx->backend == HYD_AOUT_PIPEWIRE || ctx->backend == HYD_AOUT_COREAUDIO || ctx->backend == HYD_AOUT_NULL) {
        queued = (int32_t)hyd_spsc_queued(&ctx->ring);
    } else if (ctx->backend == HYD_AOUT_SDL3) {
        const HydSdlAudioApi *sdl = hyd_sdl_audio_api();
        if (sdl == NULL || ctx->sdl_stream == NULL) {
            queued = HYD_AUDIO_ERR_UNAVAILABLE;
        } else {
            int bytes = sdl->get_stream_queued(ctx->sdl_stream);
            if (bytes < 0) {
                queued = HYD_AUDIO_ERR_FAILED;
            } else {
                queued = (int32_t)((uint32_t)bytes / HYD_AUDIO_FRAME_BYTES);
            }
        }
    } else {
        queued = HYD_AUDIO_ERR_UNAVAILABLE;
    }

    hyd_aout_release(slot_idx);
    return queued;
}

int32_t hyd_aout_get_stats(uint64_t handle, HydAudioStats *out_stats) {
    if (out_stats == NULL) {
        return HYD_AUDIO_ERR_INVALID_ARG;
    }
    uint32_t slot_idx = 0u;
    HydAoutCtx *ctx = hyd_aout_acquire(handle, &slot_idx);
    if (ctx == NULL) {
        return HYD_AUDIO_ERR_INVALID_HANDLE;
    }

    out_stats->frames_pushed = atomic_load_explicit(&ctx->ring.frames_pushed,
                                                    memory_order_relaxed);
    out_stats->frames_dropped = atomic_load_explicit(&ctx->ring.frames_dropped,
                                                     memory_order_relaxed);
    out_stats->underrun_events = atomic_load_explicit(&ctx->ring.underrun_events,
                                                      memory_order_relaxed);
    out_stats->ring_capacity_frames = ctx->ring.cap_frames;

    if (ctx->backend == HYD_AOUT_PIPEWIRE || ctx->backend == HYD_AOUT_COREAUDIO || ctx->backend == HYD_AOUT_NULL) {
        /* Lock-free consistent snapshot: load `underrun_frames` (acquire) first,
         * then derive BOTH `frames_played` and `queued_frames` from one `read_pos`
         * load so producer-side `queued_before + d_played` never tears on x86 or ARM64. */
        out_stats->underrun_frames = atomic_load_explicit(&ctx->ring.underrun_frames,
                                                          memory_order_acquire);
        uint64_t rd = atomic_load_explicit(&ctx->ring.read_pos, memory_order_acquire);
        uint64_t w = atomic_load_explicit(&ctx->ring.write_pos, memory_order_acquire);
        out_stats->frames_played = rd;
        if (w <= rd) {
            out_stats->queued_frames = 0u;
        } else {
            uint64_t q = w - rd;
            out_stats->queued_frames = (q > (uint64_t)ctx->ring.cap_frames)
                                           ? ctx->ring.cap_frames
                                           : (uint32_t)q;
        }
    } else if (ctx->backend == HYD_AOUT_SDL3 && ctx->sdl_stream != NULL) {
        out_stats->underrun_frames = atomic_load_explicit(&ctx->ring.underrun_frames,
                                                          memory_order_relaxed);
        const HydSdlAudioApi *sdl = hyd_sdl_audio_api();
        int bytes = (sdl != NULL) ? sdl->get_stream_queued(ctx->sdl_stream) : -1;
        if (sdl != NULL && bytes >= 0) {
            out_stats->queued_frames = (uint32_t)bytes / HYD_AUDIO_FRAME_BYTES;
            uint64_t pushed = out_stats->frames_pushed;
            uint64_t q64 = (uint64_t)out_stats->queued_frames;
            uint64_t est_played = (pushed > q64) ? (pushed - q64) : 0u;
            uint64_t prev = atomic_load_explicit(&ctx->ring.frames_played,
                                                 memory_order_relaxed);
            while (est_played > prev &&
                   !atomic_compare_exchange_weak_explicit(
                       &ctx->ring.frames_played, &prev, est_played,
                       memory_order_relaxed, memory_order_relaxed)) {
            }
            out_stats->frames_played = (est_played > prev) ? est_played : prev;
        } else {
            out_stats->queued_frames = 0u;
            out_stats->frames_played = atomic_load_explicit(&ctx->ring.frames_played,
                                                            memory_order_relaxed);
        }
    } else {
        out_stats->underrun_frames = atomic_load_explicit(&ctx->ring.underrun_frames,
                                                          memory_order_relaxed);
        out_stats->frames_played = atomic_load_explicit(&ctx->ring.frames_played,
                                                        memory_order_relaxed);
        out_stats->queued_frames = 0u;
    }

    hyd_aout_release(slot_idx);
    return 0;
}

void hyd_aout_close(uint64_t handle) {
    if (handle == 0u) {
        return;
    }
    uint32_t slot_idx = (uint32_t)((handle & 0xFFFFu) - 1u);
    if (slot_idx >= HYD_AOUT_MAX_SLOTS) {
        return;
    }

    pthread_mutex_lock(&g_aout_lock);
    HydAoutSlot *slot = &g_aout_slots[slot_idx];
    if (!slot->in_use || slot->closing || slot->handle != handle) {
        pthread_mutex_unlock(&g_aout_lock);
        return;
    }
    slot->closing = true;
    slot->handle = 0u;
    while (slot->active_ops > 0u) {
        pthread_cond_wait(&g_aout_cond, &g_aout_lock);
    }
    HydAoutCtx *ctx = slot->ctx;
    slot->ctx = NULL;
    slot->in_use = false;
    slot->closing = false;
    pthread_mutex_unlock(&g_aout_lock);

    hyd_aout_destroy_ctx(ctx);
}
