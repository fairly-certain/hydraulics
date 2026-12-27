#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#  define _DARWIN_C_SOURCE
#elif !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif

#include "hydraulics_io.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
#  include <mach-o/dyld.h>
#endif
#if defined(__linux__)
#  include <linux/videodev2.h>
#  include <sys/ioctl.h>
#  include "hydraulics_vk_wl.h"
#endif

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/macros.h>
#include <libavutil/mem.h>
#include <libavutil/samplefmt.h>
#include <libusb-1.0/libusb.h>

#define HYD_IO_MAX_SLOTS      64u
#define HYD_IO_MAX_DIM        16384u
#define HYD_IO_DEFAULT_SR     48000
#define HYD_IO_DEFAULT_CH     2

#define HYD_ADB_CLASS         0xFFu
#define HYD_ADB_SUBCLASS      0x42u
#define HYD_ADB_PROTOCOL      0x01u

#define HYD_AOA_REGISTER_HID        54u
#define HYD_AOA_UNREGISTER_HID      55u
#define HYD_AOA_SET_HID_REPORT_DESC 56u
#define HYD_AOA_SEND_HID_EVENT      57u
#define HYD_AOA_DEFAULT_TIMEOUT_MS  1000u
#define HYD_AOA_DESC_CHUNK_BYTES    4096u

static uint64_t hyd_make_handle(uint32_t *gen_counter, uint32_t idx) {
    uint32_t gen = ++(*gen_counter);
    if (gen == 0) {
        gen = ++(*gen_counter);
    }
    return ((uint64_t)gen << 16) | (uint64_t)(idx + 1u);
}

static int hyd_handle_index(uint64_t handle, uint32_t *out_idx) {
    uint32_t low = (uint32_t)(handle & 0xFFFFu);
    if (handle == 0 || low == 0 || low > HYD_IO_MAX_SLOTS) {
        return 0;
    }
    *out_idx = low - 1u;
    return 1;
}

static int hyd_token_list_contains(const char *list, char sep, const char *target) {
    if (!list || !target || target[0] == '\0') {
        return 0;
    }
    size_t target_len = strlen(target);
    const char *p = list;
    while (*p != '\0') {
        const char *end = strchr(p, sep);
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len == target_len && memcmp(p, target, target_len) == 0) {
            return 1;
        }
        if (!end) {
            break;
        }
        p = end + 1;
    }
    return 0;
}

/* ==========================================================================
 * 1. Container Recorder / Muxer (FFmpeg via dlopen)
 * ========================================================================== */

typedef struct HydAvMuxApi {
    pthread_mutex_t mu;
    int tried;
    int ok;
    void *lib_util;
    void *lib_codec;
    void *lib_format;

    void *(*av_malloc)(size_t size);
    void (*av_free)(void *ptr);
    void (*av_channel_layout_default)(AVChannelLayout *ch_layout, int nb_channels);
    int (*av_dict_set)(AVDictionary **pm, const char *key, const char *value, int flags);

    AVPacket *(*av_packet_alloc)(void);
    void (*av_packet_free)(AVPacket **pkt);
    void (*av_packet_unref)(AVPacket *pkt);
    int (*av_new_packet)(AVPacket *pkt, int size);
    void (*av_packet_rescale_ts)(AVPacket *pkt, AVRational tb_src, AVRational tb_dst);

    const AVOutputFormat *(*av_muxer_iterate)(void **opaque);
    AVFormatContext *(*avformat_alloc_context)(void);
    void (*avformat_free_context)(AVFormatContext *s);
    AVStream *(*avformat_new_stream)(AVFormatContext *s, const struct AVCodec *c);
    int (*avformat_write_header)(AVFormatContext *s, AVDictionary **options);
    int (*av_interleaved_write_frame)(AVFormatContext *s, AVPacket *pkt);
    int (*av_write_trailer)(AVFormatContext *s);
    int (*avio_open)(AVIOContext **s, const char *url, int flags);
    int (*avio_closep)(AVIOContext **s);
} HydAvMuxApi;

static HydAvMuxApi g_av = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
};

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
        void *sym = dlsym(lib, ver_sym);
        unsigned (*ver_fn)(void) = NULL;
        if (sym != NULL) {
            memcpy(&ver_fn, &sym, sizeof(sym));
            if ((ver_fn() >> 16) == expected_major) {
                return lib;
            }
        }
        dlclose(lib);
    }
    return NULL;
}
#endif

static int hyd_av_mux_load(void) {
    pthread_mutex_lock(&g_av.mu);
    if (g_av.tried) {
        int ok = g_av.ok;
        pthread_mutex_unlock(&g_av.mu);
        return ok;
    }
    g_av.tried = 1;

#if defined(__APPLE__)
    static const char *const k_avutil_candidates[] = {
        "libavutil." AV_STRINGIFY(LIBAVUTIL_VERSION_MAJOR) ".dylib",
        "/opt/homebrew/lib/libavutil." AV_STRINGIFY(LIBAVUTIL_VERSION_MAJOR) ".dylib",
        "/usr/local/lib/libavutil." AV_STRINGIFY(LIBAVUTIL_VERSION_MAJOR) ".dylib",
        "libavutil.dylib",
        "/opt/homebrew/lib/libavutil.dylib",
        "/usr/local/lib/libavutil.dylib",
        NULL,
    };
    static const char *const k_avcodec_candidates[] = {
        "libavcodec." AV_STRINGIFY(LIBAVCODEC_VERSION_MAJOR) ".dylib",
        "/opt/homebrew/lib/libavcodec." AV_STRINGIFY(LIBAVCODEC_VERSION_MAJOR) ".dylib",
        "/usr/local/lib/libavcodec." AV_STRINGIFY(LIBAVCODEC_VERSION_MAJOR) ".dylib",
        "libavcodec.dylib",
        "/opt/homebrew/lib/libavcodec.dylib",
        "/usr/local/lib/libavcodec.dylib",
        NULL,
    };
    static const char *const k_avformat_candidates[] = {
        "libavformat." AV_STRINGIFY(LIBAVFORMAT_VERSION_MAJOR) ".dylib",
        "/opt/homebrew/lib/libavformat." AV_STRINGIFY(LIBAVFORMAT_VERSION_MAJOR) ".dylib",
        "/usr/local/lib/libavformat." AV_STRINGIFY(LIBAVFORMAT_VERSION_MAJOR) ".dylib",
        "libavformat.dylib",
        "/opt/homebrew/lib/libavformat.dylib",
        "/usr/local/lib/libavformat.dylib",
        NULL,
    };
    void *lu = hyd_dlopen_av_checked(
        k_avutil_candidates, "avutil_version", LIBAVUTIL_VERSION_MAJOR);
    if (!lu) {
        pthread_mutex_unlock(&g_av.mu);
        return 0;
    }
    void *lc = hyd_dlopen_av_checked(
        k_avcodec_candidates, "avcodec_version", LIBAVCODEC_VERSION_MAJOR);
    if (!lc) {
        dlclose(lu);
        pthread_mutex_unlock(&g_av.mu);
        return 0;
    }
    void *lf = hyd_dlopen_av_checked(
        k_avformat_candidates, "avformat_version", LIBAVFORMAT_VERSION_MAJOR);
#else
    void *lu = dlopen("libavutil.so." AV_STRINGIFY(LIBAVUTIL_VERSION_MAJOR), RTLD_LAZY | RTLD_LOCAL);
    if (!lu) {
        pthread_mutex_unlock(&g_av.mu);
        return 0;
    }
    void *lc = dlopen("libavcodec.so." AV_STRINGIFY(LIBAVCODEC_VERSION_MAJOR), RTLD_LAZY | RTLD_LOCAL);
    if (!lc) {
        dlclose(lu);
        pthread_mutex_unlock(&g_av.mu);
        return 0;
    }
    void *lf = dlopen("libavformat.so." AV_STRINGIFY(LIBAVFORMAT_VERSION_MAJOR), RTLD_LAZY | RTLD_LOCAL);
#endif
    if (!lf) {
        dlclose(lc);
        dlclose(lu);
        pthread_mutex_unlock(&g_av.mu);
        return 0;
    }

    g_av.lib_util = lu;
    g_av.lib_codec = lc;
    g_av.lib_format = lf;

#define HYD_LOAD_SYM(lib_ptr, field) \
    do { \
        void *hyd_sym_ = dlsym((lib_ptr), #field); \
        if (!hyd_sym_) { \
            goto fail; \
        } \
        memcpy(&g_av.field, &hyd_sym_, sizeof(hyd_sym_)); \
    } while (0)

    HYD_LOAD_SYM(lu, av_malloc);
    HYD_LOAD_SYM(lu, av_free);
    HYD_LOAD_SYM(lu, av_channel_layout_default);
    HYD_LOAD_SYM(lu, av_dict_set);

    HYD_LOAD_SYM(lc, av_packet_alloc);
    HYD_LOAD_SYM(lc, av_packet_free);
    HYD_LOAD_SYM(lc, av_packet_unref);
    HYD_LOAD_SYM(lc, av_new_packet);
    HYD_LOAD_SYM(lc, av_packet_rescale_ts);

    HYD_LOAD_SYM(lf, av_muxer_iterate);
    HYD_LOAD_SYM(lf, avformat_alloc_context);
    HYD_LOAD_SYM(lf, avformat_free_context);
    HYD_LOAD_SYM(lf, avformat_new_stream);
    HYD_LOAD_SYM(lf, avformat_write_header);
    HYD_LOAD_SYM(lf, av_interleaved_write_frame);
    HYD_LOAD_SYM(lf, av_write_trailer);
    HYD_LOAD_SYM(lf, avio_open);
    HYD_LOAD_SYM(lf, avio_closep);

#undef HYD_LOAD_SYM

    g_av.ok = 1;
    pthread_mutex_unlock(&g_av.mu);
    return 1;

fail:
    dlclose(lf);
    dlclose(lc);
    dlclose(lu);
    g_av.lib_format = NULL;
    g_av.lib_codec = NULL;
    g_av.lib_util = NULL;
    pthread_mutex_unlock(&g_av.mu);
    return 0;
}

int32_t hyd_rec_is_ffmpeg_loaded(void) {
    pthread_mutex_lock(&g_av.mu);
    int32_t loaded = (g_av.lib_format != NULL || g_av.lib_codec != NULL || g_av.lib_util != NULL) ? 1 : 0;
    pthread_mutex_unlock(&g_av.mu);
    return loaded;
}

int32_t hyd_probe_ffmpeg_license(char *out_buf, uint32_t out_cap) {
    if (!out_buf || out_cap < 2u) {
        return 0;
    }
    out_buf[0] = '\0';

    /* Never call dlopen() here: doctor and telemetry must not load FFmpeg as a
     * side effect of probing its licence string. Only report the licence when
     * libavcodec is already loaded in this process. */
    void *lib = NULL;
    pthread_mutex_lock(&g_av.mu);
    lib = g_av.lib_codec;
    pthread_mutex_unlock(&g_av.mu);

    if (!lib) {
        return 0;
    }

    int32_t result = 0;
    void *sym = dlsym(lib, "avcodec_license");
    if (sym != NULL) {
        const char *(*lic_fn)(void) = NULL;
        memcpy(&lic_fn, &sym, sizeof(sym));
        const char *lic = lic_fn();
        if (lic != NULL) {
            size_t len = strlen(lic);
            if (len > 0u && len < (size_t)out_cap && len <= (size_t)INT32_MAX) {
                memcpy(out_buf, lic, len + 1u);
                result = (int32_t)len;
            }
        }
    }
    return result;
}

typedef struct HydRec {
    AVFormatContext *ctx;
    AVPacket *pkt;
    AVPacket *prev_video_pkt;
    int64_t prev_video_pts_us;
    uint32_t format;
    uint32_t audio_codec_id;
    int video_stream_idx;
    int audio_stream_idx;
    int video_expects_config;
    int audio_expects_config;
    int video_config_set;
    int audio_config_set;
    int header_written;
    int has_pts_origin;
    int64_t pts_origin;
    int64_t last_video_pts;
    int64_t last_audio_pts;
} HydRec;

typedef struct HydRecSlot {
    uint64_t handle;
    int in_use;
    int closing;
    uint32_t refs;
    pthread_mutex_t op_mu;
    HydRec *rec;
} HydRecSlot;

static pthread_mutex_t g_rec_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_rec_cond = PTHREAD_COND_INITIALIZER;
static uint32_t g_rec_gen = 0;
static HydRecSlot g_rec_slots[HYD_IO_MAX_SLOTS];

static HydRecSlot *hyd_rec_acquire(uint64_t handle) {
    uint32_t idx = 0;
    if (!hyd_handle_index(handle, &idx)) {
        return NULL;
    }
    pthread_mutex_lock(&g_rec_mu);
    HydRecSlot *slot = &g_rec_slots[idx];
    if (!slot->in_use || slot->closing || slot->handle != handle || !slot->rec) {
        pthread_mutex_unlock(&g_rec_mu);
        return NULL;
    }
    slot->refs++;
    pthread_mutex_unlock(&g_rec_mu);
    return slot;
}

static void hyd_rec_release(HydRecSlot *slot) {
    pthread_mutex_lock(&g_rec_mu);
    slot->refs--;
    if (slot->closing && slot->refs == 0) {
        pthread_cond_broadcast(&g_rec_cond);
    }
    pthread_mutex_unlock(&g_rec_mu);
}

static const char *hyd_rec_format_name(uint32_t format) {
    switch (format) {
        case HYD_REC_FMT_MKV:
            return "matroska";
        case HYD_REC_FMT_MP4:
            return "mp4";
        case HYD_REC_FMT_OPUS:
            return "opus";
        case HYD_REC_FMT_FLAC:
            return "flac";
        case HYD_REC_FMT_WAV:
            return "wav";
        default:
            return NULL;
    }
}

static enum AVCodecID hyd_map_video_codec(uint32_t codec_id) {
    switch (codec_id) {
        case 0u:
            return AV_CODEC_ID_NONE;
        case HYD_CODEC_H264:
            return AV_CODEC_ID_H264;
        case HYD_CODEC_H265:
            return AV_CODEC_ID_HEVC;
        case HYD_CODEC_AV1:
            return AV_CODEC_ID_AV1;
        case HYD_CODEC_VP8:
            return AV_CODEC_ID_VP8;
        case HYD_CODEC_VP9:
            return AV_CODEC_ID_VP9;
        default:
            return AV_CODEC_ID_PROBE;
    }
}

static enum AVCodecID hyd_map_audio_codec(uint32_t codec_id) {
    switch (codec_id) {
        case 0u:
            return AV_CODEC_ID_NONE;
        case HYD_CODEC_OPUS:
            return AV_CODEC_ID_OPUS;
        case HYD_CODEC_AAC:
            return AV_CODEC_ID_AAC;
        case HYD_CODEC_FLAC:
            return AV_CODEC_ID_FLAC;
        case HYD_CODEC_RAW:
            return AV_CODEC_ID_PCM_S16LE;
        default:
            return AV_CODEC_ID_PROBE;
    }
}

static const AVOutputFormat *hyd_find_muxer(const char *name) {
    void *opaque = NULL;
    const AVOutputFormat *ofmt = NULL;
    while ((ofmt = g_av.av_muxer_iterate(&opaque)) != NULL) {
        if (hyd_token_list_contains(ofmt->name, ',', name)) {
            return ofmt;
        }
    }
    return NULL;
}

static int32_t hyd_rec_ensure_header_locked(HydRec *rec) {
    if (rec->header_written) {
        return 0;
    }
    int ret = g_av.avformat_write_header(rec->ctx, NULL);
    if (ret < 0) {
        return HYD_IO_ERR_FAILED;
    }
    rec->header_written = 1;
    return 0;
}

static int32_t hyd_rec_maybe_write_header_locked(HydRec *rec) {
    if (rec->header_written) {
        return 0;
    }
    if (rec->video_expects_config && !rec->video_config_set) {
        return 0;
    }
    if (rec->audio_expects_config && !rec->audio_config_set) {
        return 0;
    }
    return hyd_rec_ensure_header_locked(rec);
}

static int32_t hyd_rec_set_extradata_locked(AVStream *stream, const uint8_t *data, size_t len) {
    if (len == 0 || len > (size_t)INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    uint8_t *buf = g_av.av_malloc(len + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!buf) {
        return HYD_IO_ERR_FAILED;
    }
    memcpy(buf, data, len);
    memset(buf + len, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    if (stream->codecpar->extradata) {
        g_av.av_free(stream->codecpar->extradata);
    }
    stream->codecpar->extradata = buf;
    stream->codecpar->extradata_size = (int)len;
    return 0;
}

uint64_t hyd_rec_open(const char *path, uint32_t format,
                      uint32_t video_codec_id, uint32_t width, uint32_t height,
                      uint32_t audio_codec_id) {
    if (!path || path[0] == '\0') {
        return 0;
    }
    const char *format_name = hyd_rec_format_name(format);
    if (!format_name) {
        return 0;
    }
    if (video_codec_id == 0u && audio_codec_id == 0u) {
        return 0;
    }
    if (format == HYD_REC_FMT_OPUS &&
        (video_codec_id != 0u || audio_codec_id != HYD_CODEC_OPUS)) {
        return 0;
    }
    if (format == HYD_REC_FMT_FLAC &&
        (video_codec_id != 0u || audio_codec_id != HYD_CODEC_FLAC)) {
        return 0;
    }
    if (format == HYD_REC_FMT_WAV &&
        (video_codec_id != 0u || audio_codec_id != HYD_CODEC_RAW)) {
        return 0;
    }

    enum AVCodecID vcodec = hyd_map_video_codec(video_codec_id);
    enum AVCodecID acodec = hyd_map_audio_codec(audio_codec_id);
    if (vcodec == AV_CODEC_ID_PROBE || acodec == AV_CODEC_ID_PROBE) {
        return 0;
    }
    if (vcodec != AV_CODEC_ID_NONE &&
        (width == 0u || height == 0u || width > HYD_IO_MAX_DIM || height > HYD_IO_MAX_DIM)) {
        return 0;
    }

    if (!hyd_av_mux_load()) {
        return 0;
    }

    const AVOutputFormat *ofmt = hyd_find_muxer(format_name);
    if (!ofmt) {
        return 0;
    }

    AVFormatContext *ctx = g_av.avformat_alloc_context();
    if (!ctx) {
        return 0;
    }
    ctx->oformat = ofmt;

    int video_stream_idx = -1;
    if (vcodec != AV_CODEC_ID_NONE) {
        AVStream *vs = g_av.avformat_new_stream(ctx, NULL);
        if (!vs) {
            goto fail_ctx;
        }
        vs->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
        vs->codecpar->codec_id = vcodec;
        vs->codecpar->width = (int)width;
        vs->codecpar->height = (int)height;
        vs->codecpar->format = AV_PIX_FMT_YUV420P;
        vs->time_base.num = 1;
        vs->time_base.den = 1000000;
        video_stream_idx = vs->index;
    }

    int audio_stream_idx = -1;
    if (acodec != AV_CODEC_ID_NONE) {
        AVStream *as = g_av.avformat_new_stream(ctx, NULL);
        if (!as) {
            goto fail_ctx;
        }
        as->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
        as->codecpar->codec_id = acodec;
        as->codecpar->sample_rate = HYD_IO_DEFAULT_SR;
        g_av.av_channel_layout_default(&as->codecpar->ch_layout, HYD_IO_DEFAULT_CH);
        if (acodec == AV_CODEC_ID_PCM_S16LE) {
            as->codecpar->format = AV_SAMPLE_FMT_S16;
            as->codecpar->bits_per_coded_sample = 16;
            as->codecpar->block_align = HYD_IO_DEFAULT_CH * 2;
        } else if (acodec == AV_CODEC_ID_OPUS) {
            as->codecpar->frame_size = 960;
        } else if (acodec == AV_CODEC_ID_AAC) {
            as->codecpar->frame_size = 1024;
        }
        as->time_base.num = 1;
        as->time_base.den = 1000000;
        audio_stream_idx = as->index;
    }

    if (!(ofmt->flags & AVFMT_NOFILE)) {
        size_t path_len = strlen(path);
        const char *prefix = "file:";
        size_t prefix_len = 5u;
        char *url = malloc(prefix_len + path_len + 1u);
        if (!url) {
            goto fail_ctx;
        }
        memcpy(url, prefix, prefix_len);
        memcpy(url + prefix_len, path, path_len + 1u);
        int open_rc = g_av.avio_open(&ctx->pb, url, AVIO_FLAG_WRITE);
        free(url);
        if (open_rc < 0) {
            goto fail_ctx;
        }
    }

    g_av.av_dict_set(&ctx->metadata, "comment", "Recorded by hydraulics", 0);

    AVPacket *pkt = g_av.av_packet_alloc();
    if (!pkt) {
        goto fail_io;
    }

    HydRec *rec = calloc(1, sizeof(*rec));
    if (!rec) {
        g_av.av_packet_free(&pkt);
        goto fail_io;
    }
    rec->ctx = ctx;
    rec->pkt = pkt;
    rec->format = format;
    rec->audio_codec_id = audio_codec_id;
    rec->video_stream_idx = video_stream_idx;
    rec->audio_stream_idx = audio_stream_idx;
    rec->video_expects_config = (video_codec_id != 0u &&
                                 video_codec_id != HYD_CODEC_VP8 &&
                                 video_codec_id != HYD_CODEC_VP9);
    rec->audio_expects_config = (audio_codec_id != 0u &&
                                 audio_codec_id != HYD_CODEC_RAW);
    rec->last_video_pts = AV_NOPTS_VALUE;
    rec->last_audio_pts = AV_NOPTS_VALUE;

    pthread_mutex_lock(&g_rec_mu);
    uint32_t free_idx = HYD_IO_MAX_SLOTS;
    for (uint32_t i = 0; i < HYD_IO_MAX_SLOTS; i++) {
        if (!g_rec_slots[i].in_use) {
            free_idx = i;
            break;
        }
    }
    if (free_idx == HYD_IO_MAX_SLOTS) {
        pthread_mutex_unlock(&g_rec_mu);
        free(rec);
        g_av.av_packet_free(&pkt);
        goto fail_io;
    }
    HydRecSlot *slot = &g_rec_slots[free_idx];
    uint64_t handle = hyd_make_handle(&g_rec_gen, free_idx);
    pthread_mutex_init(&slot->op_mu, NULL);
    slot->handle = handle;
    slot->in_use = 1;
    slot->closing = 0;
    slot->refs = 0;
    slot->rec = rec;
    pthread_mutex_unlock(&g_rec_mu);
    return handle;

fail_io:
    if (ctx->pb) {
        g_av.avio_closep(&ctx->pb);
    }
fail_ctx:
    g_av.avformat_free_context(ctx);
    return 0;
}

int32_t hyd_rec_set_video_config(uint64_t handle, const uint8_t *extradata,
                                 size_t len) {
    if (!extradata || len == 0) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    HydRecSlot *slot = hyd_rec_acquire(handle);
    if (!slot) {
        return HYD_IO_ERR_INVALID_HANDLE;
    }
    pthread_mutex_lock(&slot->op_mu);
    HydRec *rec = slot->rec;
    int32_t rc = 0;
    if (rec->video_stream_idx < 0) {
        rc = HYD_IO_ERR_INVALID_ARG;
    } else if (rec->header_written) {
        rc = 0;
    } else {
        AVStream *vs = rec->ctx->streams[rec->video_stream_idx];
        rc = hyd_rec_set_extradata_locked(vs, extradata, len);
        if (rc == 0) {
            rec->video_config_set = 1;
            rc = hyd_rec_maybe_write_header_locked(rec);
        }
    }
    pthread_mutex_unlock(&slot->op_mu);
    hyd_rec_release(slot);
    return rc;
}

int32_t hyd_rec_set_audio_config(uint64_t handle, const uint8_t *extradata,
                                 size_t len) {
    if (!extradata || len == 0) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    HydRecSlot *slot = hyd_rec_acquire(handle);
    if (!slot) {
        return HYD_IO_ERR_INVALID_HANDLE;
    }
    pthread_mutex_lock(&slot->op_mu);
    HydRec *rec = slot->rec;
    int32_t rc = 0;
    if (rec->audio_stream_idx < 0) {
        rc = HYD_IO_ERR_INVALID_ARG;
    } else if (rec->header_written) {
        rc = 0;
    } else {
        AVStream *as = rec->ctx->streams[rec->audio_stream_idx];
        if (rec->audio_codec_id == HYD_CODEC_OPUS && len >= 19u &&
            memcmp(extradata, "OpusHead", 8) == 0) {
            uint8_t channels = extradata[9];
            if (channels >= 1u && channels <= 8u) {
                g_av.av_channel_layout_default(&as->codecpar->ch_layout, (int)channels);
            }
            uint16_t pre_skip = (uint16_t)((uint16_t)extradata[10] |
                                           ((uint16_t)extradata[11] << 8));
            as->codecpar->initial_padding = (int)pre_skip;
        }
        rc = hyd_rec_set_extradata_locked(as, extradata, len);
        if (rc == 0) {
            rec->audio_config_set = 1;
            rc = hyd_rec_maybe_write_header_locked(rec);
        }
    }
    pthread_mutex_unlock(&slot->op_mu);
    hyd_rec_release(slot);
    return rc;
}

static int32_t hyd_rec_flush_prev_video_locked(HydRec *rec, int64_t duration_us) {
    AVPacket *prev = rec->prev_video_pkt;
    if (!prev) {
        return 0;
    }
    rec->prev_video_pkt = NULL;

    prev->duration = (duration_us > 0) ? duration_us : 1;
    AVStream *stream = rec->ctx->streams[rec->video_stream_idx];
    AVRational src_tb = {1, 1000000};
    g_av.av_packet_rescale_ts(prev, src_tb, stream->time_base);

    if (rec->last_video_pts != AV_NOPTS_VALUE && prev->pts <= rec->last_video_pts) {
        if (rec->last_video_pts == INT64_MAX) {
            g_av.av_packet_free(&prev);
            return HYD_IO_ERR_FAILED;
        }
        prev->pts = rec->last_video_pts + 1;
        prev->dts = prev->pts;
    }
    rec->last_video_pts = prev->pts;

    int write_rc = g_av.av_interleaved_write_frame(rec->ctx, prev);
    g_av.av_packet_free(&prev);
    return (write_rc < 0) ? HYD_IO_ERR_FAILED : 0;
}

int32_t hyd_rec_set_pts_origin(uint64_t handle, int64_t origin_us) {
    HydRecSlot *slot = hyd_rec_acquire(handle);
    if (!slot) {
        return HYD_IO_ERR_INVALID_HANDLE;
    }
    pthread_mutex_lock(&slot->op_mu);
    HydRec *rec = slot->rec;
    rec->pts_origin = origin_us;
    rec->has_pts_origin = 1;
    pthread_mutex_unlock(&slot->op_mu);
    hyd_rec_release(slot);
    return 0;
}

int32_t hyd_rec_write_packet(uint64_t handle, int32_t is_audio,
                             const uint8_t *data, size_t len, int64_t pts_us,
                             int32_t is_keyframe) {
    if (!data || len == 0 || len > (size_t)INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    HydRecSlot *slot = hyd_rec_acquire(handle);
    if (!slot) {
        return HYD_IO_ERR_INVALID_HANDLE;
    }
    pthread_mutex_lock(&slot->op_mu);
    HydRec *rec = slot->rec;
    int stream_idx = is_audio ? rec->audio_stream_idx : rec->video_stream_idx;
    if (stream_idx < 0) {
        pthread_mutex_unlock(&slot->op_mu);
        hyd_rec_release(slot);
        return HYD_IO_ERR_INVALID_ARG;
    }

    int32_t rc = hyd_rec_ensure_header_locked(rec);
    if (rc != 0) {
        pthread_mutex_unlock(&slot->op_mu);
        hyd_rec_release(slot);
        return rc;
    }

    if (!rec->has_pts_origin) {
        rec->pts_origin = pts_us;
        rec->has_pts_origin = 1;
    }

    int64_t rel_us = 0;
    if (pts_us >= rec->pts_origin) {
        uint64_t diff = (uint64_t)pts_us - (uint64_t)rec->pts_origin;
        rel_us = diff > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)diff;
    }

    if (!is_audio) {
        /* Buffer the newest video packet so each written frame carries exact
         * duration derived from the next frame's timestamp (matching scrcpy). */
        AVPacket *next_pkt = g_av.av_packet_alloc();
        if (!next_pkt) {
            pthread_mutex_unlock(&slot->op_mu);
            hyd_rec_release(slot);
            return HYD_IO_ERR_FAILED;
        }
        if (g_av.av_new_packet(next_pkt, (int)len) < 0) {
            g_av.av_packet_free(&next_pkt);
            pthread_mutex_unlock(&slot->op_mu);
            hyd_rec_release(slot);
            return HYD_IO_ERR_FAILED;
        }
        memcpy(next_pkt->data, data, len);
        next_pkt->stream_index = stream_idx;
        next_pkt->pts = rel_us;
        next_pkt->dts = rel_us;
        next_pkt->flags = is_keyframe ? AV_PKT_FLAG_KEY : 0;

        if (rec->prev_video_pkt != NULL) {
            int64_t dur_us = (rel_us > rec->prev_video_pts_us)
                                 ? (rel_us - rec->prev_video_pts_us)
                                 : 1;
            rc = hyd_rec_flush_prev_video_locked(rec, dur_us);
            if (rc != 0) {
                g_av.av_packet_free(&next_pkt);
                pthread_mutex_unlock(&slot->op_mu);
                hyd_rec_release(slot);
                return rc;
            }
        }
        rec->prev_video_pkt = next_pkt;
        rec->prev_video_pts_us = rel_us;
        pthread_mutex_unlock(&slot->op_mu);
        hyd_rec_release(slot);
        return 0;
    }

    AVPacket *pkt = rec->pkt;
    g_av.av_packet_unref(pkt);
    if (g_av.av_new_packet(pkt, (int)len) < 0) {
        pthread_mutex_unlock(&slot->op_mu);
        hyd_rec_release(slot);
        return HYD_IO_ERR_FAILED;
    }
    memcpy(pkt->data, data, len);
    pkt->stream_index = stream_idx;
    pkt->pts = rel_us;
    pkt->dts = rel_us;
    pkt->flags = 0;

    AVStream *stream = rec->ctx->streams[stream_idx];
    AVRational src_tb = {1, 1000000};
    g_av.av_packet_rescale_ts(pkt, src_tb, stream->time_base);

    if (rec->last_audio_pts != AV_NOPTS_VALUE && pkt->pts <= rec->last_audio_pts) {
        if (rec->last_audio_pts == INT64_MAX) {
            g_av.av_packet_unref(pkt);
            pthread_mutex_unlock(&slot->op_mu);
            hyd_rec_release(slot);
            return HYD_IO_ERR_FAILED;
        }
        pkt->pts = rec->last_audio_pts + 1;
        pkt->dts = pkt->pts;
    }
    rec->last_audio_pts = pkt->pts;

    int write_rc = g_av.av_interleaved_write_frame(rec->ctx, pkt);
    g_av.av_packet_unref(pkt);
    rc = (write_rc < 0) ? HYD_IO_ERR_FAILED : 0;

    pthread_mutex_unlock(&slot->op_mu);
    hyd_rec_release(slot);
    return rc;
}

int32_t hyd_rec_close(uint64_t handle) {
    uint32_t idx = 0;
    if (!hyd_handle_index(handle, &idx)) {
        return HYD_IO_ERR_INVALID_HANDLE;
    }
    pthread_mutex_lock(&g_rec_mu);
    HydRecSlot *slot = &g_rec_slots[idx];
    if (!slot->in_use || slot->closing || slot->handle != handle || !slot->rec) {
        pthread_mutex_unlock(&g_rec_mu);
        return HYD_IO_ERR_INVALID_HANDLE;
    }
    slot->closing = 1;
    slot->handle = 0;
    while (slot->refs > 0) {
        pthread_cond_wait(&g_rec_cond, &g_rec_mu);
    }
    HydRec *rec = slot->rec;
    slot->rec = NULL;
    pthread_mutex_unlock(&g_rec_mu);

    int32_t rc = 0;
    if (rec->header_written) {
        if (rec->prev_video_pkt != NULL) {
            rc = hyd_rec_flush_prev_video_locked(rec, 100000);
        }
        if (g_av.av_write_trailer(rec->ctx) < 0 && rc == 0) {
            rc = HYD_IO_ERR_FAILED;
        }
    }
    if (rec->prev_video_pkt) {
        g_av.av_packet_free(&rec->prev_video_pkt);
    }
    if (rec->pkt) {
        g_av.av_packet_free(&rec->pkt);
    }
    if (rec->ctx) {
        if (rec->ctx->pb) {
            int close_rc = g_av.avio_closep(&rec->ctx->pb);
            if (close_rc < 0 && rc == 0) {
                rc = HYD_IO_ERR_FAILED;
            }
        }
        g_av.avformat_free_context(rec->ctx);
    }
    free(rec);

    pthread_mutex_lock(&g_rec_mu);
    pthread_mutex_destroy(&slot->op_mu);
    slot->in_use = 0;
    slot->closing = 0;
    pthread_mutex_unlock(&g_rec_mu);
    return rc;
}

/* ==========================================================================
 * 2. Linux V4L2 Loopback Sink
 * ========================================================================== */

#if defined(__linux__)

typedef struct HydV4l2 {
    int fd;
    uint32_t width;
    uint32_t height;
    uint32_t pix_fmt;
    uint32_t bytes_per_line;
    size_t frame_size;
    uint8_t *conv_buf;
} HydV4l2;

typedef struct HydV4l2Slot {
    uint64_t handle;
    int in_use;
    int closing;
    uint32_t refs;
    pthread_mutex_t op_mu;
    HydV4l2 *sink;
} HydV4l2Slot;

static pthread_mutex_t g_v4l2_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_v4l2_cond = PTHREAD_COND_INITIALIZER;
static uint32_t g_v4l2_gen = 0;
static HydV4l2Slot g_v4l2_slots[HYD_IO_MAX_SLOTS];

static int hyd_xioctl(int fd, unsigned long request, void *arg) {
    int rc;
    do {
        rc = ioctl(fd, request, arg);
    } while (rc == -1 && errno == EINTR);
    return rc;
}

static HydV4l2Slot *hyd_v4l2_acquire(uint64_t handle) {
    uint32_t idx = 0;
    if (!hyd_handle_index(handle, &idx)) {
        return NULL;
    }
    pthread_mutex_lock(&g_v4l2_mu);
    HydV4l2Slot *slot = &g_v4l2_slots[idx];
    if (!slot->in_use || slot->closing || slot->handle != handle || !slot->sink) {
        pthread_mutex_unlock(&g_v4l2_mu);
        return NULL;
    }
    slot->refs++;
    pthread_mutex_unlock(&g_v4l2_mu);
    return slot;
}

static void hyd_v4l2_release(HydV4l2Slot *slot) {
    pthread_mutex_lock(&g_v4l2_mu);
    slot->refs--;
    if (slot->closing && slot->refs == 0) {
        pthread_cond_broadcast(&g_v4l2_cond);
    }
    pthread_mutex_unlock(&g_v4l2_mu);
}

static int hyd_v4l2_try_fmt(int fd, uint32_t width, uint32_t height,
                            uint32_t pix_fmt, uint32_t min_bpl,
                            uint32_t min_size_image, uint32_t *out_bpl,
                            size_t *out_frame_size) {
    struct v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    fmt.fmt.pix.width = width;
    fmt.fmt.pix.height = height;
    fmt.fmt.pix.pixelformat = pix_fmt;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    fmt.fmt.pix.bytesperline = min_bpl;
    fmt.fmt.pix.sizeimage = min_size_image;
    fmt.fmt.pix.colorspace = (pix_fmt == V4L2_PIX_FMT_YUV420)
                                 ? V4L2_COLORSPACE_SMPTE170M
                                 : V4L2_COLORSPACE_SRGB;

    if (hyd_xioctl(fd, VIDIOC_S_FMT, &fmt) < 0) {
        return 0;
    }
    if (fmt.fmt.pix.pixelformat != pix_fmt ||
        fmt.fmt.pix.width != width ||
        fmt.fmt.pix.height != height) {
        return 0;
    }

    uint32_t bpl = fmt.fmt.pix.bytesperline;
    if (bpl < min_bpl) {
        return 0;
    }
    uint64_t required_size = 0u;
    if (pix_fmt == V4L2_PIX_FMT_BGR32) {
        required_size = (uint64_t)bpl * (uint64_t)height;
    } else if (pix_fmt == V4L2_PIX_FMT_YUV420) {
        if ((bpl & 1u) != 0u) {
            return 0;
        }
        required_size = (uint64_t)bpl * (uint64_t)height +
                        2u * (uint64_t)(bpl / 2u) * (uint64_t)(height / 2u);
    } else {
        return 0;
    }
    if (required_size == 0u || required_size > (uint64_t)UINT32_MAX ||
        required_size > (uint64_t)SIZE_MAX) {
        return 0;
    }
    uint64_t chosen = (uint64_t)fmt.fmt.pix.sizeimage;
    if (chosen < required_size) {
        chosen = required_size;
    }
    if (chosen < (uint64_t)min_size_image || chosen > (uint64_t)SIZE_MAX) {
        return 0;
    }
    *out_bpl = bpl;
    *out_frame_size = (size_t)chosen;
    return 1;
}

static uint8_t hyd_clamp_u8(int v, int lo, int hi) {
    if (v < lo) return (uint8_t)lo;
    if (v > hi) return (uint8_t)hi;
    return (uint8_t)v;
}

/* Converts BGRA8 (`bgra`, row pitch `src_stride`) to BT.601 limited-range
 * planar YUV420P (`dst`, luma pitch `dst_bpl`, chroma pitch `dst_bpl / 2`). */
static void hyd_bgra_to_yuv420p(const uint8_t *bgra, uint32_t src_stride,
                                uint32_t width, uint32_t height,
                                uint8_t *dst, uint32_t dst_bpl) {
    uint32_t uv_bpl = dst_bpl / 2u;
    uint8_t *y_plane = dst;
    uint8_t *u_plane = y_plane + (size_t)dst_bpl * (size_t)height;
    uint8_t *v_plane = u_plane + (size_t)uv_bpl * (size_t)(height / 2u);

    for (uint32_t y = 0u; y < height; y++) {
        const uint8_t *src_row = bgra + (size_t)y * (size_t)src_stride;
        uint8_t *y_row = y_plane + (size_t)y * (size_t)dst_bpl;
        for (uint32_t x = 0u; x < width; x++) {
            int b = (int)src_row[(size_t)x * 4u + 0u];
            int g = (int)src_row[(size_t)x * 4u + 1u];
            int r = (int)src_row[(size_t)x * 4u + 2u];
            int y_val = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16;
            y_row[x] = hyd_clamp_u8(y_val, 16, 235);
        }
    }

    uint32_t half_h = height / 2u;
    uint32_t half_w = width / 2u;
    for (uint32_t cy = 0u; cy < half_h; cy++) {
        const uint8_t *row0 = bgra + (size_t)(cy * 2u) * (size_t)src_stride;
        const uint8_t *row1 = bgra + (size_t)(cy * 2u + 1u) * (size_t)src_stride;
        uint8_t *u_row = u_plane + (size_t)cy * (size_t)uv_bpl;
        uint8_t *v_row = v_plane + (size_t)cy * (size_t)uv_bpl;
        for (uint32_t cx = 0u; cx < half_w; cx++) {
            size_t x0 = (size_t)(cx * 2u) * 4u;
            size_t x1 = x0 + 4u;
            int b = ((int)row0[x0 + 0u] + (int)row0[x1 + 0u] +
                     (int)row1[x0 + 0u] + (int)row1[x1 + 0u] + 2) >> 2;
            int g = ((int)row0[x0 + 1u] + (int)row0[x1 + 1u] +
                     (int)row1[x0 + 1u] + (int)row1[x1 + 1u] + 2) >> 2;
            int r = ((int)row0[x0 + 2u] + (int)row0[x1 + 2u] +
                     (int)row1[x0 + 2u] + (int)row1[x1 + 2u] + 2) >> 2;
            int u_val = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
            int v_val = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
            u_row[cx] = hyd_clamp_u8(u_val, 16, 240);
            v_row[cx] = hyd_clamp_u8(v_val, 16, 240);
        }
    }
}

uint64_t hyd_v4l2_open(const char *dev_path, uint32_t width, uint32_t height) {
    if (!dev_path || dev_path[0] == '\0') {
        return 0;
    }
    if (width == 0u || height == 0u || width > HYD_IO_MAX_DIM || height > HYD_IO_MAX_DIM) {
        return 0;
    }

    int fd = open(dev_path, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return 0;
    }

    struct v4l2_capability cap;
    memset(&cap, 0, sizeof(cap));
    if (hyd_xioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) {
        close(fd);
        return 0;
    }
    uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS)
                        ? cap.device_caps
                        : cap.capabilities;
    if (!(caps & V4L2_CAP_VIDEO_OUTPUT) || !(caps & V4L2_CAP_READWRITE)) {
        close(fd);
        return 0;
    }

    uint32_t pix_fmt = 0u;
    uint32_t bytes_per_line = 0u;
    size_t frame_size = 0u;
    uint64_t bgr_bpl64 = (uint64_t)width * 4u;
    uint64_t bgr_size64 = bgr_bpl64 * (uint64_t)height;
    if (bgr_bpl64 <= (uint64_t)UINT32_MAX && bgr_size64 <= (uint64_t)UINT32_MAX) {
        if (hyd_v4l2_try_fmt(fd, width, height, V4L2_PIX_FMT_BGR32,
                             (uint32_t)bgr_bpl64, (uint32_t)bgr_size64,
                             &bytes_per_line, &frame_size)) {
            pix_fmt = V4L2_PIX_FMT_BGR32;
        }
    }
    if (pix_fmt == 0u && ((width & 1u) == 0u) && ((height & 1u) == 0u)) {
        uint64_t yuv_size64 = ((uint64_t)width * (uint64_t)height * 3u) / 2u;
        if (yuv_size64 <= (uint64_t)UINT32_MAX) {
            if (hyd_v4l2_try_fmt(fd, width, height, V4L2_PIX_FMT_YUV420,
                                 width, (uint32_t)yuv_size64,
                                 &bytes_per_line, &frame_size)) {
                pix_fmt = V4L2_PIX_FMT_YUV420;
            }
        }
    }

    if (pix_fmt == 0u || frame_size == 0u) {
        close(fd);
        return 0;
    }

    uint8_t *conv_buf = NULL;
    if (pix_fmt == V4L2_PIX_FMT_YUV420 ||
        (pix_fmt == V4L2_PIX_FMT_BGR32 && (uint64_t)bytes_per_line != bgr_bpl64)) {
        conv_buf = calloc(1u, frame_size);
        if (!conv_buf) {
            close(fd);
            return 0;
        }
    }

    HydV4l2 *sink = calloc(1, sizeof(*sink));
    if (!sink) {
        free(conv_buf);
        close(fd);
        return 0;
    }
    sink->fd = fd;
    sink->width = width;
    sink->height = height;
    sink->pix_fmt = pix_fmt;
    sink->bytes_per_line = bytes_per_line;
    sink->frame_size = frame_size;
    sink->conv_buf = conv_buf;

    pthread_mutex_lock(&g_v4l2_mu);
    uint32_t free_idx = HYD_IO_MAX_SLOTS;
    for (uint32_t i = 0; i < HYD_IO_MAX_SLOTS; i++) {
        if (!g_v4l2_slots[i].in_use) {
            free_idx = i;
            break;
        }
    }
    if (free_idx == HYD_IO_MAX_SLOTS) {
        pthread_mutex_unlock(&g_v4l2_mu);
        free(conv_buf);
        free(sink);
        close(fd);
        return 0;
    }
    HydV4l2Slot *slot = &g_v4l2_slots[free_idx];
    uint64_t handle = hyd_make_handle(&g_v4l2_gen, free_idx);
    pthread_mutex_init(&slot->op_mu, NULL);
    slot->handle = handle;
    slot->in_use = 1;
    slot->closing = 0;
    slot->refs = 0;
    slot->sink = sink;
    pthread_mutex_unlock(&g_v4l2_mu);
    return handle;
}

static int32_t hyd_v4l2_write_once_locked(HydV4l2 *sink, const uint8_t *data, size_t len) {
    if (len < sink->frame_size) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    ssize_t n;
    do {
        n = write(sink->fd, data, sink->frame_size);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return HYD_IO_ERR_TIMEOUT;
        }
        if (errno == ENODEV || errno == EPIPE) {
            return HYD_IO_ERR_DISCONNECTED;
        }
        return HYD_IO_ERR_FAILED;
    }
    if ((size_t)n != sink->frame_size) {
        return HYD_IO_ERR_FAILED;
    }
    return 0;
}

int32_t hyd_v4l2_write_frame(uint64_t handle, const uint8_t *data, size_t len) {
    if (!data || len == 0) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    HydV4l2Slot *slot = hyd_v4l2_acquire(handle);
    if (!slot) {
        return HYD_IO_ERR_INVALID_HANDLE;
    }
    pthread_mutex_lock(&slot->op_mu);
    int32_t rc = hyd_v4l2_write_once_locked(slot->sink, data, len);
    pthread_mutex_unlock(&slot->op_mu);
    hyd_v4l2_release(slot);
    return rc;
}

int32_t hyd_v4l2_write_decoder_frame(uint64_t v4l2_handle, uint64_t vdec_handle) {
    if (v4l2_handle == 0u || vdec_handle == 0u) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    uint8_t *bgra = NULL;
    uint32_t w = 0u;
    uint32_t h = 0u;
    uint32_t stride = 0u;
    if (hyd_vdec_get_bgra(vdec_handle, &bgra, &w, &h, &stride) < 0 ||
        bgra == NULL || w == 0u || h == 0u || stride == 0u) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    uint64_t min_bgra_stride = (uint64_t)w * 4u;
    if ((uint64_t)stride < min_bgra_stride || (size_t)h > SIZE_MAX / (size_t)stride) {
        return HYD_IO_ERR_INVALID_ARG;
    }

    HydV4l2Slot *slot = hyd_v4l2_acquire(v4l2_handle);
    if (!slot) {
        return HYD_IO_ERR_INVALID_HANDLE;
    }
    pthread_mutex_lock(&slot->op_mu);
    HydV4l2 *sink = slot->sink;
    int32_t rc = HYD_IO_ERR_INVALID_ARG;
    if (w != sink->width || h != sink->height) {
        rc = HYD_IO_ERR_INVALID_ARG;
    } else if (sink->pix_fmt == V4L2_PIX_FMT_YUV420) {
        if (!sink->conv_buf) {
            rc = HYD_IO_ERR_FAILED;
        } else {
            hyd_bgra_to_yuv420p(bgra, stride, w, h, sink->conv_buf, sink->bytes_per_line);
            rc = hyd_v4l2_write_once_locked(sink, sink->conv_buf, sink->frame_size);
        }
    } else if (sink->pix_fmt == V4L2_PIX_FMT_BGR32) {
        size_t src_bytes = (size_t)stride * (size_t)h;
        if (stride == sink->bytes_per_line && src_bytes >= sink->frame_size) {
            rc = hyd_v4l2_write_once_locked(sink, bgra, src_bytes);
        } else {
            if (!sink->conv_buf) {
                sink->conv_buf = calloc(1u, sink->frame_size);
            }
            if (!sink->conv_buf) {
                rc = HYD_IO_ERR_FAILED;
            } else {
                for (uint32_t y = 0u; y < h; y++) {
                    memcpy(sink->conv_buf + (size_t)y * (size_t)sink->bytes_per_line,
                           bgra + (size_t)y * (size_t)stride,
                           (size_t)min_bgra_stride);
                }
                rc = hyd_v4l2_write_once_locked(sink, sink->conv_buf, sink->frame_size);
            }
        }
    }
    pthread_mutex_unlock(&slot->op_mu);
    hyd_v4l2_release(slot);
    return rc;
}

void hyd_v4l2_close(uint64_t handle) {
    uint32_t idx = 0;
    if (!hyd_handle_index(handle, &idx)) {
        return;
    }
    pthread_mutex_lock(&g_v4l2_mu);
    HydV4l2Slot *slot = &g_v4l2_slots[idx];
    if (!slot->in_use || slot->closing || slot->handle != handle || !slot->sink) {
        pthread_mutex_unlock(&g_v4l2_mu);
        return;
    }
    slot->closing = 1;
    slot->handle = 0;
    while (slot->refs > 0) {
        pthread_cond_wait(&g_v4l2_cond, &g_v4l2_mu);
    }
    HydV4l2 *sink = slot->sink;
    slot->sink = NULL;
    pthread_mutex_unlock(&g_v4l2_mu);

    free(sink->conv_buf);
    close(sink->fd);
    free(sink);

    pthread_mutex_lock(&g_v4l2_mu);
    pthread_mutex_destroy(&slot->op_mu);
    slot->in_use = 0;
    slot->closing = 0;
    pthread_mutex_unlock(&g_v4l2_mu);
}

#else

uint64_t hyd_v4l2_open(const char *dev_path, uint32_t width, uint32_t height) {
    (void)dev_path;
    (void)width;
    (void)height;
    return 0;
}

int32_t hyd_v4l2_write_frame(uint64_t handle, const uint8_t *data, size_t len) {
    (void)handle;
    (void)data;
    (void)len;
    return HYD_IO_ERR_UNAVAILABLE;
}

int32_t hyd_v4l2_write_decoder_frame(uint64_t v4l2_handle, uint64_t vdec_handle) {
    (void)v4l2_handle;
    (void)vdec_handle;
    return HYD_IO_ERR_UNAVAILABLE;
}

void hyd_v4l2_close(uint64_t handle) {
    (void)handle;
}

#endif

/* ==========================================================================
 * 3. Direct USB / ADB Bulk Transport & AOA2 HID (libusb-1.0.so.0 via dlopen)
 * ========================================================================== */

typedef struct HydUsbApi {
    pthread_mutex_t mu;
    int tried;
    int ok;
    void *lib;

    const struct libusb_version *(LIBUSB_CALL *libusb_get_version)(void);
    int (LIBUSB_CALL *libusb_init)(libusb_context **ctx);
    void (LIBUSB_CALL *libusb_exit)(libusb_context *ctx);
    ssize_t (LIBUSB_CALL *libusb_get_device_list)(libusb_context *ctx, libusb_device ***list);
    void (LIBUSB_CALL *libusb_free_device_list)(libusb_device **list, int unref_devices);
    int (LIBUSB_CALL *libusb_get_device_descriptor)(libusb_device *dev, struct libusb_device_descriptor *desc);
    int (LIBUSB_CALL *libusb_get_active_config_descriptor)(libusb_device *dev, struct libusb_config_descriptor **config);
    void (LIBUSB_CALL *libusb_free_config_descriptor)(struct libusb_config_descriptor *config);
    int (LIBUSB_CALL *libusb_open)(libusb_device *dev, libusb_device_handle **dev_handle);
    void (LIBUSB_CALL *libusb_close)(libusb_device_handle *dev_handle);
    int (LIBUSB_CALL *libusb_claim_interface)(libusb_device_handle *dev_handle, int interface_number);
    int (LIBUSB_CALL *libusb_release_interface)(libusb_device_handle *dev_handle, int interface_number);
    int (LIBUSB_CALL *libusb_bulk_transfer)(libusb_device_handle *dev_handle, unsigned char endpoint, unsigned char *data, int length, int *actual_length, unsigned int timeout);
    int (LIBUSB_CALL *libusb_control_transfer)(libusb_device_handle *dev_handle, uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue, uint16_t wIndex, unsigned char *data, uint16_t wLength, unsigned int timeout);
    int (LIBUSB_CALL *libusb_get_string_descriptor_ascii)(libusb_device_handle *dev_handle, uint8_t desc_index, unsigned char *data, int length);
    int (LIBUSB_CALL *libusb_get_max_packet_size)(libusb_device *dev, unsigned char endpoint);
} HydUsbApi;

static HydUsbApi g_usb = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
};

static int hyd_usb_load(void) {
    pthread_mutex_lock(&g_usb.mu);
    if (g_usb.tried) {
        int ok = g_usb.ok;
        pthread_mutex_unlock(&g_usb.mu);
        return ok;
    }
    g_usb.tried = 1;

#if defined(__APPLE__)
    static const char *const k_libusb_candidates[] = {
        "/opt/homebrew/lib/libusb-1.0.0.dylib",
        "/opt/homebrew/lib/libusb-1.0.dylib",
        "/usr/local/lib/libusb-1.0.0.dylib",
        "/usr/local/lib/libusb-1.0.dylib",
        "libusb-1.0.0.dylib",
        "libusb-1.0.dylib",
        NULL,
    };
    void *lib = hyd_dlopen_first(k_libusb_candidates);
#else
    void *lib = dlopen("libusb-1.0.so.0", RTLD_LAZY | RTLD_LOCAL);
#endif
    if (!lib) {
        pthread_mutex_unlock(&g_usb.mu);
        return 0;
    }
    g_usb.lib = lib;

#define HYD_LOAD_USB(field) \
    do { \
        void *hyd_sym_ = dlsym(lib, #field); \
        if (!hyd_sym_) { \
            goto fail; \
        } \
        memcpy(&g_usb.field, &hyd_sym_, sizeof(hyd_sym_)); \
    } while (0)

    HYD_LOAD_USB(libusb_get_version);
    HYD_LOAD_USB(libusb_init);
    HYD_LOAD_USB(libusb_exit);
    HYD_LOAD_USB(libusb_get_device_list);
    HYD_LOAD_USB(libusb_free_device_list);
    HYD_LOAD_USB(libusb_get_device_descriptor);
    HYD_LOAD_USB(libusb_get_active_config_descriptor);
    HYD_LOAD_USB(libusb_free_config_descriptor);
    HYD_LOAD_USB(libusb_open);
    HYD_LOAD_USB(libusb_close);
    HYD_LOAD_USB(libusb_claim_interface);
    HYD_LOAD_USB(libusb_release_interface);
    HYD_LOAD_USB(libusb_bulk_transfer);
    HYD_LOAD_USB(libusb_control_transfer);
    HYD_LOAD_USB(libusb_get_string_descriptor_ascii);
    HYD_LOAD_USB(libusb_get_max_packet_size);

#undef HYD_LOAD_USB

    g_usb.ok = 1;
    pthread_mutex_unlock(&g_usb.mu);
    return 1;

fail:
    dlclose(lib);
    g_usb.lib = NULL;
    pthread_mutex_unlock(&g_usb.mu);
    return 0;
}

typedef struct HydUsb {
    libusb_context *ctx;
    libusb_device_handle *dev_handle;
    uint8_t iface_num;
    uint8_t ep_in;
    uint8_t ep_out;
    uint16_t max_packet_size;
    int claimed_iface;
} HydUsb;

typedef struct HydUsbSlot {
    uint64_t handle;
    int in_use;
    int closing;
    uint32_t refs;
    HydUsb *usb;
} HydUsbSlot;

static pthread_mutex_t g_usb_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_usb_cond = PTHREAD_COND_INITIALIZER;
static uint32_t g_usb_gen = 0;
static HydUsbSlot g_usb_slots[HYD_IO_MAX_SLOTS];

static HydUsbSlot *hyd_usb_acquire(uint64_t handle) {
    uint32_t idx = 0;
    if (!hyd_handle_index(handle, &idx)) {
        return NULL;
    }
    pthread_mutex_lock(&g_usb_mu);
    HydUsbSlot *slot = &g_usb_slots[idx];
    if (!slot->in_use || slot->closing || slot->handle != handle || !slot->usb) {
        pthread_mutex_unlock(&g_usb_mu);
        return NULL;
    }
    slot->refs++;
    pthread_mutex_unlock(&g_usb_mu);
    return slot;
}

static void hyd_usb_release(HydUsbSlot *slot) {
    pthread_mutex_lock(&g_usb_mu);
    slot->refs--;
    if (slot->closing && slot->refs == 0) {
        pthread_cond_broadcast(&g_usb_cond);
    }
    pthread_mutex_unlock(&g_usb_mu);
}

static int32_t hyd_usb_map_error(int rc) {
    if (rc == LIBUSB_ERROR_TIMEOUT) {
        return HYD_IO_ERR_TIMEOUT;
    }
    if (rc == LIBUSB_ERROR_NO_DEVICE || rc == LIBUSB_ERROR_NOT_FOUND) {
        return HYD_IO_ERR_DISCONNECTED;
    }
    return HYD_IO_ERR_FAILED;
}

static int hyd_usb_find_adb_interface(libusb_device *dev, uint8_t *out_iface,
                                      uint8_t *out_ep_in, uint8_t *out_ep_out,
                                      uint16_t *out_max_pkt) {
    struct libusb_config_descriptor *cfg = NULL;
    if (g_usb.libusb_get_active_config_descriptor(dev, &cfg) < 0 || !cfg) {
        return 0;
    }

    int found = 0;
    for (uint8_t i = 0; i < cfg->bNumInterfaces && !found; i++) {
        const struct libusb_interface *iface = &cfg->interface[i];
        for (int a = 0; a < iface->num_altsetting && !found; a++) {
            const struct libusb_interface_descriptor *alt = &iface->altsetting[a];
            if (alt->bInterfaceClass != HYD_ADB_CLASS ||
                alt->bInterfaceSubClass != HYD_ADB_SUBCLASS ||
                alt->bInterfaceProtocol != HYD_ADB_PROTOCOL) {
                continue;
            }
            uint8_t ep_in = 0;
            uint8_t ep_out = 0;
            uint16_t in_max = 0;
            uint16_t out_max = 0;
            for (uint8_t e = 0; e < alt->bNumEndpoints; e++) {
                const struct libusb_endpoint_descriptor *ep = &alt->endpoint[e];
                if ((ep->bmAttributes & 0x03u) != LIBUSB_TRANSFER_TYPE_BULK) {
                    continue;
                }
                uint16_t pkt = ep->wMaxPacketSize & 0x07FFu;
                if ((ep->bEndpointAddress & 0x80u) == LIBUSB_ENDPOINT_IN) {
                    if (ep_in == 0u) {
                        ep_in = ep->bEndpointAddress;
                        in_max = pkt;
                    }
                } else if (ep_out == 0u) {
                    ep_out = ep->bEndpointAddress;
                    out_max = pkt;
                }
            }
            if (ep_in != 0u && ep_out != 0u) {
                uint16_t max_pkt = out_max != 0u ? out_max : in_max;
                if (max_pkt == 0u) {
                    int probed = g_usb.libusb_get_max_packet_size(dev, ep_out);
                    max_pkt = (probed > 0 && probed <= 0xFFFF) ? (uint16_t)probed : 512u;
                }
                if (out_iface) {
                    *out_iface = alt->bInterfaceNumber;
                }
                if (out_ep_in) {
                    *out_ep_in = ep_in;
                }
                if (out_ep_out) {
                    *out_ep_out = ep_out;
                }
                if (out_max_pkt) {
                    *out_max_pkt = max_pkt;
                }
                found = 1;
            }
        }
    }

    g_usb.libusb_free_config_descriptor(cfg);
    return found;
}

int32_t hyd_usb_probe_version(void) {
    if (!hyd_usb_load()) {
        return 0;
    }
    const struct libusb_version *v = g_usb.libusb_get_version();
    if (!v) {
        return 0;
    }
    return (int32_t)v->major * 10000 + (int32_t)v->minor * 100 + (int32_t)v->micro;
}

int32_t hyd_usb_probe_adb(int32_t *out_device_count) {
    if (out_device_count) {
        *out_device_count = 0;
    }
    if (!hyd_usb_load()) {
        return HYD_IO_ERR_UNAVAILABLE;
    }
    libusb_context *ctx = NULL;
    if (g_usb.libusb_init(&ctx) != LIBUSB_SUCCESS || !ctx) {
        return HYD_IO_ERR_FAILED;
    }
    libusb_device **list = NULL;
    ssize_t n = g_usb.libusb_get_device_list(ctx, &list);
    if (n < 0) {
        g_usb.libusb_exit(ctx);
        return HYD_IO_ERR_FAILED;
    }

    int32_t count = 0;
    for (ssize_t i = 0; i < n; i++) {
        if (hyd_usb_find_adb_interface(list[i], NULL, NULL, NULL, NULL)) {
            if (count < INT32_MAX) {
                count++;
            }
        }
    }
    g_usb.libusb_free_device_list(list, 1);
    g_usb.libusb_exit(ctx);
    if (out_device_count) {
        *out_device_count = count;
    }
    return 0;
}

int32_t hyd_usb_count_adb_devices(void) {
    int32_t count = 0;
    int32_t rc = hyd_usb_probe_adb(&count);
    return (rc == 0) ? count : rc;
}

static uint64_t hyd_usb_register_slot(HydUsb *usb) {
    pthread_mutex_lock(&g_usb_mu);
    uint32_t free_idx = HYD_IO_MAX_SLOTS;
    for (uint32_t i = 0; i < HYD_IO_MAX_SLOTS; i++) {
        if (!g_usb_slots[i].in_use) {
            free_idx = i;
            break;
        }
    }
    if (free_idx == HYD_IO_MAX_SLOTS) {
        pthread_mutex_unlock(&g_usb_mu);
        return 0;
    }
    HydUsbSlot *slot = &g_usb_slots[free_idx];
    uint64_t handle = hyd_make_handle(&g_usb_gen, free_idx);
    slot->handle = handle;
    slot->in_use = 1;
    slot->closing = 0;
    slot->refs = 0;
    slot->usb = usb;
    pthread_mutex_unlock(&g_usb_mu);
    return handle;
}

static _Thread_local int32_t g_usb_last_open_error = HYD_USB_ERR_OK;

int32_t hyd_usb_last_open_error(void) {
    return g_usb_last_open_error;
}

static int32_t hyd_usb_classify_libusb_open_err(int rc) {
    if (rc == LIBUSB_ERROR_BUSY) {
        return HYD_USB_ERR_BUSY;
    }
    if (rc == LIBUSB_ERROR_ACCESS) {
        return HYD_USB_ERR_ACCESS;
    }
    if (rc == LIBUSB_ERROR_NO_DEVICE || rc == LIBUSB_ERROR_NOT_FOUND) {
        return HYD_USB_ERR_NO_DEVICE;
    }
    return HYD_USB_ERR_IO;
}

static int hyd_usb_open_err_priority(int32_t err) {
    switch (err) {
        case HYD_USB_ERR_BUSY:
            return 5;
        case HYD_USB_ERR_ACCESS:
            return 4;
        case HYD_USB_ERR_AMBIGUOUS:
            return 3;
        case HYD_USB_ERR_IO:
            return 2;
        case HYD_USB_ERR_NO_DEVICE:
            return 1;
        default:
            return 0;
    }
}

static int32_t hyd_usb_prefer_open_err(int32_t cur, int32_t next) {
    return (hyd_usb_open_err_priority(next) > hyd_usb_open_err_priority(cur))
               ? next
               : cur;
}

uint64_t hyd_usb_open_adb(const char *serial_or_null,
                          uint16_t *out_max_packet_size) {
    g_usb_last_open_error = HYD_USB_ERR_OK;
    if (out_max_packet_size) {
        *out_max_packet_size = 0;
    }
    if (!hyd_usb_load()) {
        g_usb_last_open_error = HYD_USB_ERR_NO_LIBUSB;
        return 0;
    }

    libusb_context *ctx = NULL;
    if (g_usb.libusb_init(&ctx) != LIBUSB_SUCCESS || !ctx) {
        g_usb_last_open_error = HYD_USB_ERR_IO;
        return 0;
    }
    libusb_device **list = NULL;
    ssize_t n = g_usb.libusb_get_device_list(ctx, &list);
    if (n < 0) {
        g_usb_last_open_error = HYD_USB_ERR_IO;
        g_usb.libusb_exit(ctx);
        return 0;
    }

    int filter_serial = (serial_or_null != NULL && serial_or_null[0] != '\0');
    libusb_device_handle *matched_handle = NULL;
    uint8_t matched_iface = 0;
    uint8_t matched_ep_in = 0;
    uint8_t matched_ep_out = 0;
    uint16_t matched_max_pkt = 0;
    int32_t open_err = HYD_USB_ERR_NO_DEVICE;

    if (!filter_serial) {
        libusb_device *sole_dev = NULL;
        size_t adb_count = 0u;
        for (ssize_t i = 0; i < n; i++) {
            uint8_t iface_num = 0;
            uint8_t ep_in = 0;
            uint8_t ep_out = 0;
            uint16_t max_pkt = 0;
            if (!hyd_usb_find_adb_interface(list[i], &iface_num, &ep_in, &ep_out, &max_pkt)) {
                continue;
            }
            adb_count++;
            if (adb_count == 1u) {
                sole_dev = list[i];
                matched_iface = iface_num;
                matched_ep_in = ep_in;
                matched_ep_out = ep_out;
                matched_max_pkt = max_pkt;
            } else {
                sole_dev = NULL;
                break;
            }
        }
        if (adb_count > 1u) {
            open_err = HYD_USB_ERR_AMBIGUOUS;
        } else if (adb_count == 1u && sole_dev != NULL) {
            libusb_device_handle *dh = NULL;
            int orc = g_usb.libusb_open(sole_dev, &dh);
            if (orc < 0 || dh == NULL) {
                open_err = (orc < 0) ? hyd_usb_classify_libusb_open_err(orc) : HYD_USB_ERR_IO;
            } else {
                int crc = g_usb.libusb_claim_interface(dh, (int)matched_iface);
                if (crc >= 0) {
                    matched_handle = dh;
                } else {
                    open_err = hyd_usb_classify_libusb_open_err(crc);
                    g_usb.libusb_close(dh);
                }
            }
        }
    } else {
        for (ssize_t i = 0; i < n; i++) {
            uint8_t iface_num = 0;
            uint8_t ep_in = 0;
            uint8_t ep_out = 0;
            uint16_t max_pkt = 0;
            if (!hyd_usb_find_adb_interface(list[i], &iface_num, &ep_in, &ep_out, &max_pkt)) {
                continue;
            }
            struct libusb_device_descriptor desc;
            if (g_usb.libusb_get_device_descriptor(list[i], &desc) < 0) {
                continue;
            }
            libusb_device_handle *dh = NULL;
            int orc = g_usb.libusb_open(list[i], &dh);
            if (orc < 0 || !dh) {
                int32_t mapped = (orc < 0) ? hyd_usb_classify_libusb_open_err(orc) : HYD_USB_ERR_IO;
                open_err = hyd_usb_prefer_open_err(open_err, mapped);
                continue;
            }
            if (desc.iSerialNumber == 0u) {
                g_usb.libusb_close(dh);
                continue;
            }
            unsigned char serial_buf[256];
            int slen = g_usb.libusb_get_string_descriptor_ascii(
                dh, desc.iSerialNumber, serial_buf, (int)(sizeof(serial_buf) - 1u));
            if (slen < 0) {
                open_err = hyd_usb_prefer_open_err(open_err, hyd_usb_classify_libusb_open_err(slen));
                g_usb.libusb_close(dh);
                continue;
            }
            serial_buf[slen] = '\0';
            if (strcmp((const char *)serial_buf, serial_or_null) != 0) {
                g_usb.libusb_close(dh);
                continue;
            }
            int crc = g_usb.libusb_claim_interface(dh, (int)iface_num);
            if (crc < 0) {
                open_err = hyd_usb_classify_libusb_open_err(crc);
                g_usb.libusb_close(dh);
                break;
            }
            matched_handle = dh;
            matched_iface = iface_num;
            matched_ep_in = ep_in;
            matched_ep_out = ep_out;
            matched_max_pkt = max_pkt;
            break;
        }
    }

    g_usb.libusb_free_device_list(list, 1);

    if (!matched_handle) {
        g_usb_last_open_error = (open_err == HYD_USB_ERR_OK) ? HYD_USB_ERR_NO_DEVICE : open_err;
        g_usb.libusb_exit(ctx);
        return 0;
    }

    HydUsb *usb = calloc(1, sizeof(*usb));
    if (!usb) {
        g_usb_last_open_error = HYD_USB_ERR_IO;
        g_usb.libusb_release_interface(matched_handle, (int)matched_iface);
        g_usb.libusb_close(matched_handle);
        g_usb.libusb_exit(ctx);
        return 0;
    }
    usb->ctx = ctx;
    usb->dev_handle = matched_handle;
    usb->iface_num = matched_iface;
    usb->ep_in = matched_ep_in;
    usb->ep_out = matched_ep_out;
    usb->max_packet_size = matched_max_pkt;
    usb->claimed_iface = 1;

    uint64_t handle = hyd_usb_register_slot(usb);
    if (handle == 0u) {
        g_usb_last_open_error = HYD_USB_ERR_IO;
        free(usb);
        g_usb.libusb_release_interface(matched_handle, (int)matched_iface);
        g_usb.libusb_close(matched_handle);
        g_usb.libusb_exit(ctx);
        return 0;
    }

    if (out_max_packet_size) {
        *out_max_packet_size = matched_max_pkt;
    }
    g_usb_last_open_error = HYD_USB_ERR_OK;
    return handle;
}

uint64_t hyd_usb_open_aoa(const char *serial_or_null) {
    g_usb_last_open_error = HYD_USB_ERR_OK;
    if (!hyd_usb_load()) {
        g_usb_last_open_error = HYD_USB_ERR_NO_LIBUSB;
        return 0;
    }

    libusb_context *ctx = NULL;
    if (g_usb.libusb_init(&ctx) != LIBUSB_SUCCESS || !ctx) {
        g_usb_last_open_error = HYD_USB_ERR_IO;
        return 0;
    }
    libusb_device **list = NULL;
    ssize_t n = g_usb.libusb_get_device_list(ctx, &list);
    if (n < 0) {
        g_usb_last_open_error = HYD_USB_ERR_IO;
        g_usb.libusb_exit(ctx);
        return 0;
    }

    int filter_serial = (serial_or_null != NULL && serial_or_null[0] != '\0');
    libusb_device_handle *matched_handle = NULL;
    size_t match_count = 0u;
    int32_t open_err = HYD_USB_ERR_NO_DEVICE;

    for (ssize_t i = 0; i < n; i++) {
        struct libusb_device_descriptor desc;
        if (g_usb.libusb_get_device_descriptor(list[i], &desc) < 0) {
            continue;
        }
        if (desc.bDeviceClass == 9u || desc.iSerialNumber == 0u) {
            continue;
        }
        libusb_device_handle *dh = NULL;
        int orc = g_usb.libusb_open(list[i], &dh);
        if (orc < 0 || !dh) {
            int32_t mapped = (orc < 0) ? hyd_usb_classify_libusb_open_err(orc) : HYD_USB_ERR_IO;
            open_err = hyd_usb_prefer_open_err(open_err, mapped);
            continue;
        }
        unsigned char serial_buf[256];
        int slen = g_usb.libusb_get_string_descriptor_ascii(
            dh, desc.iSerialNumber, serial_buf, (int)(sizeof(serial_buf) - 1u));
        if (slen <= 0) {
            if (slen < 0) {
                open_err = hyd_usb_prefer_open_err(open_err, hyd_usb_classify_libusb_open_err(slen));
            }
            g_usb.libusb_close(dh);
            continue;
        }
        serial_buf[slen] = '\0';
        if (filter_serial && strcmp((const char *)serial_buf, serial_or_null) != 0) {
            g_usb.libusb_close(dh);
            continue;
        }
        match_count++;
        if (match_count == 1u) {
            matched_handle = dh;
        } else {
            open_err = HYD_USB_ERR_AMBIGUOUS;
            g_usb.libusb_close(dh);
            if (matched_handle) {
                g_usb.libusb_close(matched_handle);
                matched_handle = NULL;
            }
            break;
        }
    }

    g_usb.libusb_free_device_list(list, 1);

    if (match_count != 1u || !matched_handle) {
        g_usb_last_open_error = (match_count > 1u) ? HYD_USB_ERR_AMBIGUOUS : open_err;
        g_usb.libusb_exit(ctx);
        return 0;
    }

    HydUsb *usb = calloc(1, sizeof(*usb));
    if (!usb) {
        g_usb_last_open_error = HYD_USB_ERR_IO;
        g_usb.libusb_close(matched_handle);
        g_usb.libusb_exit(ctx);
        return 0;
    }
    usb->ctx = ctx;
    usb->dev_handle = matched_handle;
    usb->claimed_iface = 0;

    uint64_t handle = hyd_usb_register_slot(usb);
    if (handle == 0u) {
        g_usb_last_open_error = HYD_USB_ERR_IO;
        free(usb);
        g_usb.libusb_close(matched_handle);
        g_usb.libusb_exit(ctx);
        return 0;
    }
    g_usb_last_open_error = HYD_USB_ERR_OK;
    return handle;
}

int32_t hyd_usb_bulk_write(uint64_t handle, const uint8_t *data, uint32_t len,
                           int32_t send_zlp, uint32_t timeout_ms) {
    if ((len > 0u && !data) || len > (uint32_t)INT_MAX) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    HydUsbSlot *slot = hyd_usb_acquire(handle);
    if (!slot) {
        return HYD_IO_ERR_INVALID_HANDLE;
    }
    HydUsb *usb = slot->usb;
    if (!usb->claimed_iface || usb->ep_out == 0u) {
        hyd_usb_release(slot);
        return HYD_IO_ERR_INVALID_ARG;
    }

    uint32_t sent = 0;
    while (sent < len) {
        int transferred = 0;
        unsigned char *ptr = (unsigned char *)(data + sent);
        int rc = g_usb.libusb_bulk_transfer(usb->dev_handle, usb->ep_out, ptr,
                                            (int)(len - sent), &transferred,
                                            timeout_ms);
        if (transferred > 0) {
            sent += (uint32_t)transferred;
        }
        if (rc != LIBUSB_SUCCESS) {
            hyd_usb_release(slot);
            return hyd_usb_map_error(rc);
        }
        if (transferred == 0) {
            hyd_usb_release(slot);
            return HYD_IO_ERR_FAILED;
        }
    }

    if (send_zlp != 0) {
        int zlp_transferred = 0;
        int rc = g_usb.libusb_bulk_transfer(usb->dev_handle, usb->ep_out, NULL, 0,
                                            &zlp_transferred, timeout_ms);
        if (rc != LIBUSB_SUCCESS) {
            hyd_usb_release(slot);
            return hyd_usb_map_error(rc);
        }
    }

    hyd_usb_release(slot);
    return (int32_t)sent;
}

int32_t hyd_usb_bulk_read(uint64_t handle, uint8_t *out_buf, uint32_t cap,
                          uint32_t timeout_ms) {
    if (!out_buf || cap == 0u || cap > (uint32_t)INT_MAX) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    HydUsbSlot *slot = hyd_usb_acquire(handle);
    if (!slot) {
        return HYD_IO_ERR_INVALID_HANDLE;
    }
    HydUsb *usb = slot->usb;
    if (!usb->claimed_iface || usb->ep_in == 0u) {
        hyd_usb_release(slot);
        return HYD_IO_ERR_INVALID_ARG;
    }

    int transferred = 0;
    int rc = g_usb.libusb_bulk_transfer(usb->dev_handle, usb->ep_in,
                                        (unsigned char *)out_buf, (int)cap,
                                        &transferred, timeout_ms);
    hyd_usb_release(slot);

    if (rc == LIBUSB_SUCCESS) {
        return (transferred >= 0) ? (int32_t)transferred : HYD_IO_ERR_FAILED;
    }
    if (rc == LIBUSB_ERROR_TIMEOUT && transferred > 0) {
        return (int32_t)transferred;
    }
    return hyd_usb_map_error(rc);
}

int32_t hyd_usb_aoa_register_hid(uint64_t handle, uint16_t accessory_id,
                                 uint16_t desc_len) {
    HydUsbSlot *slot = hyd_usb_acquire(handle);
    if (!slot) {
        return HYD_IO_ERR_INVALID_HANDLE;
    }
    HydUsb *usb = slot->usb;
    uint8_t req_type = (uint8_t)(LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR);
    int rc = g_usb.libusb_control_transfer(usb->dev_handle, req_type,
                                           HYD_AOA_REGISTER_HID, accessory_id,
                                           desc_len, NULL, 0,
                                           HYD_AOA_DEFAULT_TIMEOUT_MS);
    hyd_usb_release(slot);
    return (rc < 0) ? hyd_usb_map_error(rc) : 0;
}

int32_t hyd_usb_aoa_set_hid_report_desc(uint64_t handle, uint16_t accessory_id,
                                        const uint8_t *desc, uint16_t desc_len) {
    if (!desc || desc_len == 0u) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    HydUsbSlot *slot = hyd_usb_acquire(handle);
    if (!slot) {
        return HYD_IO_ERR_INVALID_HANDLE;
    }
    HydUsb *usb = slot->usb;
    uint8_t req_type = (uint8_t)(LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR);

    uint32_t offset = 0u;
    int32_t out_rc = 0;
    while (offset < (uint32_t)desc_len) {
        uint32_t remain = (uint32_t)desc_len - offset;
        uint16_t chunk = (remain > HYD_AOA_DESC_CHUNK_BYTES)
                             ? (uint16_t)HYD_AOA_DESC_CHUNK_BYTES
                             : (uint16_t)remain;
        int rc = g_usb.libusb_control_transfer(
            usb->dev_handle, req_type, HYD_AOA_SET_HID_REPORT_DESC,
            accessory_id, (uint16_t)offset, (unsigned char *)(desc + offset),
            chunk, HYD_AOA_DEFAULT_TIMEOUT_MS);
        if (rc < 0) {
            out_rc = hyd_usb_map_error(rc);
            break;
        }
        if (rc == 0) {
            out_rc = HYD_IO_ERR_FAILED;
            break;
        }
        offset += (uint32_t)rc;
    }

    hyd_usb_release(slot);
    return out_rc;
}

int32_t hyd_usb_aoa_send_hid_event(uint64_t handle, uint16_t accessory_id,
                                   const uint8_t *report, uint16_t report_len) {
    if (!report || report_len == 0u) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    HydUsbSlot *slot = hyd_usb_acquire(handle);
    if (!slot) {
        return HYD_IO_ERR_INVALID_HANDLE;
    }
    HydUsb *usb = slot->usb;
    uint8_t req_type = (uint8_t)(LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR);
    int rc = g_usb.libusb_control_transfer(
        usb->dev_handle, req_type, HYD_AOA_SEND_HID_EVENT, accessory_id, 0u,
        (unsigned char *)report, report_len, HYD_AOA_DEFAULT_TIMEOUT_MS);
    hyd_usb_release(slot);
    if (rc < 0) {
        return hyd_usb_map_error(rc);
    }
    return (rc == (int)report_len) ? 0 : HYD_IO_ERR_FAILED;
}

int32_t hyd_usb_aoa_unregister_hid(uint64_t handle, uint16_t accessory_id) {
    HydUsbSlot *slot = hyd_usb_acquire(handle);
    if (!slot) {
        return HYD_IO_ERR_INVALID_HANDLE;
    }
    HydUsb *usb = slot->usb;
    uint8_t req_type = (uint8_t)(LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR);
    int rc = g_usb.libusb_control_transfer(usb->dev_handle, req_type,
                                           HYD_AOA_UNREGISTER_HID, accessory_id,
                                           0u, NULL, 0,
                                           HYD_AOA_DEFAULT_TIMEOUT_MS);
    hyd_usb_release(slot);
    return (rc < 0) ? hyd_usb_map_error(rc) : 0;
}

void hyd_usb_close(uint64_t handle) {
    uint32_t idx = 0;
    if (!hyd_handle_index(handle, &idx)) {
        return;
    }
    pthread_mutex_lock(&g_usb_mu);
    HydUsbSlot *slot = &g_usb_slots[idx];
    if (!slot->in_use || slot->closing || slot->handle != handle || !slot->usb) {
        pthread_mutex_unlock(&g_usb_mu);
        return;
    }
    slot->closing = 1;
    slot->handle = 0;
    while (slot->refs > 0) {
        pthread_cond_wait(&g_usb_cond, &g_usb_mu);
    }
    HydUsb *usb = slot->usb;
    slot->usb = NULL;
    pthread_mutex_unlock(&g_usb_mu);

    if (usb->claimed_iface) {
        g_usb.libusb_release_interface(usb->dev_handle, (int)usb->iface_num);
    }
    g_usb.libusb_close(usb->dev_handle);
    g_usb.libusb_exit(usb->ctx);
    free(usb);

    pthread_mutex_lock(&g_usb_mu);
    slot->in_use = 0;
    slot->closing = 0;
    pthread_mutex_unlock(&g_usb_mu);
}

/* ==========================================================================
 * 4. POSIX IPC Directory & Socket Permission Hardening
 * ========================================================================== */

static int hyd_ipc_mono_now_ms(uint64_t *out_ms) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    if (ts.tv_sec < 0 || ts.tv_nsec < 0) {
        return 0;
    }
    *out_ms = (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
    return 1;
}

static int32_t hyd_ipc_open_parent_dir(const char *path,
                                       int *out_dir_fd,
                                       const char **out_base,
                                       struct stat *out_dst,
                                       int *out_errno) {
    if (out_dir_fd) {
        *out_dir_fd = -1;
    }
    if (out_base) {
        *out_base = NULL;
    }
    if (out_errno) {
        *out_errno = 0;
    }
    if (!path || path[0] == '\0') {
        return HYD_IO_ERR_INVALID_ARG;
    }
    size_t len = strlen(path);
    if (len == 0u || path[len - 1u] == '/') {
        return HYD_IO_ERR_FAILED;
    }
    const char *slash = strrchr(path, '/');
    const char *base = slash ? (slash + 1u) : path;
    if (base[0] == '\0' || strcmp(base, ".") == 0 || strcmp(base, "..") == 0) {
        return HYD_IO_ERR_FAILED;
    }
    char *parent = NULL;
    const char *parent_path = ".";
    if (slash == path) {
        parent_path = "/";
    } else if (slash != NULL) {
        size_t plen = (size_t)(slash - path);
        parent = (char *)malloc(plen + 1u);
        if (!parent) {
            return HYD_IO_ERR_FAILED;
        }
        memcpy(parent, path, plen);
        parent[plen] = '\0';
        parent_path = parent;
    }

    int dir_fd = open(parent_path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    int open_err = errno;
    free(parent);
    if (dir_fd < 0) {
        if (out_errno) {
            *out_errno = open_err;
        }
        return HYD_IO_ERR_FAILED;
    }

    struct stat dst;
    if (fstat(dir_fd, &dst) != 0) {
        int stat_err = errno;
        close(dir_fd);
        if (out_errno) {
            *out_errno = stat_err;
        }
        return HYD_IO_ERR_FAILED;
    }
    if (!S_ISDIR(dst.st_mode) || dst.st_uid != geteuid()) {
        close(dir_fd);
        return HYD_IO_ERR_FAILED;
    }
    if (out_dir_fd) {
        *out_dir_fd = dir_fd;
    } else {
        close(dir_fd);
    }
    if (out_base) {
        *out_base = base;
    }
    if (out_dst) {
        *out_dst = dst;
    }
    return 0;
}

int32_t hyd_ipc_harden_dir(const char *path) {
    if (!path || path[0] == '\0') {
        return HYD_IO_ERR_INVALID_ARG;
    }
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return HYD_IO_ERR_FAILED;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return HYD_IO_ERR_FAILED;
    }
    if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid()) {
        close(fd);
        return HYD_IO_ERR_FAILED;
    }
    if (fchmod(fd, 0700) != 0) {
        close(fd);
        return HYD_IO_ERR_FAILED;
    }
    close(fd);
    return 0;
}

int32_t hyd_ipc_verify_dir_no_symlink(const char *path) {
    if (!path || path[0] == '\0') {
        return HYD_IO_ERR_INVALID_ARG;
    }
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return HYD_IO_ERR_FAILED;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return HYD_IO_ERR_FAILED;
    }
    close(fd);
    if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid()) {
        return HYD_IO_ERR_FAILED;
    }
    return 0;
}

int32_t hyd_ipc_path_exists_nofollow(const char *path) {
    if (!path || path[0] == '\0') {
        return HYD_IO_ERR_INVALID_ARG;
    }
    int dir_fd = -1;
    const char *base = NULL;
    int32_t prc = hyd_ipc_open_parent_dir(path, &dir_fd, &base, NULL, NULL);
    if (prc != 0) {
        return prc;
    }
    struct stat st;
    int rc = fstatat(dir_fd, base, &st, AT_SYMLINK_NOFOLLOW);
    int stat_err = errno;
    close(dir_fd);
    if (rc == 0) {
        return 1;
    }
    if (stat_err == ENOENT) {
        return 0;
    }
    return HYD_IO_ERR_FAILED;
}

int32_t hyd_ipc_create_private_file_0600(const char *path) {
    if (!path || path[0] == '\0') {
        return HYD_IO_ERR_INVALID_ARG;
    }
    int dir_fd = -1;
    const char *base = NULL;
    int32_t prc = hyd_ipc_open_parent_dir(path, &dir_fd, &base, NULL, NULL);
    if (prc != 0) {
        return prc;
    }
    int fd = openat(dir_fd, base, O_CREAT | O_EXCL | O_NOFOLLOW | O_WRONLY | O_CLOEXEC, 0600);
    int open_err = errno;
    if (fd < 0) {
        close(dir_fd);
        if (open_err == EEXIST) {
            return HYD_IO_ERR_EXISTS;
        }
        return HYD_IO_ERR_FAILED;
    }
    int mode_rc = fchmod(fd, 0600);
    close(fd);
    if (mode_rc != 0) {
        (void)unlinkat(dir_fd, base, 0);
        close(dir_fd);
        return HYD_IO_ERR_FAILED;
    }
    close(dir_fd);
    return 0;
}

int32_t hyd_rec_create_private_file_0600(const char *path) {
    if (!path || path[0] == '\0') {
        return HYD_IO_ERR_INVALID_ARG;
    }
    size_t len = strlen(path);
    if (len == 0u || path[len - 1u] == '/') {
        return HYD_IO_ERR_FAILED;
    }
    int fd = open(path, O_CREAT | O_EXCL | O_NOFOLLOW | O_WRONLY | O_CLOEXEC, 0600);
    int open_err = errno;
    if (fd < 0) {
        if (open_err == EEXIST) {
            return HYD_IO_ERR_EXISTS;
        }
        return HYD_IO_ERR_FAILED;
    }
    int mode_rc = fchmod(fd, 0600);
    close(fd);
    if (mode_rc != 0) {
        (void)unlink(path);
        return HYD_IO_ERR_FAILED;
    }
    return 0;
}

int32_t hyd_ipc_publish_no_clobber(const char *src_path, const char *dst_path) {
    if (!src_path || src_path[0] == '\0' || !dst_path || dst_path[0] == '\0') {
        return HYD_IO_ERR_INVALID_ARG;
    }
    int src_dir = -1;
    const char *src_base = NULL;
    int32_t sprc = hyd_ipc_open_parent_dir(src_path, &src_dir, &src_base, NULL, NULL);
    if (sprc != 0) {
        return sprc;
    }
    struct stat sst;
    if (fstatat(src_dir, src_base, &sst, AT_SYMLINK_NOFOLLOW) != 0 ||
        S_ISLNK(sst.st_mode) || !S_ISREG(sst.st_mode) || sst.st_uid != geteuid()) {
        close(src_dir);
        return HYD_IO_ERR_FAILED;
    }
    int dst_dir = -1;
    const char *dst_base = NULL;
    int32_t dprc = hyd_ipc_open_parent_dir(dst_path, &dst_dir, &dst_base, NULL, NULL);
    if (dprc != 0) {
        close(src_dir);
        return dprc;
    }
    if (linkat(src_dir, src_base, dst_dir, dst_base, 0) != 0) {
        int link_err = errno;
        close(dst_dir);
        close(src_dir);
        if (link_err == EEXIST) {
            return HYD_IO_ERR_EXISTS;
        }
        return HYD_IO_ERR_FAILED;
    }
    int unlink_rc = unlinkat(src_dir, src_base, 0);
    close(dst_dir);
    close(src_dir);
    if (unlink_rc != 0) {
        return HYD_IO_ERR_FAILED;
    }
    return 0;
}

int32_t hyd_ipc_verify_private_socket_0600(const char *path,
                                           int32_t require_parent_0700) {
    int dir_fd = -1;
    const char *base = NULL;
    struct stat dst;
    int32_t prc = hyd_ipc_open_parent_dir(path, &dir_fd, &base, &dst, NULL);
    if (prc != 0) {
        return prc;
    }
    if (require_parent_0700 != 0 && (dst.st_mode & 07777u) != 0700u) {
        close(dir_fd);
        return HYD_IO_ERR_FAILED;
    }

    uid_t my_euid = geteuid();
    struct stat sst;
    if (fstatat(dir_fd, base, &sst, AT_SYMLINK_NOFOLLOW) != 0) {
        close(dir_fd);
        return HYD_IO_ERR_FAILED;
    }
    close(dir_fd);

    if (S_ISLNK(sst.st_mode) || !S_ISSOCK(sst.st_mode) || sst.st_uid != my_euid || (sst.st_mode & 07777u) != 0600u) {
        return HYD_IO_ERR_FAILED;
    }
    return 0;
}

int32_t hyd_ipc_probe_owned_socket(const char *path,
                                   uint64_t *out_dev,
                                   uint64_t *out_ino) {
    if (out_dev) {
        *out_dev = 0u;
    }
    if (out_ino) {
        *out_ino = 0u;
    }
    if (!path || path[0] == '\0') {
        return HYD_IO_ERR_INVALID_ARG;
    }
    int dir_fd = -1;
    const char *base = NULL;
    int open_err = 0;
    int32_t prc = hyd_ipc_open_parent_dir(path, &dir_fd, &base, NULL, &open_err);
    if (prc != 0) {
        if (prc == HYD_IO_ERR_FAILED && open_err == ENOENT) {
            return HYD_IO_ERR_UNAVAILABLE;
        }
        return prc;
    }
    struct stat st;
    if (fstatat(dir_fd, base, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        int stat_err = errno;
        close(dir_fd);
        return (stat_err == ENOENT) ? HYD_IO_ERR_UNAVAILABLE : HYD_IO_ERR_FAILED;
    }
    close(dir_fd);
    if (S_ISLNK(st.st_mode) || !S_ISSOCK(st.st_mode) || st.st_uid != geteuid()) {
        return HYD_IO_ERR_FAILED;
    }
    if (out_dev) {
        *out_dev = (uint64_t)st.st_dev;
    }
    if (out_ino) {
        *out_ino = (uint64_t)st.st_ino;
    }
    return 0;
}

static int32_t hyd_timespec_to_ns_checked(int64_t sec, int64_t nsec, int64_t *out_ns) {
    static const int64_t k_ns_per_sec = 1000000000LL;
    if (!out_ns || nsec < 0 || nsec >= k_ns_per_sec) {
        return HYD_IO_ERR_FAILED;
    }
    if (sec > (INT64_MAX - nsec) / k_ns_per_sec) {
        *out_ns = INT64_MAX;
        return 0;
    }
    if (sec < INT64_MIN / k_ns_per_sec) {
        *out_ns = INT64_MIN;
        return 0;
    }
    *out_ns = sec * k_ns_per_sec + nsec;
    return 0;
}

int32_t hyd_ipc_stat_file_id(const char *path,
                             uint64_t *out_dev,
                             uint64_t *out_ino,
                             uint64_t *out_size,
                             int64_t *out_mtime_ns) {
    if (out_dev) {
        *out_dev = 0u;
    }
    if (out_ino) {
        *out_ino = 0u;
    }
    if (out_size) {
        *out_size = 0u;
    }
    if (out_mtime_ns) {
        *out_mtime_ns = 0;
    }
    if (!path || path[0] == '\0') {
        return HYD_IO_ERR_INVALID_ARG;
    }
    struct stat st;
    if (stat(path, &st) != 0) {
        return (errno == ENOENT) ? HYD_IO_ERR_UNAVAILABLE : HYD_IO_ERR_FAILED;
    }
    if (!S_ISREG(st.st_mode) || st.st_size < 0) {
        return HYD_IO_ERR_FAILED;
    }
#if defined(__APPLE__)
    int64_t sec = (int64_t)st.st_mtimespec.tv_sec;
    int64_t nsec = (int64_t)st.st_mtimespec.tv_nsec;
#else
    int64_t sec = (int64_t)st.st_mtim.tv_sec;
    int64_t nsec = (int64_t)st.st_mtim.tv_nsec;
#endif
    int64_t mtime_ns = 0;
    if (hyd_timespec_to_ns_checked(sec, nsec, &mtime_ns) != 0) {
        return HYD_IO_ERR_FAILED;
    }
    if (out_dev) {
        *out_dev = (uint64_t)st.st_dev;
    }
    if (out_ino) {
        *out_ino = (uint64_t)st.st_ino;
    }
    if (out_size) {
        *out_size = (uint64_t)st.st_size;
    }
    if (out_mtime_ns) {
        *out_mtime_ns = mtime_ns;
    }
    return 0;
}

int32_t hyd_ipc_unlink_if_same_socket(const char *path,
                                      uint64_t expected_dev,
                                      uint64_t expected_ino) {
    if (!path || path[0] == '\0') {
        return HYD_IO_ERR_INVALID_ARG;
    }
    int dir_fd = -1;
    const char *base = NULL;
    int open_err = 0;
    int32_t prc = hyd_ipc_open_parent_dir(path, &dir_fd, &base, NULL, &open_err);
    if (prc != 0) {
        if (prc == HYD_IO_ERR_FAILED && open_err == ENOENT) {
            return 0;
        }
        return prc;
    }
    struct stat st;
    if (fstatat(dir_fd, base, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        int stat_err = errno;
        close(dir_fd);
        return (stat_err == ENOENT) ? 0 : HYD_IO_ERR_FAILED;
    }
    if (S_ISLNK(st.st_mode)
        || !S_ISSOCK(st.st_mode)
        || st.st_uid != geteuid()
        || (uint64_t)st.st_dev != expected_dev
        || (uint64_t)st.st_ino != expected_ino) {
        close(dir_fd);
        return HYD_IO_ERR_FAILED;
    }
    if (unlinkat(dir_fd, base, 0) != 0 && errno != ENOENT) {
        close(dir_fd);
        return HYD_IO_ERR_FAILED;
    }
    close(dir_fd);
    return 0;
}

int32_t hyd_ipc_lock_file_nb(const char *lock_path) {
    if (!lock_path || lock_path[0] == '\0') {
        return HYD_IO_ERR_INVALID_ARG;
    }
    int dir_fd = -1;
    const char *base = NULL;
    int32_t prc = hyd_ipc_open_parent_dir(lock_path, &dir_fd, &base, NULL, NULL);
    if (prc != 0) {
        return prc;
    }
    int fd = openat(dir_fd, base, O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
    close(dir_fd);
    if (fd < 0) {
        return HYD_IO_ERR_FAILED;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid()) {
        close(fd);
        return HYD_IO_ERR_FAILED;
    }
    if ((st.st_mode & 07777u) != 0600u && fchmod(fd, 0600) != 0) {
        close(fd);
        return HYD_IO_ERR_FAILED;
    }
    int frc;
    do {
        frc = flock(fd, LOCK_EX | LOCK_NB);
    } while (frc != 0 && errno == EINTR);
    if (frc != 0) {
        int ferr = errno;
        close(fd);
        if (ferr == EWOULDBLOCK || ferr == EAGAIN) {
            return HYD_IO_ERR_TIMEOUT;
        }
        return HYD_IO_ERR_FAILED;
    }
    return (int32_t)fd;
}

void hyd_ipc_unlock_file(int32_t lock_fd) {
    if (lock_fd >= 0) {
        (void)flock((int)lock_fd, LOCK_UN);
        (void)close((int)lock_fd);
    }
}

static int hyd_ipc_map_connect_errno(int err) {
    if (err == ENOENT) {
        return HYD_IPC_CONNECT_NOT_FOUND;
    }
    if (err == ECONNREFUSED) {
        return HYD_IPC_CONNECT_REFUSED;
    }
    if (err == ETIMEDOUT || err == EAGAIN || err == EWOULDBLOCK) {
        return HYD_IPC_CONNECT_TIMED_OUT;
    }
    return HYD_IPC_CONNECT_FAILED;
}

int32_t hyd_ipc_connect_unix_timeout(const char *path,
                                     uint32_t timeout_ms,
                                     int32_t *out_err) {
    if (out_err) {
        *out_err = HYD_IPC_CONNECT_FAILED;
    }
    if (!path || path[0] == '\0') {
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    size_t plen = strlen(path);
    if (plen >= sizeof(addr.sun_path)) {
        return -1;
    }
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, plen + 1u);

    uint64_t now_ms = 0u;
    if (!hyd_ipc_mono_now_ms(&now_ms)) {
        return -1;
    }
    uint64_t deadline_ms = now_ms + (uint64_t)timeout_ms;

    int fd = -1;
#if defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC)
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
#else
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0) {
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0) {
            close(fd);
            return -1;
        }
        int fd_fl = fcntl(fd, F_GETFD, 0);
        if (fd_fl < 0 || fcntl(fd, F_SETFD, fd_fl | FD_CLOEXEC) != 0) {
            close(fd);
            return -1;
        }
    }
#endif
    if (fd < 0) {
        return -1;
    }
#if defined(__APPLE__) && defined(SO_NOSIGPIPE)
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, (socklen_t)sizeof(one));
#endif

    int connected = 0;
    int err_code = HYD_IPC_CONNECT_FAILED;
    for (;;) {
        int rc = connect(fd, (const struct sockaddr *)&addr, (socklen_t)sizeof(addr));
        if (rc == 0) {
            connected = 1;
            break;
        }
        int cerr = errno;
        if (cerr == EISCONN) {
            connected = 1;
            break;
        }
        if (cerr == ENOENT || cerr == ECONNREFUSED) {
            err_code = hyd_ipc_map_connect_errno(cerr);
            break;
        }
        if (!hyd_ipc_mono_now_ms(&now_ms)) {
            err_code = HYD_IPC_CONNECT_FAILED;
            break;
        }
        if (now_ms >= deadline_ms) {
            err_code = HYD_IPC_CONNECT_TIMED_OUT;
            break;
        }
        uint64_t rem = deadline_ms - now_ms;
        if (cerr == EINTR) {
            continue;
        }
        if (cerr == EAGAIN || cerr == EWOULDBLOCK) {
            /* On Unix domain sockets, EAGAIN indicates the listen backlog is full.
             * Wait briefly (bounded by deadline) before retrying connect(). */
            uint64_t step_ms = rem < 5u ? rem : 5u;
            (void)poll(NULL, 0u, (int)step_ms);
            continue;
        }
        if (cerr == EINPROGRESS) {
            for (;;) {
                if (!hyd_ipc_mono_now_ms(&now_ms)) {
                    err_code = HYD_IPC_CONNECT_FAILED;
                    goto done_connect;
                }
                if (now_ms >= deadline_ms) {
                    err_code = HYD_IPC_CONNECT_TIMED_OUT;
                    goto done_connect;
                }
                uint64_t wait_ms = deadline_ms - now_ms;
                if (wait_ms > (uint64_t)INT_MAX) {
                    wait_ms = (uint64_t)INT_MAX;
                }
                struct pollfd pfd;
                pfd.fd = fd;
                pfd.events = POLLOUT;
                pfd.revents = 0;
                int pr = poll(&pfd, 1u, (int)wait_ms);
                if (pr < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    err_code = HYD_IPC_CONNECT_FAILED;
                    goto done_connect;
                }
                if (pr == 0) {
                    err_code = HYD_IPC_CONNECT_TIMED_OUT;
                    goto done_connect;
                }
                if ((pfd.revents & POLLNVAL) != 0) {
                    err_code = HYD_IPC_CONNECT_FAILED;
                    goto done_connect;
                }
                int so_err = 0;
                socklen_t slen = (socklen_t)sizeof(so_err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0) {
                    err_code = HYD_IPC_CONNECT_FAILED;
                    goto done_connect;
                }
                if (so_err == 0) {
                    connected = 1;
                    goto done_connect;
                }
                err_code = hyd_ipc_map_connect_errno(so_err);
                goto done_connect;
            }
        }
        err_code = HYD_IPC_CONNECT_FAILED;
        break;
    }

done_connect:
    if (!connected) {
        close(fd);
        if (out_err) {
            *out_err = err_code;
        }
        return -1;
    }
    if (hyd_ipc_verify_peer_euid((int32_t)fd) != 0) {
        close(fd);
        if (out_err) {
            *out_err = HYD_IPC_CONNECT_BAD_PEER;
        }
        return -1;
    }
    if (out_err) {
        *out_err = HYD_IPC_CONNECT_OK;
    }
    return (int32_t)fd;
}

int32_t hyd_ipc_send_all_timeout(int32_t fd,
                                 const uint8_t *buf,
                                 size_t len,
                                 uint32_t timeout_ms,
                                 size_t *out_sent) {
    if (out_sent) {
        *out_sent = 0u;
    }
    if (fd < 0 || (len > 0u && !buf)) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    if (len == 0u) {
        return 0;
    }
    uint64_t now_ms = 0u;
    if (!hyd_ipc_mono_now_ms(&now_ms)) {
        return HYD_IO_ERR_FAILED;
    }
    uint64_t deadline_ms = now_ms + (uint64_t)timeout_ms;
    int send_flags = 0;
#ifdef MSG_NOSIGNAL
    send_flags |= MSG_NOSIGNAL;
#endif
    size_t sent = 0u;
    while (sent < len) {
        ssize_t n = send((int)fd, buf + sent, len - sent, send_flags);
        if (n > 0) {
            sent += (size_t)n;
            if (out_sent) {
                *out_sent = sent;
            }
            continue;
        }
        if (n == 0) {
            return HYD_IO_ERR_DISCONNECTED;
        }
        int serr = errno;
        if (serr == EINTR) {
            continue;
        }
        if (serr == EAGAIN || serr == EWOULDBLOCK) {
            if (!hyd_ipc_mono_now_ms(&now_ms)) {
                return HYD_IO_ERR_FAILED;
            }
            if (now_ms >= deadline_ms) {
                return HYD_IO_ERR_TIMEOUT;
            }
            uint64_t wait_ms = deadline_ms - now_ms;
            if (wait_ms > (uint64_t)INT_MAX) {
                wait_ms = (uint64_t)INT_MAX;
            }
            struct pollfd pfd;
            pfd.fd = (int)fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            int pr = poll(&pfd, 1u, (int)wait_ms);
            if (pr < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return HYD_IO_ERR_FAILED;
            }
            if (pr == 0) {
                return HYD_IO_ERR_TIMEOUT;
            }
            if ((pfd.revents & (POLLERR | POLLNVAL)) != 0) {
                return HYD_IO_ERR_DISCONNECTED;
            }
            continue;
        }
        if (serr == EPIPE || serr == ECONNRESET) {
            return HYD_IO_ERR_DISCONNECTED;
        }
        return HYD_IO_ERR_FAILED;
    }
    if (out_sent) {
        *out_sent = sent;
    }
    return 0;
}

int32_t hyd_ipc_recv_chunk_timeout(int32_t fd,
                                   uint8_t *buf,
                                   size_t cap,
                                   uint32_t timeout_ms,
                                   size_t *out_len) {
    if (out_len) {
        *out_len = 0u;
    }
    if (fd < 0 || !buf || cap == 0u) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    uint64_t now_ms = 0u;
    if (!hyd_ipc_mono_now_ms(&now_ms)) {
        return HYD_IO_ERR_FAILED;
    }
    uint64_t deadline_ms = now_ms + (uint64_t)timeout_ms;
    for (;;) {
        ssize_t n = recv((int)fd, buf, cap, 0);
        if (n >= 0) {
            if (out_len) {
                *out_len = (size_t)n;
            }
            return 0;
        }
        int rerr = errno;
        if (rerr == EINTR) {
            continue;
        }
        if (rerr == EAGAIN || rerr == EWOULDBLOCK) {
            if (!hyd_ipc_mono_now_ms(&now_ms)) {
                return HYD_IO_ERR_FAILED;
            }
            if (now_ms >= deadline_ms) {
                return HYD_IO_ERR_TIMEOUT;
            }
            uint64_t wait_ms = deadline_ms - now_ms;
            if (wait_ms > (uint64_t)INT_MAX) {
                wait_ms = (uint64_t)INT_MAX;
            }
            struct pollfd pfd;
            pfd.fd = (int)fd;
            pfd.events = POLLIN;
            pfd.revents = 0;
            int pr = poll(&pfd, 1u, (int)wait_ms);
            if (pr < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return HYD_IO_ERR_FAILED;
            }
            if (pr == 0) {
                return HYD_IO_ERR_TIMEOUT;
            }
            continue;
        }
        if (rerr == ECONNRESET || rerr == EPIPE) {
            return HYD_IO_ERR_DISCONNECTED;
        }
        return HYD_IO_ERR_FAILED;
    }
}

void hyd_ipc_close_fd(int32_t fd) {
    if (fd >= 0) {
        (void)close((int)fd);
    }
}

int32_t hyd_ipc_verify_peer_euid(int32_t fd) {
    if (fd < 0) {
        return HYD_IO_ERR_INVALID_ARG;
    }
#if defined(__linux__)
    struct ucred cred;
    socklen_t len = (socklen_t)sizeof(cred);
    memset(&cred, 0, sizeof(cred));
    if (getsockopt((int)fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0) {
        return HYD_IO_ERR_FAILED;
    }
    if (len != (socklen_t)sizeof(cred) || cred.uid != geteuid()) {
        return HYD_IO_ERR_FAILED;
    }
    return 0;
#elif defined(__APPLE__)
    uid_t euid = (uid_t)-1;
    gid_t egid = (gid_t)-1;
    if (getpeereid((int)fd, &euid, &egid) != 0) {
        return HYD_IO_ERR_FAILED;
    }
    if (euid != geteuid()) {
        return HYD_IO_ERR_FAILED;
    }
    return 0;
#else
    return HYD_IO_ERR_UNAVAILABLE;
#endif
}

int32_t hyd_ipc_chmod_0600(const char *path) {
    if (!path || path[0] == '\0') {
        return HYD_IO_ERR_INVALID_ARG;
    }
    struct stat st;
    if (lstat(path, &st) != 0) {
        return HYD_IO_ERR_FAILED;
    }
    if (S_ISLNK(st.st_mode) || st.st_uid != geteuid()) {
        return HYD_IO_ERR_FAILED;
    }
    if (chmod(path, 0600) != 0) {
        return HYD_IO_ERR_FAILED;
    }
    return 0;
}

int32_t hyd_ipc_read_private_file_0600(const char *path, uint8_t *out_buf, uint32_t out_cap) {
    if (!path || path[0] == '\0' || !out_buf || out_cap == 0u || out_cap > (uint32_t)INT32_MAX) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return HYD_IO_ERR_FAILED;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return HYD_IO_ERR_FAILED;
    }
    if (!S_ISREG(st.st_mode)
        || st.st_uid != geteuid()
        || (st.st_mode & 07777u) != 0600u
        || st.st_size <= 0
        || (uint64_t)st.st_size > (uint64_t)out_cap) {
        close(fd);
        return HYD_IO_ERR_FAILED;
    }
    size_t total = 0;
    while (total < (size_t)out_cap) {
        ssize_t n = read(fd, out_buf + total, (size_t)out_cap - total);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return HYD_IO_ERR_FAILED;
        }
        if (n == 0) {
            break;
        }
        total += (size_t)n;
    }
    if (total == 0) {
        close(fd);
        return HYD_IO_ERR_FAILED;
    }
    if (total == (size_t)out_cap) {
        uint8_t extra = 0;
        ssize_t more = 0;
        do {
            more = read(fd, &extra, 1u);
        } while (more < 0 && errno == EINTR);
        if (more != 0) {
            close(fd);
            return HYD_IO_ERR_FAILED;
        }
    }
    close(fd);
    return (int32_t)total;
}

/* ==========================================================================
 * 5. Executable Directory Resolution (symlink-resolved)
 * ========================================================================== */

int32_t hyd_resolve_exe_dir(char *out_buf, uint32_t out_cap) {
    if (!out_buf || out_cap < 2u) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    char raw[PATH_MAX];
    char resolved[PATH_MAX];
#if defined(__linux__)
    ssize_t n = readlink("/proc/self/exe", raw, sizeof(raw) - 1u);
    if (n <= 0 || (size_t)n >= sizeof(raw)) {
        return HYD_IO_ERR_FAILED;
    }
    raw[n] = '\0';
#elif defined(__APPLE__)
    uint32_t sz = (uint32_t)sizeof(raw);
    if (_NSGetExecutablePath(raw, &sz) != 0) {
        return HYD_IO_ERR_FAILED;
    }
    raw[sizeof(raw) - 1u] = '\0';
#else
    return HYD_IO_ERR_UNAVAILABLE;
#endif
    if (!realpath(raw, resolved)) {
        return HYD_IO_ERR_FAILED;
    }
    char *slash = strrchr(resolved, '/');
    if (!slash) {
        return HYD_IO_ERR_FAILED;
    }
    size_t dir_len = (slash == resolved) ? 1u : (size_t)(slash - resolved);
    if (dir_len == 0 || dir_len >= (size_t)out_cap || dir_len > (size_t)INT32_MAX) {
        return HYD_IO_ERR_FAILED;
    }
    memcpy(out_buf, resolved, dir_len);
    out_buf[dir_len] = '\0';
    return (int32_t)dir_len;
}

int32_t hyd_resolve_cwd(char *out_buf, uint32_t out_cap) {
    if (!out_buf || out_cap < 2u) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    if (!getcwd(out_buf, (size_t)out_cap)) {
        return HYD_IO_ERR_FAILED;
    }
    size_t len = strlen(out_buf);
    if (len == 0 || len >= (size_t)out_cap || len > (size_t)INT32_MAX) {
        return HYD_IO_ERR_FAILED;
    }
    return (int32_t)len;
}

/* ==========================================================================
 * 6. Fast PNG RGBA8 Encoder (zlib via dlopen, zero link-time -lz dependency)
 * ========================================================================== */

#define HYD_PNG_FIXED_OVERHEAD 57u /* 8 sig + 25 IHDR + 12 IDAT hdr/crc + 12 IEND */
#define HYD_ZLIB_OK            0
#define HYD_ZLIB_BEST_SPEED    1

typedef struct HydZlibApi {
    pthread_mutex_t mu;
    int tried;
    int ok;
    void *lib;
    unsigned long (*crc32)(unsigned long crc, const unsigned char *buf, unsigned int len);
    unsigned long (*compressBound)(unsigned long sourceLen);
    int (*compress2)(unsigned char *dest, unsigned long *destLen,
                     const unsigned char *source, unsigned long sourceLen, int level);
} HydZlibApi;

static HydZlibApi g_zlib = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
};

static int hyd_zlib_load(void) {
    pthread_mutex_lock(&g_zlib.mu);
    if (g_zlib.tried) {
        int ok = g_zlib.ok;
        pthread_mutex_unlock(&g_zlib.mu);
        return ok;
    }
    g_zlib.tried = 1;

#if defined(__APPLE__)
    static const char *const k_zlib_candidates[] = {
        "/usr/lib/libz.1.dylib",
        "libz.dylib",
        NULL,
    };
    void *lib = hyd_dlopen_first(k_zlib_candidates);
#else
    void *lib = dlopen("libz.so.1", RTLD_LAZY | RTLD_LOCAL);
#endif
    if (!lib) {
        pthread_mutex_unlock(&g_zlib.mu);
        return 0;
    }

    void *s_crc = dlsym(lib, "crc32");
    void *s_bound = dlsym(lib, "compressBound");
    void *s_comp2 = dlsym(lib, "compress2");
    if (!s_crc || !s_bound || !s_comp2) {
        dlclose(lib);
        pthread_mutex_unlock(&g_zlib.mu);
        return 0;
    }

    g_zlib.lib = lib;
    memcpy(&g_zlib.crc32, &s_crc, sizeof(s_crc));
    memcpy(&g_zlib.compressBound, &s_bound, sizeof(s_bound));
    memcpy(&g_zlib.compress2, &s_comp2, sizeof(s_comp2));
    g_zlib.ok = 1;
    pthread_mutex_unlock(&g_zlib.mu);
    return 1;
}

static void hyd_png_put_be32(uint8_t *dst, uint32_t v) {
    dst[0] = (uint8_t)((v >> 24) & 0xFFu);
    dst[1] = (uint8_t)((v >> 16) & 0xFFu);
    dst[2] = (uint8_t)((v >> 8) & 0xFFu);
    dst[3] = (uint8_t)(v & 0xFFu);
}

static uint32_t hyd_png_chunk_crc(const uint8_t type[4], const uint8_t *data, uint32_t len) {
    unsigned long crc = g_zlib.crc32(0UL, NULL, 0u);
    crc = g_zlib.crc32(crc, type, 4u);
    if (len > 0u) {
        crc = g_zlib.crc32(crc, data, (unsigned int)len);
    }
    return (uint32_t)(crc & 0xFFFFFFFFUL);
}

uint64_t hyd_png_encode_bound(uint32_t width, uint32_t height) {
    if (width == 0u || height == 0u || width > HYD_IO_MAX_DIM || height > HYD_IO_MAX_DIM) {
        return 0u;
    }
    uint64_t row_bytes = (uint64_t)width * 4u;
    uint64_t filtered_len = (1u + row_bytes) * (uint64_t)height;
    if (filtered_len == 0u || filtered_len > (uint64_t)ULONG_MAX || filtered_len > (uint64_t)SIZE_MAX) {
        return 0u;
    }
    if (!hyd_zlib_load()) {
        return 0u;
    }
    unsigned long bound = g_zlib.compressBound((unsigned long)filtered_len);
    if ((uint64_t)bound > (uint64_t)UINT_MAX - 4u ||
        (uint64_t)bound > (uint64_t)INT32_MAX - HYD_PNG_FIXED_OVERHEAD) {
        return 0u;
    }
    return (uint64_t)HYD_PNG_FIXED_OVERHEAD + (uint64_t)bound;
}

int32_t hyd_png_encode_rgba(const uint8_t *rgba, uint64_t rgba_len,
                            uint32_t width, uint32_t height,
                            uint8_t *out_buf, uint32_t out_cap) {
    if (!rgba || !out_buf) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    if (width == 0u || height == 0u || width > HYD_IO_MAX_DIM || height > HYD_IO_MAX_DIM) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    uint64_t row_bytes = (uint64_t)width * 4u;
    uint64_t expected_rgba = row_bytes * (uint64_t)height;
    if (rgba_len < expected_rgba || out_cap > (uint32_t)INT32_MAX) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    if (!hyd_zlib_load()) {
        return HYD_IO_ERR_UNAVAILABLE;
    }
    uint64_t rgba_filtered_len = (1u + row_bytes) * (uint64_t)height;
    if (rgba_filtered_len == 0u || rgba_filtered_len > (uint64_t)ULONG_MAX || rgba_filtered_len > (uint64_t)SIZE_MAX) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    unsigned long comp_bound = g_zlib.compressBound((unsigned long)rgba_filtered_len);
    if ((uint64_t)comp_bound > (uint64_t)UINT_MAX - 4u ||
        (uint64_t)comp_bound > (uint64_t)INT32_MAX - HYD_PNG_FIXED_OVERHEAD) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    if ((uint64_t)out_cap < (uint64_t)HYD_PNG_FIXED_OVERHEAD + (uint64_t)comp_bound) {
        return HYD_IO_ERR_INVALID_ARG;
    }

    /* Emit 3-byte RGB (color type 2) when every pixel is opaque; cuts scanline
     * volume by 25% while decoding to identical RGBA8 (A=255). */
    int is_opaque = 1;
    uint64_t pixel_count = (uint64_t)width * (uint64_t)height;
    for (uint64_t i = 0u; i < pixel_count; i++) {
        if (rgba[i * 4u + 3u] != 0xFFu) {
            is_opaque = 0;
            break;
        }
    }

    uint64_t dst_row_bytes = is_opaque ? ((uint64_t)width * 3u) : row_bytes;
    uint64_t filtered_len = (1u + dst_row_bytes) * (uint64_t)height;
    uint8_t *filtered = (uint8_t *)malloc((size_t)filtered_len);
    if (!filtered) {
        return HYD_IO_ERR_FAILED;
    }

    /* Apply PNG Sub filter (type 1) per scanline. */
    uint8_t *dst_row = filtered;
    const uint8_t *src_row = rgba;
    if (is_opaque) {
        for (uint32_t y = 0u; y < height; y++) {
            dst_row[0] = 1u;
            dst_row[1] = src_row[0];
            dst_row[2] = src_row[1];
            dst_row[3] = src_row[2];
            for (uint32_t x = 1u; x < width; x++) {
                const uint8_t *cur = src_row + (uint64_t)x * 4u;
                const uint8_t *prev = cur - 4u;
                uint8_t *out_px = dst_row + 1u + (uint64_t)x * 3u;
                out_px[0] = (uint8_t)(cur[0] - prev[0]);
                out_px[1] = (uint8_t)(cur[1] - prev[1]);
                out_px[2] = (uint8_t)(cur[2] - prev[2]);
            }
            dst_row += 1u + dst_row_bytes;
            src_row += row_bytes;
        }
    } else {
        for (uint32_t y = 0u; y < height; y++) {
            dst_row[0] = 1u;
            memcpy(dst_row + 1u, src_row, 4u);
            for (uint64_t x = 4u; x < row_bytes; x++) {
                dst_row[1u + x] = (uint8_t)(src_row[x] - src_row[x - 4u]);
            }
            dst_row += 1u + dst_row_bytes;
            src_row += row_bytes;
        }
    }

    unsigned long comp_len = (unsigned long)(out_cap - HYD_PNG_FIXED_OVERHEAD);
    int zrc = g_zlib.compress2(out_buf + 41u, &comp_len,
                               filtered, (unsigned long)filtered_len,
                               HYD_ZLIB_BEST_SPEED);
    free(filtered);
    if (zrc != HYD_ZLIB_OK ||
        (uint64_t)comp_len > (uint64_t)UINT_MAX - 4u ||
        (uint64_t)comp_len > (uint64_t)out_cap - HYD_PNG_FIXED_OVERHEAD) {
        return HYD_IO_ERR_FAILED;
    }

    static const uint8_t k_png_sig[8] = {
        0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au,
    };
    static const uint8_t k_ihdr[4] = {'I', 'H', 'D', 'R'};
    static const uint8_t k_idat[4] = {'I', 'D', 'A', 'T'};
    static const uint8_t k_iend[4] = {'I', 'E', 'N', 'D'};

    memcpy(out_buf, k_png_sig, sizeof(k_png_sig));

    hyd_png_put_be32(out_buf + 8u, 13u);
    memcpy(out_buf + 12u, k_ihdr, 4u);
    hyd_png_put_be32(out_buf + 16u, width);
    hyd_png_put_be32(out_buf + 20u, height);
    out_buf[24] = 8u; /* bit depth */
    out_buf[25] = is_opaque ? 2u : 6u; /* color type: RGB if opaque else RGBA */
    out_buf[26] = 0u; /* compression method: deflate */
    out_buf[27] = 0u; /* filter method: adaptive 0 */
    out_buf[28] = 0u; /* interlace method: none */
    hyd_png_put_be32(out_buf + 29u, hyd_png_chunk_crc(k_ihdr, out_buf + 16u, 13u));

    uint32_t idat_len = (uint32_t)comp_len;
    hyd_png_put_be32(out_buf + 33u, idat_len);
    memcpy(out_buf + 37u, k_idat, 4u);
    hyd_png_put_be32(out_buf + 41u + (uint64_t)idat_len,
                     hyd_png_chunk_crc(k_idat, out_buf + 41u, idat_len));

    uint64_t iend_off = 45u + (uint64_t)idat_len;
    hyd_png_put_be32(out_buf + iend_off, 0u);
    memcpy(out_buf + iend_off + 4u, k_iend, 4u);
    hyd_png_put_be32(out_buf + iend_off + 8u, hyd_png_chunk_crc(k_iend, NULL, 0u));

    return (int32_t)(iend_off + 12u);
}

/* ==========================================================================
 * 7. Set-of-Mark RGBA8 Overlay & Visual Diff (zero-dependency C11)
 * ========================================================================== */

#define HYD_SOM_MAX_COUNT 1024u

/* Built-in 5x7 ASCII bitmap font (7 rows, low 5 bits left-to-right). */
static const uint8_t *hyd_som_glyph_5x7(uint8_t ch) {
    static const uint8_t g_blank[7] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    static const uint8_t g_at[7]    = {0x0E, 0x11, 0x17, 0x15, 0x17, 0x10, 0x0E};
    static const uint8_t g_hash[7]  = {0x0A, 0x0A, 0x1F, 0x0A, 0x1F, 0x0A, 0x0A};
    static const uint8_t g_dash[7]  = {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00};
    static const uint8_t g_under[7] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F};
    static const uint8_t g_qmark[7] = {0x0E, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04};
    static const uint8_t g_digits[10][7] = {
        {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, /* 0 */
        {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}, /* 1 */
        {0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F}, /* 2 */
        {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E}, /* 3 */
        {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, /* 4 */
        {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}, /* 5 */
        {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, /* 6 */
        {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}, /* 7 */
        {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, /* 8 */
        {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}, /* 9 */
    };
    static const uint8_t g_upper[26][7] = {
        {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, /* A */
        {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}, /* B */
        {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}, /* C */
        {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C}, /* D */
        {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}, /* E */
        {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}, /* F */
        {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}, /* G */
        {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, /* H */
        {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}, /* I */
        {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C}, /* J */
        {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}, /* K */
        {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}, /* L */
        {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}, /* M */
        {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}, /* N */
        {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, /* O */
        {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}, /* P */
        {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}, /* Q */
        {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}, /* R */
        {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}, /* S */
        {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}, /* T */
        {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, /* U */
        {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}, /* V */
        {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11}, /* W */
        {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}, /* X */
        {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}, /* Y */
        {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}, /* Z */
    };
    static const uint8_t g_lower[26][7] = {
        {0x00, 0x00, 0x0E, 0x01, 0x0F, 0x11, 0x0F}, /* a */
        {0x10, 0x10, 0x1E, 0x11, 0x11, 0x11, 0x1E}, /* b */
        {0x00, 0x00, 0x0E, 0x10, 0x10, 0x11, 0x0E}, /* c */
        {0x01, 0x01, 0x0F, 0x11, 0x11, 0x11, 0x0F}, /* d */
        {0x00, 0x00, 0x0E, 0x11, 0x1F, 0x10, 0x0E}, /* e */
        {0x06, 0x08, 0x1E, 0x08, 0x08, 0x08, 0x08}, /* f */
        {0x00, 0x00, 0x0F, 0x11, 0x0F, 0x01, 0x0E}, /* g */
        {0x10, 0x10, 0x1E, 0x11, 0x11, 0x11, 0x11}, /* h */
        {0x04, 0x00, 0x0C, 0x04, 0x04, 0x04, 0x0E}, /* i */
        {0x02, 0x00, 0x06, 0x02, 0x02, 0x12, 0x0C}, /* j */
        {0x10, 0x10, 0x12, 0x14, 0x18, 0x14, 0x12}, /* k */
        {0x0C, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}, /* l */
        {0x00, 0x00, 0x1A, 0x15, 0x15, 0x11, 0x11}, /* m */
        {0x00, 0x00, 0x1E, 0x11, 0x11, 0x11, 0x11}, /* n */
        {0x00, 0x00, 0x0E, 0x11, 0x11, 0x11, 0x0E}, /* o */
        {0x00, 0x00, 0x1E, 0x11, 0x1E, 0x10, 0x10}, /* p */
        {0x00, 0x00, 0x0F, 0x11, 0x0F, 0x01, 0x01}, /* q */
        {0x00, 0x00, 0x16, 0x19, 0x10, 0x10, 0x10}, /* r */
        {0x00, 0x00, 0x0F, 0x10, 0x0E, 0x01, 0x1E}, /* s */
        {0x08, 0x08, 0x1E, 0x08, 0x08, 0x09, 0x06}, /* t */
        {0x00, 0x00, 0x11, 0x11, 0x11, 0x13, 0x0D}, /* u */
        {0x00, 0x00, 0x11, 0x11, 0x11, 0x0A, 0x04}, /* v */
        {0x00, 0x00, 0x11, 0x11, 0x15, 0x15, 0x0A}, /* w */
        {0x00, 0x00, 0x11, 0x0A, 0x04, 0x0A, 0x11}, /* x */
        {0x00, 0x00, 0x11, 0x11, 0x0F, 0x01, 0x0E}, /* y */
        {0x00, 0x00, 0x1F, 0x02, 0x04, 0x08, 0x1F}, /* z */
    };

    if (ch == '@') return g_at;
    if (ch >= '0' && ch <= '9') return g_digits[ch - '0'];
    if (ch >= 'A' && ch <= 'Z') return g_upper[ch - 'A'];
    if (ch >= 'a' && ch <= 'z') return g_lower[ch - 'a'];
    if (ch == '-') return g_dash;
    if (ch == '_') return g_under;
    if (ch == '#') return g_hash;
    if (ch == '?') return g_qmark;
    if (ch == ' ') return g_blank;
    return g_qmark;
}

static void hyd_som_fill_rect_clipped(uint8_t *rgba, uint32_t width, uint32_t height,
                                      int64_t x0, int64_t y0, int64_t x1, int64_t y1,
                                      uint8_t r, uint8_t g, uint8_t b) {
    if (x1 <= x0 || y1 <= y0) {
        return;
    }
    int64_t iw = (int64_t)width;
    int64_t ih = (int64_t)height;
    int64_t cx0 = (x0 < 0) ? 0 : x0;
    int64_t cy0 = (y0 < 0) ? 0 : y0;
    int64_t cx1 = (x1 > iw) ? iw : x1;
    int64_t cy1 = (y1 > ih) ? ih : y1;
    if (cx1 <= cx0 || cy1 <= cy0) {
        return;
    }
    uint64_t stride = (uint64_t)width * 4u;
    for (int64_t y = cy0; y < cy1; y++) {
        uint8_t *row = rgba + (uint64_t)y * stride + (uint64_t)cx0 * 4u;
        for (int64_t x = cx0; x < cx1; x++) {
            row[0] = r;
            row[1] = g;
            row[2] = b;
            row[3] = 255u;
            row += 4u;
        }
    }
}

int32_t hyd_som_draw_rgba(uint8_t *rgba, uint64_t rgba_len,
                          uint32_t width, uint32_t height,
                          uint32_t count,
                          const int32_t *rects8,
                          const uint32_t *colors,
                          const uint8_t *labels_buf, uint64_t labels_buf_len,
                          const uint32_t *label_offsets,
                          const uint32_t *label_lens) {
    if (!rgba || width == 0u || height == 0u || width > HYD_IO_MAX_DIM || height > HYD_IO_MAX_DIM) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    uint64_t expected = (uint64_t)width * (uint64_t)height * 4u;
    if (rgba_len < expected || count > HYD_SOM_MAX_COUNT) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    if (count == 0u) {
        return 0;
    }
    if (!rects8 || !colors || !label_offsets || !label_lens) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    /* Validate all label slice bounds up front so errors fail cleanly before mutating pixels. */
    for (uint32_t i = 0u; i < count; i++) {
        uint64_t off = (uint64_t)label_offsets[i];
        uint64_t len = (uint64_t)label_lens[i];
        if (len > 0u) {
            if (!labels_buf || off > labels_buf_len || len > labels_buf_len - off) {
                return HYD_IO_ERR_INVALID_ARG;
            }
        }
    }

    int64_t iw = (int64_t)width;
    int64_t ih = (int64_t)height;
    uint64_t stride = (uint64_t)width * 4u;

    for (uint32_t i = 0u; i < count; i++) {
        const int32_t *r8 = rects8 + (uint64_t)i * 8u;
        int64_t bx = (int64_t)r8[0];
        int64_t by = (int64_t)r8[1];
        int64_t bw = (int64_t)r8[2];
        int64_t bh = (int64_t)r8[3];
        int64_t lx = (int64_t)r8[4];
        int64_t ly = (int64_t)r8[5];
        int64_t lw = (int64_t)r8[6];
        int64_t lh = (int64_t)r8[7];

        uint32_t col = colors[i];
        uint8_t cr = (uint8_t)((col >> 24) & 0xFFu);
        uint8_t cg = (uint8_t)((col >> 16) & 0xFFu);
        uint8_t cb = (uint8_t)((col >> 8) & 0xFFu);

        if (bw > 0 && bh > 0) {
            int64_t bx1 = bx + bw;
            int64_t by1 = by + bh;
            int64_t thick = 2;
            int64_t top_end = (by + thick < by1) ? (by + thick) : by1;
            int64_t bot_start = (by1 - thick > by) ? (by1 - thick) : by;
            int64_t left_end = (bx + thick < bx1) ? (bx + thick) : bx1;
            int64_t right_start = (bx1 - thick > bx) ? (bx1 - thick) : bx;
            hyd_som_fill_rect_clipped(rgba, width, height, bx, by, bx1, top_end, cr, cg, cb);
            hyd_som_fill_rect_clipped(rgba, width, height, bx, bot_start, bx1, by1, cr, cg, cb);
            hyd_som_fill_rect_clipped(rgba, width, height, bx, by, left_end, by1, cr, cg, cb);
            hyd_som_fill_rect_clipped(rgba, width, height, right_start, by, bx1, by1, cr, cg, cb);
        }

        if (lw > 0 && lh > 0) {
            int64_t lx1 = lx + lw;
            int64_t ly1 = ly + lh;
            hyd_som_fill_rect_clipped(rgba, width, height, lx, ly, lx1, ly1, cr, cg, cb);

            uint32_t llen = label_lens[i];
            if (llen > 0u) {
                uint32_t lum = (299u * (uint32_t)cr + 587u * (uint32_t)cg + 114u * (uint32_t)cb) / 1000u;
                uint8_t ir = (lum > 160u) ? 0u : 255u;
                uint8_t ig = ir;
                uint8_t ib = ir;
                const uint8_t *text = labels_buf + (uint64_t)label_offsets[i];
                int64_t gx = lx + 3;
                int64_t gy = ly + 2;
                int64_t clip_lx1 = (lx1 > iw) ? iw : lx1;
                int64_t clip_ly1 = (ly1 > ih) ? ih : ly1;
                for (uint32_t ci = 0u; ci < llen; ci++) {
                    if (gx >= clip_lx1) {
                        break;
                    }
                    const uint8_t *glyph = hyd_som_glyph_5x7(text[ci]);
                    for (int64_t ry = 0; ry < 7; ry++) {
                        int64_t py = gy + ry;
                        if (py < 0 || py >= clip_ly1 || py < ly) {
                            continue;
                        }
                        uint8_t bits = glyph[ry];
                        uint8_t *row_ptr = rgba + (uint64_t)py * stride;
                        for (int64_t rx = 0; rx < 5; rx++) {
                            if ((bits & (uint8_t)(1u << (4 - rx))) == 0u) {
                                continue;
                            }
                            int64_t px = gx + rx;
                            if (px >= 0 && px >= lx && px < clip_lx1) {
                                uint8_t *p = row_ptr + (uint64_t)px * 4u;
                                p[0] = ir;
                                p[1] = ig;
                                p[2] = ib;
                                p[3] = 255u;
                            }
                        }
                    }
                    gx += 6;
                }
            }
        }
    }
    return 0;
}

int32_t hyd_rgba_visual_diff(const uint8_t *prev_rgba, uint64_t prev_len,
                             const uint8_t *curr_rgba, uint64_t curr_len,
                             uint32_t width, uint32_t height,
                             uint8_t channel_tolerance,
                             uint64_t *out_changed_pixels,
                             uint32_t out_bbox4[4]) {
    if (!prev_rgba || !curr_rgba || !out_changed_pixels || !out_bbox4) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    if (width == 0u || height == 0u || width > HYD_IO_MAX_DIM || height > HYD_IO_MAX_DIM) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    uint64_t expected = (uint64_t)width * (uint64_t)height * 4u;
    if (prev_len < expected || curr_len < expected) {
        return HYD_IO_ERR_INVALID_ARG;
    }

    int tol = (int)channel_tolerance;
    uint64_t changed = 0u;
    uint32_t min_x = width;
    uint32_t min_y = height;
    uint32_t max_x = 0u;
    uint32_t max_y = 0u;
    const uint8_t *p = prev_rgba;
    const uint8_t *c = curr_rgba;

    for (uint32_t y = 0u; y < height; y++) {
        for (uint32_t x = 0u; x < width; x++) {
            int dr = (int)p[0] - (int)c[0];
            int dg = (int)p[1] - (int)c[1];
            int db = (int)p[2] - (int)c[2];
            if (dr < 0) dr = -dr;
            if (dg < 0) dg = -dg;
            if (db < 0) db = -db;
            if (dr > tol || dg > tol || db > tol) {
                changed++;
                if (x < min_x) min_x = x;
                if (y < min_y) min_y = y;
                if (x > max_x) max_x = x;
                if (y > max_y) max_y = y;
            }
            p += 4u;
            c += 4u;
        }
    }

    *out_changed_pixels = changed;
    if (changed == 0u) {
        out_bbox4[0] = 0u;
        out_bbox4[1] = 0u;
        out_bbox4[2] = 0u;
        out_bbox4[3] = 0u;
    } else {
        out_bbox4[0] = min_x;
        out_bbox4[1] = min_y;
        out_bbox4[2] = max_x - min_x + 1u;
        out_bbox4[3] = max_y - min_y + 1u;
    }
    return 0;
}

int32_t hyd_rgba_downscale(const uint8_t *src, uint64_t src_len,
                           uint32_t src_w, uint32_t src_h,
                           uint8_t *dst, uint64_t dst_len,
                           uint32_t dst_w, uint32_t dst_h) {
    if (!src || !dst) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    if (src_w == 0u || src_h == 0u || src_w > HYD_IO_MAX_DIM || src_h > HYD_IO_MAX_DIM) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    if (dst_w == 0u || dst_h == 0u || dst_w > src_w || dst_h > src_h) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    if (dst_w > HYD_IO_MAX_DIM || dst_h > HYD_IO_MAX_DIM) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    uint64_t src_expected = (uint64_t)src_w * (uint64_t)src_h * 4u;
    uint64_t dst_expected = (uint64_t)dst_w * (uint64_t)dst_h * 4u;
    if (src_len < src_expected || dst_len < dst_expected) {
        return HYD_IO_ERR_INVALID_ARG;
    }
    if (src_w == dst_w && src_h == dst_h) {
        memmove(dst, src, (size_t)src_expected);
        return 0;
    }
    /* Reject overlapping non-identical buffers cleanly using uintptr_t (defined in C11). */
    uintptr_t sa = (uintptr_t)src;
    uintptr_t da = (uintptr_t)dst;
    if ((da >= sa && (uint64_t)(da - sa) < src_expected) ||
        (sa >= da && (uint64_t)(sa - da) < dst_expected)) {
        return HYD_IO_ERR_INVALID_ARG;
    }

    uint64_t src_stride = (uint64_t)src_w * 4u;
    uint64_t dst_stride = (uint64_t)dst_w * 4u;
    for (uint32_t dy = 0u; dy < dst_h; dy++) {
        uint64_t y0 = ((uint64_t)dy * (uint64_t)src_h) / (uint64_t)dst_h;
        uint64_t y1 = ((uint64_t)(dy + 1u) * (uint64_t)src_h) / (uint64_t)dst_h;
        if (y1 <= y0) {
            y1 = y0 + 1u;
        }
        uint8_t *dst_row = dst + (uint64_t)dy * dst_stride;
        for (uint32_t dx = 0u; dx < dst_w; dx++) {
            uint64_t x0 = ((uint64_t)dx * (uint64_t)src_w) / (uint64_t)dst_w;
            uint64_t x1 = ((uint64_t)(dx + 1u) * (uint64_t)src_w) / (uint64_t)dst_w;
            if (x1 <= x0) {
                x1 = x0 + 1u;
            }
            uint64_t sum_r = 0u;
            uint64_t sum_g = 0u;
            uint64_t sum_b = 0u;
            uint64_t sum_a = 0u;
            uint64_t count = (y1 - y0) * (x1 - x0);
            for (uint64_t sy = y0; sy < y1; sy++) {
                const uint8_t *p = src + sy * src_stride + x0 * 4u;
                for (uint64_t sx = x0; sx < x1; sx++) {
                    sum_r += (uint64_t)p[0];
                    sum_g += (uint64_t)p[1];
                    sum_b += (uint64_t)p[2];
                    sum_a += (uint64_t)p[3];
                    p += 4u;
                }
            }
            uint64_t half = count / 2u;
            uint8_t *dp = dst_row + (uint64_t)dx * 4u;
            dp[0] = (uint8_t)((sum_r + half) / count);
            dp[1] = (uint8_t)((sum_g + half) / count);
            dp[2] = (uint8_t)((sum_b + half) / count);
            dp[3] = (uint8_t)((sum_a + half) / count);
        }
    }
    return 0;
}
