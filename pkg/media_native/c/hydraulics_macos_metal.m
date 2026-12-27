#if !defined(_DARWIN_C_SOURCE)
#  define _DARWIN_C_SOURCE
#endif

#include "hydraulics_macos_metal.h"

#import <Cocoa/Cocoa.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <VideoToolbox/VideoToolbox.h>
#import <dispatch/dispatch.h>

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(__aarch64__) || defined(__ARM_NEON)
#  include <arm_neon.h>
#  define HYD_HAVE_NEON 1
#else
#  define HYD_HAVE_NEON 0
#endif

/* Host modifier bitmask matching HOST_MOD_* in pkg/core/input_state.blood. */
#define HYD_HOST_MOD_LSHIFT (1u << 0)
#define HYD_HOST_MOD_RSHIFT (1u << 1)
#define HYD_HOST_MOD_LCTRL  (1u << 2)
#define HYD_HOST_MOD_RCTRL  (1u << 3)
#define HYD_HOST_MOD_LALT   (1u << 4)
#define HYD_HOST_MOD_RALT   (1u << 5)
#define HYD_HOST_MOD_LSUPER (1u << 6)
#define HYD_HOST_MOD_RSUPER (1u << 7)
#define HYD_HOST_MOD_NUM    (1u << 8)
#define HYD_HOST_MOD_CAPS   (1u << 9)
#define HYD_HOST_MOD_MODE   (1u << 10)

/* Host mouse button bitmask matching HOST_MOUSE_BUTTON_* in pkg/core/input_state.blood. */
#define HYD_HOST_MOUSE_LEFT   (1u << 0)
#define HYD_HOST_MOUSE_RIGHT  (1u << 1)
#define HYD_HOST_MOUSE_MIDDLE (1u << 2)
#define HYD_HOST_MOUSE_X1     (1u << 3)
#define HYD_HOST_MOUSE_X2     (1u << 4)

/* Device-dependent modifier flag masks from <IOKit/hidsystem/IOLLEvent.h>. */
#define HYD_NX_DEVICELCTLKEYMASK   0x00000001u
#define HYD_NX_DEVICELSHIFTKEYMASK 0x00000002u
#define HYD_NX_DEVICERSHIFTKEYMASK 0x00000004u
#define HYD_NX_DEVICELCMDKEYMASK   0x00000008u
#define HYD_NX_DEVICERCMDKEYMASK   0x00000010u
#define HYD_NX_DEVICELALTKEYMASK   0x00000020u
#define HYD_NX_DEVICERALTKEYMASK   0x00000040u
#define HYD_NX_DEVICERCTLKEYMASK   0x00002000u

#define HYD_MACOS_MAX_SLOTS  64u
#define HYD_MACOS_MAX_DIM    16384u
#define HYD_MAX_PS_SETS      16u
#define HYD_DROP_QUEUE_CAP   64u
#define HYD_DROP_PATH_MAX    4096u
#define HYD_EVENT_QUEUE_CAP  128u

#ifdef HYD_TESTING
static NSPasteboard *g_test_pasteboard = nil;

void hyd_macos_set_pasteboard_for_test(void *pb_ptr) {
    if (![NSThread isMainThread]) {
        return;
    }
    NSPasteboard *next = (NSPasteboard *)pb_ptr;
    if (next == g_test_pasteboard) {
        return;
    }
    if (next != nil) {
        [next retain];
    }
    if (g_test_pasteboard != nil) {
        [g_test_pasteboard release];
    }
    g_test_pasteboard = next;
}
#endif

static NSPasteboard *hyd_macos_active_pasteboard(void) {
#ifdef HYD_TESTING
    if (g_test_pasteboard != nil) {
        return g_test_pasteboard;
    }
#endif
    return [NSPasteboard generalPasteboard];
}

static uint64_t monotonic_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)(ts.tv_nsec / 1000);
}

static uint8_t hyd_clamp_u8(int32_t v) {
    if (v < 0) {
        return 0u;
    }
    if (v > 255) {
        return 255u;
    }
    return (uint8_t)v;
}

static int32_t clamp_i32_double(double v) {
    if (!isfinite(v)) {
        return 0;
    }
    if (v >= (double)INT32_MAX) {
        return INT32_MAX;
    }
    if (v <= (double)INT32_MIN) {
        return INT32_MIN;
    }
    return (int32_t)llround(v);
}

static size_t utf8_safe_buf_len(const uint8_t *buf, size_t len) {
    if (len == 0u) {
        return 0u;
    }
    if ((buf[len - 1u] & 0x80u) == 0u) {
        return len;
    }
    size_t i = len;
    while (i > 0u && (buf[i - 1u] & 0xC0u) == 0x80u) {
        i--;
    }
    if (i == 0u) {
        return 0u;
    }
    uint8_t lead = buf[i - 1u];
    size_t need = 0u;
    if ((lead & 0xE0u) == 0xC0u) need = 2u;
    else if ((lead & 0xF0u) == 0xE0u) need = 3u;
    else if ((lead & 0xF8u) == 0xF0u) need = 4u;
    else return i - 1u;
    return ((len - (i - 1u)) < need) ? (i - 1u) : len;
}

static size_t utf8_safe_prefix_len(const char *s, size_t max_len) {
    size_t len = strlen(s);
    if (len <= max_len) {
        return len;
    }
    return utf8_safe_buf_len((const uint8_t *)s, max_len);
}

/* ========================================================================= */
/*  Shared drop queue & pending event queue                                  */
/* ========================================================================= */

typedef struct HydDropQueue {
    uint8_t slots[HYD_DROP_QUEUE_CAP][HYD_DROP_PATH_MAX];
    uint32_t lens[HYD_DROP_QUEUE_CAP];
    uint32_t head;
    uint32_t tail;
} HydDropQueue;

static bool drop_queue_push(HydDropQueue *q, const uint8_t *data, size_t len) {
    if (len == 0u) {
        return false;
    }
    size_t n = len;
    if (n > HYD_DROP_PATH_MAX - 1u) {
        n = HYD_DROP_PATH_MAX - 1u;
    }
    n = utf8_safe_buf_len(data, n);
    if (n == 0u) {
        return false;
    }
    uint32_t next = (q->head + 1u) % HYD_DROP_QUEUE_CAP;
    if (next == q->tail) {
        return false;
    }
    memcpy(q->slots[q->head], data, n);
    q->slots[q->head][n] = 0u;
    q->lens[q->head] = (uint32_t)n;
    q->head = next;
    return true;
}

static int32_t drop_queue_pop(HydDropQueue *q, uint8_t *out_buf, uint32_t cap) {
    if (q->tail == q->head) {
        out_buf[0] = 0u;
        return 0;
    }
    uint32_t src_len = q->lens[q->tail];
    size_t max_copy = (size_t)(cap - 1u);
    if (max_copy > (size_t)INT32_MAX) {
        max_copy = (size_t)INT32_MAX;
    }
    size_t n = (src_len <= max_copy) ? (size_t)src_len : max_copy;
    n = utf8_safe_buf_len(q->slots[q->tail], n);
    if (n > 0u) {
        memcpy(out_buf, q->slots[q->tail], n);
    }
    out_buf[n] = 0u;
    q->lens[q->tail] = 0u;
    q->tail = (q->tail + 1u) % HYD_DROP_QUEUE_CAP;
    return (int32_t)n;
}

typedef struct HydEventQueue {
    HydInputEvent slots[HYD_EVENT_QUEUE_CAP];
    uint32_t head;
    uint32_t tail;
} HydEventQueue;

static bool event_queue_push(HydEventQueue *q, const HydInputEvent *ev) {
    uint32_t next = (q->head + 1u) % HYD_EVENT_QUEUE_CAP;
    if (next == q->tail) {
        return false;
    }
    q->slots[q->head] = *ev;
    q->head = next;
    return true;
}

static bool event_queue_pop(HydEventQueue *q, HydInputEvent *out_ev) {
    if (q->tail == q->head) {
        return false;
    }
    *out_ev = q->slots[q->tail];
    q->tail = (q->tail + 1u) % HYD_EVENT_QUEUE_CAP;
    return true;
}

/* ========================================================================= */
/*  YUV coefficients & D4 orientation matrix                                 */
/* ========================================================================= */

static inline void hyd_yuv_coeffs(
    int full_range,
    int bt709,
    int32_t *out_y_off,
    int32_t *out_cy,
    int32_t *out_crv,
    int32_t *out_cgu,
    int32_t *out_cgv,
    int32_t *out_cbu) {
    if (full_range) {
        *out_y_off = 0;
        *out_cy = 256;
        if (bt709) {
            *out_crv = 403; *out_cgu = 48; *out_cgv = 120; *out_cbu = 475;
        } else {
            *out_crv = 359; *out_cgu = 88; *out_cgv = 183; *out_cbu = 454;
        }
    } else {
        *out_y_off = 16;
        *out_cy = 298;
        if (bt709) {
            *out_crv = 459; *out_cgu = 55; *out_cgv = 136; *out_cbu = 541;
        } else {
            *out_crv = 409; *out_cgu = 100; *out_cgv = 208; *out_cbu = 516;
        }
    }
}

/* Inverse D4 orientation transform matching Orientation.to_u8() (0..7):
 * bit 2 (& 4) is horizontal flip applied BEFORE CW rotation by (orient & 3) * 90 deg. */
static void hyd_d4_params(
    uint32_t orient,
    float *m00, float *m01, float *m10, float *m11,
    float *ox, float *oy) {
    switch (orient & 7u) {
        case 0u: *m00 =  1.0f; *m01 =  0.0f; *m10 =  0.0f; *m11 =  1.0f; *ox = 0.0f; *oy = 0.0f; break;
        case 1u: *m00 =  0.0f; *m01 =  1.0f; *m10 = -1.0f; *m11 =  0.0f; *ox = 0.0f; *oy = 1.0f; break;
        case 2u: *m00 = -1.0f; *m01 =  0.0f; *m10 =  0.0f; *m11 = -1.0f; *ox = 1.0f; *oy = 1.0f; break;
        case 3u: *m00 =  0.0f; *m01 = -1.0f; *m10 =  1.0f; *m11 =  0.0f; *ox = 1.0f; *oy = 0.0f; break;
        case 4u: *m00 = -1.0f; *m01 =  0.0f; *m10 =  0.0f; *m11 =  1.0f; *ox = 1.0f; *oy = 0.0f; break;
        case 5u: *m00 =  0.0f; *m01 = -1.0f; *m10 = -1.0f; *m11 =  0.0f; *ox = 1.0f; *oy = 1.0f; break;
        case 6u: *m00 =  1.0f; *m01 =  0.0f; *m10 =  0.0f; *m11 = -1.0f; *ox = 0.0f; *oy = 1.0f; break;
        default: *m00 =  0.0f; *m01 =  1.0f; *m10 =  1.0f; *m11 =  0.0f; *ox = 0.0f; *oy = 0.0f; break;
    }
}

#if HYD_HAVE_NEON
static inline uint8x8_t hyd_neon_nv12_8px_chan(
    int16x8_t y,
    int16x8_t u,
    int16x8_t v,
    int16_t cy,
    int16_t cu,
    int16_t cv,
    int32x4_t v128) {
    int32x4_t lo = vmlal_n_s16(v128, vget_low_s16(y), cy);
    int32x4_t hi = vmlal_n_s16(v128, vget_high_s16(y), cy);
    if (cu != 0) {
        lo = vmlal_n_s16(lo, vget_low_s16(u), cu);
        hi = vmlal_n_s16(hi, vget_high_s16(u), cu);
    }
    if (cv != 0) {
        lo = vmlal_n_s16(lo, vget_low_s16(v), cv);
        hi = vmlal_n_s16(hi, vget_high_s16(v), cv);
    }
    lo = vshrq_n_s32(lo, 8);
    hi = vshrq_n_s32(hi, 8);
    return vqmovn_u16(vcombine_u16(vqmovun_s32(lo), vqmovun_s32(hi)));
}
#endif

static void hyd_convert_nv12_to_rgba(
    const uint8_t *y_plane,
    size_t y_bpr,
    const uint8_t *uv_plane,
    size_t uv_bpr,
    uint8_t *out_rgba,
    uint32_t w,
    uint32_t h,
    int full_range,
    int bt709) {
    int32_t y_off = 0, cy = 0, crv = 0, cgu = 0, cgv = 0, cbu = 0;
    hyd_yuv_coeffs(full_range, bt709, &y_off, &cy, &crv, &cgu, &cgv, &cbu);
    size_t row_bytes = (size_t)w * 4u;

#if HYD_HAVE_NEON
    const int16x8_t vy_off = vdupq_n_s16((int16_t)y_off);
    const int16x8_t v128_16 = vdupq_n_s16(128);
    const int32x4_t v128_32 = vdupq_n_s32(128);
    const uint8x16_t va = vdupq_n_u8(255u);
#endif

    for (uint32_t y = 0u; y < h; y++) {
        const uint8_t *y_row = y_plane + (size_t)y * y_bpr;
        const uint8_t *uv_row = uv_plane + (size_t)(y >> 1u) * uv_bpr;
        uint8_t *d = out_rgba + (size_t)y * row_bytes;
        uint32_t x = 0u;

#if HYD_HAVE_NEON
        for (; x + 16u <= w; x += 16u) {
            uint8x16_t yvec = vld1q_u8(y_row + x);
            uint8x8x2_t uvpair = vld2_u8(uv_row + x);
            uint8x8x2_t udup = vzip_u8(uvpair.val[0], uvpair.val[0]);
            uint8x8x2_t vdup = vzip_u8(uvpair.val[1], uvpair.val[1]);

            int16x8_t y_lo = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(yvec))), vy_off);
            int16x8_t y_hi = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(yvec))), vy_off);
            int16x8_t u_lo = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(udup.val[0])), v128_16);
            int16x8_t u_hi = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(udup.val[1])), v128_16);
            int16x8_t v_lo = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vdup.val[0])), v128_16);
            int16x8_t v_hi = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vdup.val[1])), v128_16);

            uint8x8_t r_lo = hyd_neon_nv12_8px_chan(y_lo, u_lo, v_lo, (int16_t)cy, 0, (int16_t)crv, v128_32);
            uint8x8_t r_hi = hyd_neon_nv12_8px_chan(y_hi, u_hi, v_hi, (int16_t)cy, 0, (int16_t)crv, v128_32);
            uint8x8_t g_lo = hyd_neon_nv12_8px_chan(y_lo, u_lo, v_lo, (int16_t)cy, (int16_t)(-cgu), (int16_t)(-cgv), v128_32);
            uint8x8_t g_hi = hyd_neon_nv12_8px_chan(y_hi, u_hi, v_hi, (int16_t)cy, (int16_t)(-cgu), (int16_t)(-cgv), v128_32);
            uint8x8_t b_lo = hyd_neon_nv12_8px_chan(y_lo, u_lo, v_lo, (int16_t)cy, (int16_t)cbu, 0, v128_32);
            uint8x8_t b_hi = hyd_neon_nv12_8px_chan(y_hi, u_hi, v_hi, (int16_t)cy, (int16_t)cbu, 0, v128_32);

            uint8x16x4_t rgba;
            rgba.val[0] = vcombine_u8(r_lo, r_hi);
            rgba.val[1] = vcombine_u8(g_lo, g_hi);
            rgba.val[2] = vcombine_u8(b_lo, b_hi);
            rgba.val[3] = va;
            vst4q_u8(d + (size_t)x * 4u, rgba);
        }
#endif

        for (; x < w; x++) {
            int32_t yy = ((int32_t)y_row[x] - y_off) * cy + 128;
            size_t uv_idx = (size_t)(x & ~1u);
            int32_t u = (int32_t)uv_row[uv_idx] - 128;
            int32_t v = (int32_t)uv_row[uv_idx + 1u] - 128;
            uint8_t *px = d + (size_t)x * 4u;
            px[0] = hyd_clamp_u8((yy + crv * v) >> 8);
            px[1] = hyd_clamp_u8((yy - cgu * u - cgv * v) >> 8);
            px[2] = hyd_clamp_u8((yy + cbu * u) >> 8);
            px[3] = 255u;
        }
    }
}

/* ========================================================================= */
/*  Metal probe                                                              */
/* ========================================================================= */

int32_t hyd_macos_metal_probe(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (dev == nil) {
            return 0;
        }
        [dev release];
        return 1;
    }
}

/* ========================================================================= */
/*  VideoToolbox hardware decoder                                            */
/* ========================================================================= */

typedef struct HydParamSetList {
    uint8_t *data[HYD_MAX_PS_SETS];
    size_t lens[HYD_MAX_PS_SETS];
    size_t count;
} HydParamSetList;

static void ps_list_clear(HydParamSetList *list) {
    for (size_t i = 0u; i < list->count; i++) {
        free(list->data[i]);
        list->data[i] = NULL;
        list->lens[i] = 0u;
    }
    list->count = 0u;
}

static bool ps_list_push_copy(HydParamSetList *list, const uint8_t *bytes, size_t len) {
    if (len == 0u || list->count >= HYD_MAX_PS_SETS) {
        return false;
    }
    uint8_t *copy = (uint8_t *)malloc(len);
    if (copy == NULL) {
        return false;
    }
    memcpy(copy, bytes, len);
    list->data[list->count] = copy;
    list->lens[list->count] = len;
    list->count++;
    return true;
}

static bool ps_list_equals(const HydParamSetList *a, const HydParamSetList *b) {
    if (a->count != b->count) {
        return false;
    }
    for (size_t i = 0u; i < a->count; i++) {
        if (a->lens[i] != b->lens[i]) {
            return false;
        }
        if (a->lens[i] > 0u && memcmp(a->data[i], b->data[i], a->lens[i]) != 0) {
            return false;
        }
    }
    return true;
}

static void ps_list_swap(HydParamSetList *dst, HydParamSetList *src) {
    HydParamSetList tmp = *dst;
    *dst = *src;
    *src = tmp;
}

typedef struct HydVtFrameOut {
    CVPixelBufferRef pb;
    OSStatus status;
} HydVtFrameOut;

typedef struct HydVtDecoder {
    uint64_t handle;
    uint32_t codec_id;
    VTDecompressionSessionRef session;
    CMVideoFormatDescriptionRef fmt_desc;
    HydParamSetList vps;
    HydParamSetList sps;
    HydParamSetList pps;
    uint8_t *avcc_buf;
    size_t avcc_cap;
    size_t avcc_len;
    CVPixelBufferRef latest_pb;
    uint32_t width;
    uint32_t height;
    int full_range;
    int bt709;
    uint64_t frame_index;
} HydVtDecoder;

typedef struct HydVtSlot {
    bool in_use;
    uint64_t handle;
    HydVtDecoder *dec;
} HydVtSlot;

static pthread_mutex_t g_vt_mu = PTHREAD_MUTEX_INITIALIZER;
static HydVtSlot g_vt_slots[HYD_MACOS_MAX_SLOTS] = {0};
static uint64_t g_vt_next_gen = 1u;

static HydVtDecoder *vt_lookup_locked(uint64_t handle) {
    if (handle == 0u) {
        return NULL;
    }
    uint64_t idx = (handle & 0xFFu);
    if (idx == 0u || idx > HYD_MACOS_MAX_SLOTS) {
        return NULL;
    }
    HydVtSlot *slot = &g_vt_slots[idx - 1u];
    if (!slot->in_use || slot->handle != handle || slot->dec == NULL) {
        return NULL;
    }
    return slot->dec;
}

static void vt_release_session_locked(HydVtDecoder *dec) {
    if (dec->session != NULL) {
        (void)VTDecompressionSessionWaitForAsynchronousFrames(dec->session);
        VTDecompressionSessionInvalidate(dec->session);
        CFRelease(dec->session);
        dec->session = NULL;
    }
    if (dec->fmt_desc != NULL) {
        CFRelease(dec->fmt_desc);
        dec->fmt_desc = NULL;
    }
}

static void vt_output_callback(
    void *decompressionOutputRefCon,
    void *sourceFrameRefCon,
    OSStatus status,
    VTDecodeInfoFlags infoFlags,
    CVImageBufferRef imageBuffer,
    CMTime presentationTimeStamp,
    CMTime presentationDuration) {
    (void)decompressionOutputRefCon;
    (void)infoFlags;
    (void)presentationTimeStamp;
    (void)presentationDuration;
    if (sourceFrameRefCon == NULL) {
        return;
    }
    HydVtFrameOut *out = (HydVtFrameOut *)sourceFrameRefCon;
    out->status = status;
    if (status == noErr && imageBuffer != NULL) {
        if (out->pb != NULL) {
            CVPixelBufferRelease(out->pb);
        }
        out->pb = CVPixelBufferRetain(imageBuffer);
    }
}

static bool vt_has_all_ps(const HydVtDecoder *dec) {
    if (dec->codec_id == HYD_CODEC_H264) {
        return dec->sps.count > 0u && dec->pps.count > 0u;
    }
    if (dec->codec_id == HYD_CODEC_H265) {
        return dec->vps.count > 0u && dec->sps.count > 0u && dec->pps.count > 0u;
    }
    return false;
}

static bool vt_create_session_locked(HydVtDecoder *dec) {
    if (!vt_has_all_ps(dec)) {
        return false;
    }
    vt_release_session_locked(dec);

    const uint8_t *ptrs[HYD_MAX_PS_SETS * 3u];
    size_t sizes[HYD_MAX_PS_SETS * 3u];
    size_t count = 0u;

    if (dec->codec_id == HYD_CODEC_H265) {
        for (size_t i = 0u; i < dec->vps.count; i++) {
            ptrs[count] = dec->vps.data[i];
            sizes[count] = dec->vps.lens[i];
            count++;
        }
    }
    for (size_t i = 0u; i < dec->sps.count; i++) {
        ptrs[count] = dec->sps.data[i];
        sizes[count] = dec->sps.lens[i];
        count++;
    }
    for (size_t i = 0u; i < dec->pps.count; i++) {
        ptrs[count] = dec->pps.data[i];
        sizes[count] = dec->pps.lens[i];
        count++;
    }

    CMVideoFormatDescriptionRef fmt = NULL;
    OSStatus st = noErr;
    if (dec->codec_id == HYD_CODEC_H264) {
        st = CMVideoFormatDescriptionCreateFromH264ParameterSets(
            kCFAllocatorDefault, count, ptrs, sizes, 4, &fmt);
    } else {
        st = CMVideoFormatDescriptionCreateFromHEVCParameterSets(
            kCFAllocatorDefault, count, ptrs, sizes, 4, NULL, &fmt);
    }
    if (st != noErr || fmt == NULL) {
        if (fmt != NULL) {
            CFRelease(fmt);
        }
        return false;
    }

    bool ok = false;
    @autoreleasepool {
        NSDictionary *dec_spec = @{
            (id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @YES,
        };
        NSDictionary *dst_attrs = @{
            (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
            (id)kCVPixelBufferMetalCompatibilityKey : @YES,
            (id)kCVPixelBufferIOSurfacePropertiesKey : @{},
        };
        VTDecompressionOutputCallbackRecord cb;
        cb.decompressionOutputCallback = vt_output_callback;
        cb.decompressionOutputRefCon = NULL;

        VTDecompressionSessionRef sess = NULL;
        st = VTDecompressionSessionCreate(
            kCFAllocatorDefault,
            fmt,
            (CFDictionaryRef)dec_spec,
            (CFDictionaryRef)dst_attrs,
            &cb,
            &sess);
        if (st == noErr && sess != NULL) {
            (void)VTSessionSetProperty(
                sess, kVTDecompressionPropertyKey_RealTime, kCFBooleanTrue);
            dec->fmt_desc = fmt;
            dec->session = sess;
            ok = true;
        } else {
            if (sess != NULL) {
                CFRelease(sess);
            }
            CFRelease(fmt);
        }
    }
    return ok;
}

static bool vt_ensure_avcc_cap(HydVtDecoder *dec, size_t need) {
    if (need <= dec->avcc_cap) {
        return true;
    }
    size_t cap = (dec->avcc_cap == 0u) ? 65536u : dec->avcc_cap;
    while (cap < need) {
        if (cap > SIZE_MAX / 2u) {
            cap = need;
            break;
        }
        cap *= 2u;
    }
    uint8_t *next = (uint8_t *)realloc(dec->avcc_buf, cap);
    if (next == NULL) {
        return false;
    }
    dec->avcc_buf = next;
    dec->avcc_cap = cap;
    return true;
}

static bool vt_append_avcc_nal(HydVtDecoder *dec, const uint8_t *nal, size_t nal_len) {
    if (nal_len == 0u || nal_len > (size_t)UINT32_MAX) {
        return false;
    }
    if (dec->avcc_len > SIZE_MAX - 4u || dec->avcc_len + 4u > SIZE_MAX - nal_len) {
        return false;
    }
    size_t need = dec->avcc_len + 4u + nal_len;
    if (!vt_ensure_avcc_cap(dec, need)) {
        return false;
    }
    uint8_t *p = dec->avcc_buf + dec->avcc_len;
    uint32_t l32 = (uint32_t)nal_len;
    p[0] = (uint8_t)((l32 >> 24u) & 0xFFu);
    p[1] = (uint8_t)((l32 >> 16u) & 0xFFu);
    p[2] = (uint8_t)((l32 >> 8u) & 0xFFu);
    p[3] = (uint8_t)(l32 & 0xFFu);
    memcpy(p + 4u, nal, nal_len);
    dec->avcc_len = need;
    return true;
}

static bool find_next_start_code(
    const uint8_t *buf,
    size_t len,
    size_t start,
    size_t *out_pos,
    size_t *out_sc_len) {
    size_t i = start;
    while (i < len && len - i >= 3u) {
        if (buf[i] == 0u && buf[i + 1u] == 0u) {
            if (len - i >= 4u && buf[i + 2u] == 0u && buf[i + 3u] == 1u) {
                *out_pos = i;
                *out_sc_len = 4u;
                return true;
            }
            if (buf[i + 2u] == 1u) {
                *out_pos = i;
                *out_sc_len = 3u;
                return true;
            }
        }
        i++;
    }
    return false;
}

static size_t trim_trailing_zeros(const uint8_t *nal, size_t len) {
    while (len > 0u && nal[len - 1u] == 0u) {
        len--;
    }
    return len;
}

static void inspect_pb_color(CVPixelBufferRef pb, int *out_full_range, int *out_bt709) {
    OSType pfmt = CVPixelBufferGetPixelFormatType(pb);
    *out_full_range = (pfmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) ? 1 : 0;
    int bt709 = 0;
    CFTypeRef matrix = CVBufferCopyAttachment(pb, kCVImageBufferYCbCrMatrixKey, NULL);
    if (matrix != NULL) {
        if (CFGetTypeID(matrix) == CFStringGetTypeID() &&
            CFStringCompare((CFStringRef)matrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2, 0) == kCFCompareEqualTo) {
            bt709 = 1;
        }
        CFRelease(matrix);
    }
    *out_bt709 = bt709;
}

static int32_t vt_run_decode_locked(
    HydVtDecoder *dec,
    int64_t pts_us,
    HydVtFrameOut *out_frame) {
    memset(out_frame, 0, sizeof(*out_frame));
    if (dec->session == NULL || dec->fmt_desc == NULL || dec->avcc_len == 0u) {
        return 0;
    }

    CMBlockBufferRef block_buf = NULL;
    OSStatus st = CMBlockBufferCreateWithMemoryBlock(
        kCFAllocatorDefault,
        dec->avcc_buf,
        dec->avcc_len,
        kCFAllocatorNull,
        NULL,
        0u,
        dec->avcc_len,
        0u,
        &block_buf);
    if (st != noErr || block_buf == NULL) {
        if (block_buf != NULL) {
            CFRelease(block_buf);
        }
        return -EIO;
    }

    CMSampleTimingInfo timing;
    timing.duration = kCMTimeInvalid;
    timing.presentationTimeStamp = CMTimeMake(pts_us, 1000000);
    timing.decodeTimeStamp = kCMTimeInvalid;
    const size_t sample_size = dec->avcc_len;

    CMSampleBufferRef sample_buf = NULL;
    st = CMSampleBufferCreateReady(
        kCFAllocatorDefault,
        block_buf,
        dec->fmt_desc,
        1,
        1,
        &timing,
        1,
        &sample_size,
        &sample_buf);
    if (st != noErr || sample_buf == NULL) {
        if (sample_buf != NULL) {
            CFRelease(sample_buf);
        }
        CFRelease(block_buf);
        return -EIO;
    }

    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample_buf, true);
    if (attachments != NULL && CFArrayGetCount(attachments) > 0) {
        CFMutableDictionaryRef dict = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);
        if (dict != NULL) {
            CFDictionarySetValue(dict, kCMSampleAttachmentKey_DisplayImmediately, kCFBooleanTrue);
        }
    }

    VTDecodeInfoFlags info_flags = 0u;
    st = VTDecompressionSessionDecodeFrame(
        dec->session,
        sample_buf,
        0u,
        out_frame,
        &info_flags);

    CFRelease(sample_buf);
    CFRelease(block_buf);

    if (st != noErr) {
        if (out_frame->pb != NULL) {
            CVPixelBufferRelease(out_frame->pb);
            out_frame->pb = NULL;
        }
        out_frame->status = st;
        return (int32_t)st;
    }
    return 0;
}

uint64_t hyd_macos_vt_open(uint32_t codec_id) {
    if (codec_id != HYD_CODEC_H264 && codec_id != HYD_CODEC_H265) {
        return 0u;
    }

    pthread_mutex_lock(&g_vt_mu);
    int32_t slot_idx = -1;
    for (uint32_t i = 0u; i < HYD_MACOS_MAX_SLOTS; i++) {
        if (!g_vt_slots[i].in_use) {
            slot_idx = (int32_t)i;
            break;
        }
    }
    if (slot_idx < 0) {
        pthread_mutex_unlock(&g_vt_mu);
        return 0u;
    }

    HydVtDecoder *dec = (HydVtDecoder *)calloc(1u, sizeof(HydVtDecoder));
    if (dec == NULL) {
        pthread_mutex_unlock(&g_vt_mu);
        return 0u;
    }

    uint64_t gen = g_vt_next_gen++;
    if (g_vt_next_gen == 0u || (g_vt_next_gen & (UINT64_C(0xFF) << 56u)) != 0u) {
        g_vt_next_gen = 1u;
    }
    uint64_t handle = (gen << 8u) | (uint64_t)((uint32_t)slot_idx + 1u);
    dec->handle = handle;
    dec->codec_id = codec_id;
    g_vt_slots[slot_idx].in_use = true;
    g_vt_slots[slot_idx].handle = handle;
    g_vt_slots[slot_idx].dec = dec;

    pthread_mutex_unlock(&g_vt_mu);
    return handle;
}

int32_t hyd_macos_vt_decode_packet(
    uint64_t handle,
    const uint8_t *data,
    size_t len,
    int64_t pts_us,
    int32_t is_config,
    HydFrameMetrics *out_metrics) {
    if (out_metrics != NULL) {
        memset(out_metrics, 0, sizeof(*out_metrics));
    }
    if (data == NULL && len > 0u) {
        return -EINVAL;
    }

    uint64_t start_us = monotonic_us();
    pthread_mutex_lock(&g_vt_mu);
    HydVtDecoder *dec = vt_lookup_locked(handle);
    if (dec == NULL) {
        pthread_mutex_unlock(&g_vt_mu);
        return -EINVAL;
    }
    if (len == 0u) {
        pthread_mutex_unlock(&g_vt_mu);
        return 0;
    }

    HydParamSetList pkt_vps = {0};
    HydParamSetList pkt_sps = {0};
    HydParamSetList pkt_pps = {0};
    dec->avcc_len = 0u;
    bool has_idr = false;
    bool parse_ok = true;

    size_t sc_pos = 0u;
    size_t sc_len = 0u;
    size_t cursor = 0u;
    if (find_next_start_code(data, len, 0u, &sc_pos, &sc_len)) {
        cursor = sc_pos;
        while (cursor < len) {
            size_t nal_start = cursor + sc_len;
            size_t next_pos = len;
            size_t next_sc_len = 0u;
            bool found_next = find_next_start_code(data, len, nal_start, &next_pos, &next_sc_len);
            size_t nal_end = found_next ? next_pos : len;
            if (nal_end > nal_start) {
                const uint8_t *nal = data + nal_start;
                size_t nal_len = nal_end - nal_start;
                if (dec->codec_id == HYD_CODEC_H264) {
                    uint8_t nt = nal[0] & 0x1Fu;
                    if (nt == 7u) {
                        size_t tlen = trim_trailing_zeros(nal, nal_len);
                        if (tlen > 0u && !ps_list_push_copy(&pkt_sps, nal, tlen)) {
                            parse_ok = false;
                            break;
                        }
                    } else if (nt == 8u) {
                        size_t tlen = trim_trailing_zeros(nal, nal_len);
                        if (tlen > 0u && !ps_list_push_copy(&pkt_pps, nal, tlen)) {
                            parse_ok = false;
                            break;
                        }
                    } else if (nt == 9u) {
                        /* Skip AUD NAL unit. */
                    } else {
                        if (nt == 5u) {
                            has_idr = true;
                        }
                        if (!vt_append_avcc_nal(dec, nal, nal_len)) {
                            parse_ok = false;
                            break;
                        }
                    }
                } else {
                    uint8_t nt = (nal[0] >> 1u) & 0x3Fu;
                    if (nt == 32u) {
                        size_t tlen = trim_trailing_zeros(nal, nal_len);
                        if (tlen > 0u && !ps_list_push_copy(&pkt_vps, nal, tlen)) {
                            parse_ok = false;
                            break;
                        }
                    } else if (nt == 33u) {
                        size_t tlen = trim_trailing_zeros(nal, nal_len);
                        if (tlen > 0u && !ps_list_push_copy(&pkt_sps, nal, tlen)) {
                            parse_ok = false;
                            break;
                        }
                    } else if (nt == 34u) {
                        size_t tlen = trim_trailing_zeros(nal, nal_len);
                        if (tlen > 0u && !ps_list_push_copy(&pkt_pps, nal, tlen)) {
                            parse_ok = false;
                            break;
                        }
                    } else if (nt == 35u) {
                        /* Skip AUD NAL unit. */
                    } else {
                        if (nt == 19u || nt == 20u) {
                            has_idr = true;
                        }
                        if (!vt_append_avcc_nal(dec, nal, nal_len)) {
                            parse_ok = false;
                            break;
                        }
                    }
                }
            }
            if (!found_next) {
                break;
            }
            cursor = next_pos;
            sc_len = next_sc_len;
        }
    }

    if (!parse_ok) {
        ps_list_clear(&pkt_vps);
        ps_list_clear(&pkt_sps);
        ps_list_clear(&pkt_pps);
        pthread_mutex_unlock(&g_vt_mu);
        return -ENOMEM;
    }

    bool ps_changed = false;
    if (pkt_vps.count > 0u) {
        if (!ps_list_equals(&dec->vps, &pkt_vps)) {
            ps_list_swap(&dec->vps, &pkt_vps);
            ps_changed = true;
        }
    }
    if (pkt_sps.count > 0u) {
        if (!ps_list_equals(&dec->sps, &pkt_sps)) {
            ps_list_swap(&dec->sps, &pkt_sps);
            ps_changed = true;
        }
    }
    if (pkt_pps.count > 0u) {
        if (!ps_list_equals(&dec->pps, &pkt_pps)) {
            ps_list_swap(&dec->pps, &pkt_pps);
            ps_changed = true;
        }
    }
    ps_list_clear(&pkt_vps);
    ps_list_clear(&pkt_sps);
    ps_list_clear(&pkt_pps);

    if (ps_changed) {
        vt_release_session_locked(dec);
    }
    if (dec->session == NULL && vt_has_all_ps(dec)) {
        if (!vt_create_session_locked(dec)) {
            pthread_mutex_unlock(&g_vt_mu);
            return HYD_METAL_ERR_SESSION_INIT;
        }
    }

    if (is_config != 0 || dec->avcc_len == 0u || dec->session == NULL) {
        pthread_mutex_unlock(&g_vt_mu);
        return 0;
    }

    HydVtFrameOut frame_out;
    int32_t rc = vt_run_decode_locked(dec, pts_us, &frame_out);
    OSStatus err_st = (rc != 0) ? (OSStatus)rc : frame_out.status;
    if (err_st == kVTInvalidSessionErr || err_st == kVTVideoDecoderMalfunctionErr) {
        vt_release_session_locked(dec);
        if (has_idr) {
            if (!vt_create_session_locked(dec)) {
                pthread_mutex_unlock(&g_vt_mu);
                return HYD_METAL_ERR_SESSION_INIT;
            }
            rc = vt_run_decode_locked(dec, pts_us, &frame_out);
            err_st = (rc != 0) ? (OSStatus)rc : frame_out.status;
        } else {
            pthread_mutex_unlock(&g_vt_mu);
            return 0;
        }
    }
    if (rc != 0 || err_st != noErr) {
        if (frame_out.pb != NULL) {
            CVPixelBufferRelease(frame_out.pb);
        }
        pthread_mutex_unlock(&g_vt_mu);
        return -EIO;
    }

    if (frame_out.pb == NULL) {
        pthread_mutex_unlock(&g_vt_mu);
        return 0;
    }

    size_t pw = CVPixelBufferGetWidth(frame_out.pb);
    size_t ph = CVPixelBufferGetHeight(frame_out.pb);
    if (pw == 0u || ph == 0u || pw > HYD_MACOS_MAX_DIM || ph > HYD_MACOS_MAX_DIM) {
        CVPixelBufferRelease(frame_out.pb);
        pthread_mutex_unlock(&g_vt_mu);
        return -EIO;
    }

    if (dec->latest_pb != NULL) {
        CVPixelBufferRelease(dec->latest_pb);
    }
    dec->latest_pb = frame_out.pb;
    dec->width = (uint32_t)pw;
    dec->height = (uint32_t)ph;
    inspect_pb_color(frame_out.pb, &dec->full_range, &dec->bt709);
    dec->frame_index++;

    uint64_t end_us = monotonic_us();
    if (out_metrics != NULL) {
        out_metrics->width = dec->width;
        out_metrics->height = dec->height;
        out_metrics->dec_backend = HYD_DEC_VIDEOTOOLBOX;
        out_metrics->present_backend = HYD_PRESENT_NONE;
        out_metrics->decode_us = (end_us >= start_us) ? (end_us - start_us) : 0u;
        out_metrics->upload_present_us = 0u;
        out_metrics->frame_index = dec->frame_index;
    }

    pthread_mutex_unlock(&g_vt_mu);
    return 1;
}

int32_t hyd_macos_vt_reset(uint64_t handle) {
    pthread_mutex_lock(&g_vt_mu);
    HydVtDecoder *dec = vt_lookup_locked(handle);
    if (dec == NULL) {
        pthread_mutex_unlock(&g_vt_mu);
        return -EINVAL;
    }
    vt_release_session_locked(dec);
    ps_list_clear(&dec->vps);
    ps_list_clear(&dec->sps);
    ps_list_clear(&dec->pps);
    if (dec->latest_pb != NULL) {
        CVPixelBufferRelease(dec->latest_pb);
        dec->latest_pb = NULL;
    }
    dec->avcc_len = 0u;
    dec->width = 0u;
    dec->height = 0u;
    dec->full_range = 0;
    dec->bt709 = 0;
    dec->frame_index = 0u;
    pthread_mutex_unlock(&g_vt_mu);
    return 0;
}

int32_t hyd_macos_vt_snapshot_rgba(
    uint64_t handle,
    uint8_t *out_rgba,
    size_t out_cap,
    uint32_t *out_w,
    uint32_t *out_h) {
    if (out_w != NULL) *out_w = 0u;
    if (out_h != NULL) *out_h = 0u;

    pthread_mutex_lock(&g_vt_mu);
    HydVtDecoder *dec = vt_lookup_locked(handle);
    if (dec == NULL) {
        pthread_mutex_unlock(&g_vt_mu);
        return -EINVAL;
    }
    if (dec->latest_pb == NULL) {
        pthread_mutex_unlock(&g_vt_mu);
        return -EAGAIN;
    }
    CVPixelBufferRef pb = CVPixelBufferRetain(dec->latest_pb);
    uint32_t w = dec->width;
    uint32_t h = dec->height;
    int full_range = dec->full_range;
    int bt709 = dec->bt709;
    pthread_mutex_unlock(&g_vt_mu);

    if (w == 0u || h == 0u || w > HYD_MACOS_MAX_DIM || h > HYD_MACOS_MAX_DIM) {
        CVPixelBufferRelease(pb);
        return -EINVAL;
    }
    if (out_w != NULL) *out_w = w;
    if (out_h != NULL) *out_h = h;

    size_t row_bytes = (size_t)w * 4u;
    if ((size_t)h > SIZE_MAX / row_bytes) {
        CVPixelBufferRelease(pb);
        return -EOVERFLOW;
    }
    size_t need = row_bytes * (size_t)h;
    if (out_rgba == NULL || out_cap < need) {
        CVPixelBufferRelease(pb);
        return -ENOBUFS;
    }

    OSType pfmt = CVPixelBufferGetPixelFormatType(pb);
    if (pfmt != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
        pfmt != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
        CVPixelBufferRelease(pb);
        return -ENOTSUP;
    }

    CVReturn lock_rc = CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    if (lock_rc != kCVReturnSuccess) {
        CVPixelBufferRelease(pb);
        return -EIO;
    }

    int32_t rc = -EIO;
    if (CVPixelBufferGetPlaneCount(pb) >= 2u) {
        const uint8_t *y_plane = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0u);
        const uint8_t *uv_plane = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1u);
        size_t y_bpr = CVPixelBufferGetBytesPerRowOfPlane(pb, 0u);
        size_t uv_bpr = CVPixelBufferGetBytesPerRowOfPlane(pb, 1u);
        size_t min_uv_bpr = (size_t)((w + 1u) & ~1u);
        if (y_plane != NULL && uv_plane != NULL && y_bpr >= (size_t)w && uv_bpr >= min_uv_bpr) {
            hyd_convert_nv12_to_rgba(y_plane, y_bpr, uv_plane, uv_bpr, out_rgba, w, h, full_range, bt709);
            rc = 0;
        }
    }

    (void)CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    CVPixelBufferRelease(pb);
    return rc;
}

void hyd_macos_vt_close(uint64_t handle) {
    if (handle == 0u) {
        return;
    }
    pthread_mutex_lock(&g_vt_mu);
    uint64_t idx = (handle & 0xFFu);
    if (idx == 0u || idx > HYD_MACOS_MAX_SLOTS ||
        !g_vt_slots[idx - 1u].in_use || g_vt_slots[idx - 1u].handle != handle) {
        pthread_mutex_unlock(&g_vt_mu);
        return;
    }
    HydVtDecoder *dec = g_vt_slots[idx - 1u].dec;
    g_vt_slots[idx - 1u].in_use = false;
    g_vt_slots[idx - 1u].handle = 0u;
    g_vt_slots[idx - 1u].dec = NULL;
    if (dec != NULL) {
        vt_release_session_locked(dec);
        ps_list_clear(&dec->vps);
        ps_list_clear(&dec->sps);
        ps_list_clear(&dec->pps);
        if (dec->latest_pb != NULL) {
            CVPixelBufferRelease(dec->latest_pb);
            dec->latest_pb = NULL;
        }
        free(dec->avcc_buf);
        dec->avcc_buf = NULL;
        free(dec);
    }
    pthread_mutex_unlock(&g_vt_mu);
}

static bool vt_borrow_latest_pb(
    uint64_t vt_handle,
    CVPixelBufferRef *out_pb,
    uint32_t *out_w,
    uint32_t *out_h,
    int *out_full_range,
    int *out_bt709,
    uint64_t *out_frame_index) {
    pthread_mutex_lock(&g_vt_mu);
    HydVtDecoder *dec = vt_lookup_locked(vt_handle);
    if (dec == NULL || dec->latest_pb == NULL) {
        pthread_mutex_unlock(&g_vt_mu);
        return false;
    }
    *out_pb = CVPixelBufferRetain(dec->latest_pb);
    *out_w = dec->width;
    *out_h = dec->height;
    *out_full_range = dec->full_range;
    *out_bt709 = dec->bt709;
    *out_frame_index = dec->frame_index;
    pthread_mutex_unlock(&g_vt_mu);
    return true;
}

/* ========================================================================= */
/*  Inline MSL shader for zero-copy NV12 -> RGB + D4 orientation             */
/* ========================================================================= */

typedef struct HydYuvUniforms {
    float c0[4]; /* y_off, cy, crv, cgu */
    float c1[4]; /* cgv, cbu, 0, 0 */
    float c2[4]; /* m00, m01, m10, m11 */
    float c3[4]; /* ox, oy, 0, 0 */
} HydYuvUniforms;

static NSString *const HYD_MSL_SOURCE =
    @"#include <metal_stdlib>\n"
    @"using namespace metal;\n"
    @"struct HydYuvUniforms {\n"
    @"    float4 c0;\n"
    @"    float4 c1;\n"
    @"    float4 c2;\n"
    @"    float4 c3;\n"
    @"};\n"
    @"struct VsOut {\n"
    @"    float4 pos [[position]];\n"
    @"    float2 uv;\n"
    @"};\n"
    @"vertex VsOut hyd_vs(uint vid [[vertex_id]],\n"
    @"                    constant HydYuvUniforms &u [[buffer(0)]]) {\n"
    @"    VsOut out;\n"
    @"    float x = float((vid << 1u) & 2u);\n"
    @"    float y = float(vid & 2u);\n"
    @"    out.pos = float4(x * 2.0 - 1.0, 1.0 - y * 2.0, 0.0, 1.0);\n"
    @"    float ru = x * u.c2.x + y * u.c2.y + u.c3.x;\n"
    @"    float rv = x * u.c2.z + y * u.c2.w + u.c3.y;\n"
    @"    out.uv = float2(ru, rv);\n"
    @"    return out;\n"
    @"}\n"
    @"fragment float4 hyd_fs(VsOut in [[stage_in]],\n"
    @"                       texture2d<float> y_tex [[texture(0)]],\n"
    @"                       texture2d<float> uv_tex [[texture(1)]],\n"
    @"                       constant HydYuvUniforms &u [[buffer(0)]]) {\n"
    @"    constexpr sampler samp(coord::normalized,\n"
    @"                           address::clamp_to_edge,\n"
    @"                           min_filter::linear,\n"
    @"                           mag_filter::linear);\n"
    @"    float y = y_tex.sample(samp, in.uv).r * 255.0;\n"
    @"    float2 uvs = uv_tex.sample(samp, in.uv).rg;\n"
    @"    float cb = uvs.x * 255.0 - 128.0;\n"
    @"    float cr = uvs.y * 255.0 - 128.0;\n"
    @"    float yy = (y - u.c0.x) * u.c0.y;\n"
    @"    float inv = 1.0 / (256.0 * 255.0);\n"
    @"    float r = clamp((yy + u.c0.z * cr) * inv, 0.0, 1.0);\n"
    @"    float g = clamp((yy - u.c0.w * cb - u.c1.x * cr) * inv, 0.0, 1.0);\n"
    @"    float b = clamp((yy + u.c1.y * cb) * inv, 0.0, 1.0);\n"
    @"    return float4(r, g, b, 1.0);\n"
    @"}\n";

/* ========================================================================= */
/*  macOS virtual keycode / modifier / mouse translation                     */
/* ========================================================================= */

static uint32_t hyd_macos_vk_to_scancode(unsigned short vk) {
    switch (vk) {
        case 0x00u: return 4u;   /* A */
        case 0x0Bu: return 5u;   /* B */
        case 0x08u: return 6u;   /* C */
        case 0x02u: return 7u;   /* D */
        case 0x0Eu: return 8u;   /* E */
        case 0x03u: return 9u;   /* F */
        case 0x05u: return 10u;  /* G */
        case 0x04u: return 11u;  /* H */
        case 0x22u: return 12u;  /* I */
        case 0x26u: return 13u;  /* J */
        case 0x28u: return 14u;  /* K */
        case 0x25u: return 15u;  /* L */
        case 0x2Eu: return 16u;  /* M */
        case 0x2Du: return 17u;  /* N */
        case 0x1Fu: return 18u;  /* O */
        case 0x23u: return 19u;  /* P */
        case 0x0Cu: return 20u;  /* Q */
        case 0x0Fu: return 21u;  /* R */
        case 0x01u: return 22u;  /* S */
        case 0x11u: return 23u;  /* T */
        case 0x20u: return 24u;  /* U */
        case 0x09u: return 25u;  /* V */
        case 0x0Du: return 26u;  /* W */
        case 0x07u: return 27u;  /* X */
        case 0x10u: return 28u;  /* Y */
        case 0x06u: return 29u;  /* Z */
        case 0x12u: return 30u;  /* 1 */
        case 0x13u: return 31u;  /* 2 */
        case 0x14u: return 32u;  /* 3 */
        case 0x15u: return 33u;  /* 4 */
        case 0x17u: return 34u;  /* 5 */
        case 0x16u: return 35u;  /* 6 */
        case 0x1Au: return 36u;  /* 7 */
        case 0x1Cu: return 37u;  /* 8 */
        case 0x19u: return 38u;  /* 9 */
        case 0x1Du: return 39u;  /* 0 */
        case 0x24u: return 40u;  /* Return */
        case 0x35u: return 41u;  /* Escape */
        case 0x33u: return 42u;  /* Backspace */
        case 0x30u: return 43u;  /* Tab */
        case 0x31u: return 44u;  /* Space */
        case 0x1Bu: return 45u;  /* Minus */
        case 0x18u: return 46u;  /* Equals */
        case 0x21u: return 47u;  /* LeftBracket */
        case 0x1Eu: return 48u;  /* RightBracket */
        case 0x2Au: return 49u;  /* Backslash */
        case 0x29u: return 51u;  /* Semicolon */
        case 0x27u: return 52u;  /* Quote */
        case 0x32u: return 53u;  /* Grave */
        case 0x2Bu: return 54u;  /* Comma */
        case 0x2Fu: return 55u;  /* Period */
        case 0x2Cu: return 56u;  /* Slash */
        case 0x39u: return 57u;  /* CapsLock */
        case 0x7Au: return 58u;  /* F1 */
        case 0x78u: return 59u;  /* F2 */
        case 0x63u: return 60u;  /* F3 */
        case 0x76u: return 61u;  /* F4 */
        case 0x60u: return 62u;  /* F5 */
        case 0x61u: return 63u;  /* F6 */
        case 0x62u: return 64u;  /* F7 */
        case 0x64u: return 65u;  /* F8 */
        case 0x65u: return 66u;  /* F9 */
        case 0x6Du: return 67u;  /* F10 */
        case 0x67u: return 68u;  /* F11 */
        case 0x6Fu: return 69u;  /* F12 */
        case 0x73u: return 74u;  /* Home */
        case 0x74u: return 75u;  /* PageUp */
        case 0x75u: return 76u;  /* Delete (Forward) */
        case 0x77u: return 77u;  /* End */
        case 0x79u: return 78u;  /* PageDown */
        case 0x7Cu: return 79u;  /* Right */
        case 0x7Bu: return 80u;  /* Left */
        case 0x7Du: return 81u;  /* Down */
        case 0x7Eu: return 82u;  /* Up */
        case 0x47u: return 83u;  /* NumLock / KeypadClear */
        case 0x4Bu: return 84u;  /* KpDivide */
        case 0x43u: return 85u;  /* KpMultiply */
        case 0x4Eu: return 86u;  /* KpMinus */
        case 0x45u: return 87u;  /* KpPlus */
        case 0x4Cu: return 88u;  /* KpEnter */
        case 0x53u: return 89u;  /* Kp1 */
        case 0x54u: return 90u;  /* Kp2 */
        case 0x55u: return 91u;  /* Kp3 */
        case 0x56u: return 92u;  /* Kp4 */
        case 0x57u: return 93u;  /* Kp5 */
        case 0x58u: return 94u;  /* Kp6 */
        case 0x59u: return 95u;  /* Kp7 */
        case 0x5Bu: return 96u;  /* Kp8 */
        case 0x5Cu: return 97u;  /* Kp9 */
        case 0x52u: return 98u;  /* Kp0 */
        case 0x41u: return 99u;  /* KpPeriod */
        case 0x51u: return 103u; /* KpEquals */
        case 0x3Bu: return 224u; /* LCtrl */
        case 0x38u: return 225u; /* LShift */
        case 0x3Au: return 226u; /* LAlt */
        case 0x37u: return 227u; /* LSuper (Left Cmd) */
        case 0x3Eu: return 228u; /* RCtrl */
        case 0x3Cu: return 229u; /* RShift */
        case 0x3Du: return 230u; /* RAlt */
        case 0x36u: return 231u; /* RSuper (Right Cmd) */
        default:    return 0u;
    }
}

static uint32_t hyd_macos_translate_mods(NSEventModifierFlags flags) {
    uint32_t raw = (uint32_t)flags;
    uint32_t out = 0u;

    if ((flags & NSEventModifierFlagShift) != 0u) {
        bool ls = (raw & HYD_NX_DEVICELSHIFTKEYMASK) != 0u;
        bool rs = (raw & HYD_NX_DEVICERSHIFTKEYMASK) != 0u;
        if (ls) out |= HYD_HOST_MOD_LSHIFT;
        if (rs) out |= HYD_HOST_MOD_RSHIFT;
        if (!ls && !rs) out |= HYD_HOST_MOD_LSHIFT;
    }
    if ((flags & NSEventModifierFlagControl) != 0u) {
        bool lc = (raw & HYD_NX_DEVICELCTLKEYMASK) != 0u;
        bool rc = (raw & HYD_NX_DEVICERCTLKEYMASK) != 0u;
        if (lc) out |= HYD_HOST_MOD_LCTRL;
        if (rc) out |= HYD_HOST_MOD_RCTRL;
        if (!lc && !rc) out |= HYD_HOST_MOD_LCTRL;
    }
    if ((flags & NSEventModifierFlagOption) != 0u) {
        bool la = (raw & HYD_NX_DEVICELALTKEYMASK) != 0u;
        bool ra = (raw & HYD_NX_DEVICERALTKEYMASK) != 0u;
        if (la) out |= HYD_HOST_MOD_LALT;
        if (ra) out |= HYD_HOST_MOD_RALT;
        if (!la && !ra) out |= HYD_HOST_MOD_LALT;
    }
    if ((flags & NSEventModifierFlagCommand) != 0u) {
        bool lg = (raw & HYD_NX_DEVICELCMDKEYMASK) != 0u;
        bool rg = (raw & HYD_NX_DEVICERCMDKEYMASK) != 0u;
        if (lg) out |= HYD_HOST_MOD_LSUPER;
        if (rg) out |= HYD_HOST_MOD_RSUPER;
        if (!lg && !rg) out |= HYD_HOST_MOD_LSUPER;
    }
    if ((flags & NSEventModifierFlagCapsLock) != 0u) {
        out |= HYD_HOST_MOD_CAPS;
    }
    return out;
}

static uint32_t hyd_macos_mod_bit_for_scancode(uint32_t scancode) {
    switch (scancode) {
        case 57u:  return HYD_HOST_MOD_CAPS;
        case 224u: return HYD_HOST_MOD_LCTRL;
        case 225u: return HYD_HOST_MOD_LSHIFT;
        case 226u: return HYD_HOST_MOD_LALT;
        case 227u: return HYD_HOST_MOD_LSUPER;
        case 228u: return HYD_HOST_MOD_RCTRL;
        case 229u: return HYD_HOST_MOD_RSHIFT;
        case 230u: return HYD_HOST_MOD_RALT;
        case 231u: return HYD_HOST_MOD_RSUPER;
        default:   return 0u;
    }
}

static uint32_t hyd_macos_key_sym(NSEvent *ev) {
    NSString *s = [ev charactersIgnoringModifiers];
    if (s == nil || [s length] == 0u) {
        return 0u;
    }
    unichar ch = [s characterAtIndex:0u];
    if (ch >= 0xF700u && ch <= 0xF8FFu) {
        return 0u;
    }
    return (uint32_t)ch;
}

static bool hyd_macos_text_is_printable(NSString *chars) {
    if (chars == nil || [chars length] == 0u) {
        return false;
    }
    unichar ch = [chars characterAtIndex:0u];
    if (ch < 0x20u || ch == 0x7Fu) {
        return false;
    }
    if (ch >= 0xF700u && ch <= 0xF8FFu) {
        return false;
    }
    return true;
}

/* ========================================================================= */
/*  Window context, NSView & NSWindowDelegate                                */
/* ========================================================================= */

@class HydMetalView;
@class HydWindowDelegate;

typedef struct HydMacosWinCtx {
    uint64_t handle;
    NSWindow *window;
    HydMetalView *view;
    HydWindowDelegate *delegate;
    CAMetalLayer *metal_layer;
    id<MTLDevice> device;
    id<MTLCommandQueue> cmd_queue;
    id<MTLRenderPipelineState> pipeline;
    CVMetalTextureCacheRef tex_cache;

    uint32_t init_w;
    uint32_t init_h;
    uint32_t orientation;
    uint32_t mouse_buttons;
    uint32_t last_mods;
    NSInteger last_pb_change;
    uint64_t frame_index;

    bool mapped;
    bool relative_mouse;
    bool mouse_hidden;
    bool mouse_disassociated;
    bool minimized;
    bool occluded;

    pthread_mutex_t ev_mu;
    HydEventQueue pending_events;
    HydDropQueue drop_queue;
} HydMacosWinCtx;

typedef struct HydWinSlot {
    bool in_use;
    uint64_t handle;
    HydMacosWinCtx *ctx;
} HydWinSlot;

static pthread_mutex_t g_win_mu = PTHREAD_MUTEX_INITIALIZER;
static HydWinSlot g_win_slots[HYD_MACOS_MAX_SLOTS] = {0};
static uint64_t g_win_next_gen = 1u;
static bool g_app_launched = false;

static void win_enqueue_event(HydMacosWinCtx *ctx, const HydInputEvent *ev) {
    if (ctx == NULL) {
        return;
    }
    pthread_mutex_lock(&ctx->ev_mu);
    (void)event_queue_push(&ctx->pending_events, ev);
    pthread_mutex_unlock(&ctx->ev_mu);
}

static void win_apply_relative_mouse(HydMacosWinCtx *ctx, bool enable) {
    if (ctx == NULL) {
        return;
    }
    if (enable) {
        if (!ctx->mouse_disassociated) {
            (void)CGAssociateMouseAndMouseCursorPosition(false);
            ctx->mouse_disassociated = true;
        }
        if (!ctx->mouse_hidden) {
            [NSCursor hide];
            ctx->mouse_hidden = true;
        }
    } else {
        if (ctx->mouse_hidden) {
            [NSCursor unhide];
            ctx->mouse_hidden = false;
        }
        if (ctx->mouse_disassociated) {
            (void)CGAssociateMouseAndMouseCursorPosition(true);
            ctx->mouse_disassociated = false;
        }
    }
}

static void win_sync_drawable_size(HydMetalView *view);

@interface HydMetalView : NSView <NSDraggingDestination> {
    HydMacosWinCtx *_ctx;
}
@property (nonatomic, assign) HydMacosWinCtx *ctx;
@end

@implementation HydMetalView
@synthesize ctx = _ctx;

- (CALayer *)makeBackingLayer {
    return [CAMetalLayer layer];
}

- (BOOL)wantsUpdateLayer {
    return YES;
}

- (BOOL)acceptsFirstResponder {
    return YES;
}

- (BOOL)isOpaque {
    return YES;
}

- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self != nil) {
        [self setWantsLayer:YES];
        [self setLayerContentsRedrawPolicy:NSViewLayerContentsRedrawDuringViewResize];
        [self registerForDraggedTypes:@[NSPasteboardTypeFileURL]];
    }
    return self;
}

- (void)viewDidChangeBackingProperties {
    [super viewDidChangeBackingProperties];
    win_sync_drawable_size(self);
}

- (void)setFrameSize:(NSSize)newSize {
    [super setFrameSize:newSize];
    win_sync_drawable_size(self);
}

- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)sender {
    (void)sender;
    return NSDragOperationCopy;
}

- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender {
    HydMacosWinCtx *ctx = _ctx;
    if (ctx == NULL) {
        return NO;
    }
    NSPasteboard *pb = [sender draggingPasteboard];
    NSArray *urls = [pb readObjectsForClasses:@[[NSURL class]]
                                      options:@{NSPasteboardURLReadingFileURLsOnlyKey : @YES}];
    if (urls == nil || [urls count] == 0u) {
        return NO;
    }

    NSPoint pt = [sender draggingLocation];
    NSRect bounds = [self bounds];
    int32_t dx = clamp_i32_double((double)pt.x);
    int32_t dy = clamp_i32_double((double)(bounds.size.height - pt.y));
    BOOL accepted = NO;

    for (id obj in urls) {
        if (![obj isKindOfClass:[NSURL class]]) {
            continue;
        }
        NSURL *url = (NSURL *)obj;
        if (![url isFileURL]) {
            continue;
        }
        NSString *path = [url path];
        if (path == nil || [path length] == 0u) {
            continue;
        }
        const char *utf8 = [path UTF8String];
        if (utf8 == NULL) {
            continue;
        }
        size_t plen = strlen(utf8);
        pthread_mutex_lock(&ctx->ev_mu);
        bool pushed = drop_queue_push(&ctx->drop_queue, (const uint8_t *)utf8, plen);
        if (pushed) {
            HydInputEvent ev;
            memset(&ev, 0, sizeof(ev));
            ev.kind = HYD_EV_DROP_FILE;
            ev.x = dx;
            ev.y = dy;
            (void)event_queue_push(&ctx->pending_events, &ev);
            accepted = YES;
        }
        pthread_mutex_unlock(&ctx->ev_mu);
    }
    return accepted;
}
@end

static void win_sync_drawable_size(HydMetalView *view) {
    if (view == nil) {
        return;
    }
    CALayer *layer = [view layer];
    if (layer == nil || ![layer isKindOfClass:[CAMetalLayer class]]) {
        return;
    }
    CAMetalLayer *ml = (CAMetalLayer *)layer;
    NSWindow *win = [view window];
    if (win != nil) {
        CGFloat scale = [win backingScaleFactor];
        if (scale >= 1.0) {
            [ml setContentsScale:scale];
        }
    }
    NSSize px = [view convertSizeToBacking:[view bounds].size];
    CGFloat w = (px.width >= 1.0) ? floor(px.width + 0.5) : 1.0;
    CGFloat h = (px.height >= 1.0) ? floor(px.height + 0.5) : 1.0;
    CGSize cur = [ml drawableSize];
    if (cur.width != w || cur.height != h) {
        [ml setDrawableSize:CGSizeMake(w, h)];
    }
}

@interface HydWindowDelegate : NSObject <NSWindowDelegate> {
    HydMacosWinCtx *_ctx;
}
@property (nonatomic, assign) HydMacosWinCtx *ctx;
@end

@implementation HydWindowDelegate
@synthesize ctx = _ctx;

- (BOOL)windowShouldClose:(NSWindow *)sender {
    (void)sender;
    HydMacosWinCtx *ctx = _ctx;
    if (ctx != NULL) {
        HydInputEvent ev;
        memset(&ev, 0, sizeof(ev));
        ev.kind = HYD_EV_QUIT;
        win_enqueue_event(ctx, &ev);
    }
    return NO;
}

- (void)windowDidResize:(NSNotification *)notification {
    (void)notification;
    HydMacosWinCtx *ctx = _ctx;
    if (ctx == NULL || ctx->view == nil) {
        return;
    }
    win_sync_drawable_size(ctx->view);
    if (!ctx->mapped) {
        return;
    }
    NSRect bounds = [ctx->view bounds];
    HydInputEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = HYD_EV_RESIZE;
    ev.x = clamp_i32_double((double)bounds.size.width);
    ev.y = clamp_i32_double((double)bounds.size.height);
    win_enqueue_event(ctx, &ev);
}

- (void)windowDidBecomeKey:(NSNotification *)notification {
    (void)notification;
    HydMacosWinCtx *ctx = _ctx;
    if (ctx == NULL) {
        return;
    }
    if (ctx->relative_mouse) {
        win_apply_relative_mouse(ctx, true);
    }
    if (!ctx->mapped) {
        return;
    }
    HydInputEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = HYD_EV_FOCUS_IN;
    win_enqueue_event(ctx, &ev);
}

- (void)windowDidResignKey:(NSNotification *)notification {
    (void)notification;
    HydMacosWinCtx *ctx = _ctx;
    if (ctx == NULL) {
        return;
    }
    if (ctx->relative_mouse) {
        win_apply_relative_mouse(ctx, false);
    }
    if (!ctx->mapped) {
        return;
    }
    HydInputEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = HYD_EV_FOCUS_OUT;
    win_enqueue_event(ctx, &ev);
}

- (void)windowDidMiniaturize:(NSNotification *)notification {
    (void)notification;
    HydMacosWinCtx *ctx = _ctx;
    if (ctx != NULL) {
        ctx->minimized = true;
    }
}

- (void)windowDidDeminiaturize:(NSNotification *)notification {
    (void)notification;
    HydMacosWinCtx *ctx = _ctx;
    if (ctx != NULL) {
        ctx->minimized = false;
    }
}

- (void)windowDidChangeOcclusionState:(NSNotification *)notification {
    (void)notification;
    HydMacosWinCtx *ctx = _ctx;
    if (ctx != NULL && ctx->window != nil) {
        ctx->occluded = (([ctx->window occlusionState] & NSWindowOcclusionStateVisible) == 0u);
    }
}
@end

static void ensure_app_initialized_locked(void) {
    if (g_app_launched) {
        return;
    }
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        NSMenu *main_menu = [[NSMenu alloc] init];
        NSMenuItem *app_item = [[NSMenuItem alloc] init];
        NSMenu *app_menu = [[NSMenu alloc] initWithTitle:@"Hydraulics"];
        [app_item setSubmenu:app_menu];
        [main_menu addItem:app_item];
        [app setMainMenu:main_menu];
        [app_menu release];
        [app_item release];
        [main_menu release];
        [app finishLaunching];
        g_app_launched = true;
    }
}

static void win_activate_app_and_window(NSWindow *window) {
    if ([window isMiniaturized]) {
        [window deminiaturize:nil];
    }
    [window makeKeyAndOrderFront:nil];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    [NSApp activateIgnoringOtherApps:YES];
#pragma clang diagnostic pop
}

static HydMacosWinCtx *win_lookup_locked(uint64_t handle) {
    if (handle == 0u) {
        return NULL;
    }
    uint64_t idx = (handle & 0xFFu);
    if (idx == 0u || idx > HYD_MACOS_MAX_SLOTS) {
        return NULL;
    }
    HydWinSlot *slot = &g_win_slots[idx - 1u];
    if (!slot->in_use || slot->handle != handle || slot->ctx == NULL) {
        return NULL;
    }
    return slot->ctx;
}

static void win_destroy_ctx(HydMacosWinCtx *ctx) {
    if (ctx == NULL) {
        return;
    }
    @autoreleasepool {
        win_apply_relative_mouse(ctx, false);
        if (ctx->view != nil) {
            [ctx->view unregisterDraggedTypes];
            [ctx->view setCtx:NULL];
        }
        if (ctx->delegate != nil) {
            [ctx->delegate setCtx:NULL];
        }
        if (ctx->window != nil) {
            [ctx->window setDelegate:nil];
            [ctx->window orderOut:nil];
            [ctx->window close];
            [ctx->window release];
            ctx->window = nil;
        }
        if (ctx->delegate != nil) {
            [ctx->delegate release];
            ctx->delegate = nil;
        }
        if (ctx->view != nil) {
            [ctx->view release];
            ctx->view = nil;
        }
        ctx->metal_layer = nil;
        if (ctx->tex_cache != NULL) {
            CFRelease(ctx->tex_cache);
            ctx->tex_cache = NULL;
        }
        if (ctx->pipeline != nil) {
            [ctx->pipeline release];
            ctx->pipeline = nil;
        }
        if (ctx->cmd_queue != nil) {
            [ctx->cmd_queue release];
            ctx->cmd_queue = nil;
        }
        if (ctx->device != nil) {
            [ctx->device release];
            ctx->device = nil;
        }
    }
    (void)pthread_mutex_destroy(&ctx->ev_mu);
    free(ctx);
}

static bool win_init_metal(HydMacosWinCtx *ctx) {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (dev == nil) {
        return false;
    }
    id<MTLCommandQueue> queue = [dev newCommandQueue];
    if (queue == nil) {
        [dev release];
        return false;
    }
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:HYD_MSL_SOURCE options:nil error:&err];
    if (lib == nil) {
        [queue release];
        [dev release];
        return false;
    }
    id<MTLFunction> vs_fn = [lib newFunctionWithName:@"hyd_vs"];
    id<MTLFunction> fs_fn = [lib newFunctionWithName:@"hyd_fs"];
    if (vs_fn == nil || fs_fn == nil) {
        if (vs_fn != nil) [vs_fn release];
        if (fs_fn != nil) [fs_fn release];
        [lib release];
        [queue release];
        [dev release];
        return false;
    }
    MTLRenderPipelineDescriptor *desc = [[MTLRenderPipelineDescriptor alloc] init];
    [desc setVertexFunction:vs_fn];
    [desc setFragmentFunction:fs_fn];
    [[desc colorAttachments][0] setPixelFormat:MTLPixelFormatBGRA8Unorm];
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:desc error:&err];
    [desc release];
    [vs_fn release];
    [fs_fn release];
    [lib release];
    if (pso == nil) {
        [queue release];
        [dev release];
        return false;
    }

    CVMetalTextureCacheRef cache = NULL;
    CVReturn crc = CVMetalTextureCacheCreate(kCFAllocatorDefault, NULL, dev, NULL, &cache);
    if (crc != kCVReturnSuccess || cache == NULL) {
        if (cache != NULL) {
            CFRelease(cache);
        }
        [pso release];
        [queue release];
        [dev release];
        return false;
    }

    ctx->device = dev;
    ctx->cmd_queue = queue;
    ctx->pipeline = pso;
    ctx->tex_cache = cache;
    return true;
}

static uint64_t win_create_common(
    const char *title,
    uint32_t width,
    uint32_t height,
    uint32_t borderless,
    bool map_now,
    uint32_t *out_present_backend) {
    if (out_present_backend != NULL) {
        *out_present_backend = HYD_PRESENT_NONE;
    }
    if (![NSThread isMainThread]) {
        return 0u;
    }

    pthread_mutex_lock(&g_win_mu);
    ensure_app_initialized_locked();
    int32_t slot_idx = -1;
    for (uint32_t i = 0u; i < HYD_MACOS_MAX_SLOTS; i++) {
        if (!g_win_slots[i].in_use) {
            slot_idx = (int32_t)i;
            break;
        }
    }
    if (slot_idx < 0) {
        pthread_mutex_unlock(&g_win_mu);
        return 0u;
    }
    uint64_t gen = g_win_next_gen++;
    if (g_win_next_gen == 0u || (g_win_next_gen & (UINT64_C(0xFF) << 56u)) != 0u) {
        g_win_next_gen = 1u;
    }
    uint64_t handle = (gen << 8u) | (uint64_t)((uint32_t)slot_idx + 1u);
    g_win_slots[slot_idx].in_use = true;
    g_win_slots[slot_idx].handle = handle;
    g_win_slots[slot_idx].ctx = NULL;
    pthread_mutex_unlock(&g_win_mu);

    HydMacosWinCtx *ctx = (HydMacosWinCtx *)calloc(1u, sizeof(HydMacosWinCtx));
    if (ctx == NULL) {
        pthread_mutex_lock(&g_win_mu);
        if (g_win_slots[slot_idx].handle == handle) {
            g_win_slots[slot_idx].ctx = NULL;
            g_win_slots[slot_idx].handle = 0u;
            g_win_slots[slot_idx].in_use = false;
        }
        pthread_mutex_unlock(&g_win_mu);
        return 0u;
    }
    if (pthread_mutex_init(&ctx->ev_mu, NULL) != 0) {
        free(ctx);
        pthread_mutex_lock(&g_win_mu);
        if (g_win_slots[slot_idx].handle == handle) {
            g_win_slots[slot_idx].ctx = NULL;
            g_win_slots[slot_idx].handle = 0u;
            g_win_slots[slot_idx].in_use = false;
        }
        pthread_mutex_unlock(&g_win_mu);
        return 0u;
    }
    ctx->handle = handle;
    ctx->init_w = width;
    ctx->init_h = height;

    bool ok = false;
    @autoreleasepool {
        if (win_init_metal(ctx)) {
            NSWindowStyleMask style = (borderless != 0u)
                ? (NSWindowStyleMaskBorderless | NSWindowStyleMaskResizable | NSWindowStyleMaskMiniaturizable)
                : (NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                   NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable);
            NSRect rect = NSMakeRect(0.0, 0.0, (CGFloat)width, (CGFloat)height);
            NSWindow *win = [[NSWindow alloc] initWithContentRect:rect
                                                        styleMask:style
                                                          backing:NSBackingStoreBuffered
                                                            defer:NO];
            if (win != nil) {
                [win setReleasedWhenClosed:NO];
                [win setOpaque:YES];
                [win setBackgroundColor:[NSColor blackColor]];
                [win setCollectionBehavior:NSWindowCollectionBehaviorFullScreenPrimary];
                [win setAcceptsMouseMovedEvents:YES];
                [win center];

                NSString *ns_title = (title != NULL)
                    ? [NSString stringWithUTF8String:title]
                    : @"hydraulics";
                [win setTitle:(ns_title != nil) ? ns_title : @"hydraulics"];

                HydMetalView *view = [[HydMetalView alloc] initWithFrame:rect];
                [view setCtx:ctx];
                CALayer *layer = [view layer];
                if (layer != nil && [layer isKindOfClass:[CAMetalLayer class]]) {
                    CAMetalLayer *ml = (CAMetalLayer *)layer;
                    [ml setDevice:ctx->device];
                    [ml setPixelFormat:MTLPixelFormatBGRA8Unorm];
                    [ml setFramebufferOnly:YES];
                    [ml setDisplaySyncEnabled:NO];
                    [ml setMaximumDrawableCount:3u];
                    [ml setOpaque:YES];
                    ctx->metal_layer = ml;
                }
                [win setContentView:view];
                win_sync_drawable_size(view);

                HydWindowDelegate *del = [[HydWindowDelegate alloc] init];
                [del setCtx:ctx];
                [win setDelegate:del];

                ctx->window = win;
                ctx->view = view;
                ctx->delegate = del;
                ctx->last_pb_change = [hyd_macos_active_pasteboard() changeCount];
                ctx->mapped = map_now;

                if (ctx->metal_layer != nil) {
                    if (map_now) {
                        win_activate_app_and_window(win);
                        [win makeFirstResponder:view];
                    }
                    ok = true;
                }
            }
        }
    }

    if (!ok) {
        win_destroy_ctx(ctx);
        pthread_mutex_lock(&g_win_mu);
        if (g_win_slots[slot_idx].handle == handle) {
            g_win_slots[slot_idx].ctx = NULL;
            g_win_slots[slot_idx].handle = 0u;
            g_win_slots[slot_idx].in_use = false;
        }
        pthread_mutex_unlock(&g_win_mu);
        return 0u;
    }

    pthread_mutex_lock(&g_win_mu);
    g_win_slots[slot_idx].ctx = ctx;
    pthread_mutex_unlock(&g_win_mu);

    if (out_present_backend != NULL) {
        *out_present_backend = HYD_PRESENT_MACOS_METAL;
    }
    return handle;
}

uint64_t hyd_macos_win_prepare_sized(
    uint32_t width,
    uint32_t height,
    uint32_t borderless,
    uint32_t *out_present_backend) {
    if (out_present_backend != NULL) {
        *out_present_backend = HYD_PRESENT_NONE;
    }
    if (![NSThread isMainThread]) {
        return 0u;
    }
    uint32_t w = (width > 0u && width <= HYD_MACOS_MAX_DIM) ? width : 480u;
    uint32_t h = (height > 0u && height <= HYD_MACOS_MAX_DIM) ? height : 854u;
    return win_create_common("hydraulics", w, h, borderless, false, out_present_backend);
}

uint64_t hyd_macos_win_open_ex(
    const char *title,
    uint32_t width,
    uint32_t height,
    uint32_t borderless,
    uint32_t *out_present_backend) {
    if (out_present_backend != NULL) {
        *out_present_backend = HYD_PRESENT_NONE;
    }
    if (![NSThread isMainThread]) {
        return 0u;
    }
    if (title == NULL || width == 0u || height == 0u ||
        width > HYD_MACOS_MAX_DIM || height > HYD_MACOS_MAX_DIM) {
        return 0u;
    }
    return win_create_common(title, width, height, borderless, true, out_present_backend);
}

int32_t hyd_macos_win_map(
    uint64_t handle,
    const char *title,
    uint32_t width,
    uint32_t height) {
    if (![NSThread isMainThread]) {
        return HYD_METAL_ERR_WRONG_THREAD;
    }
    if (title == NULL || width == 0u || height == 0u ||
        width > HYD_MACOS_MAX_DIM || height > HYD_MACOS_MAX_DIM) {
        return -2;
    }
    pthread_mutex_lock(&g_win_mu);
    HydMacosWinCtx *ctx = win_lookup_locked(handle);
    pthread_mutex_unlock(&g_win_mu);
    if (ctx == NULL || ctx->window == nil) {
        return -1;
    }
    if (ctx->mapped) {
        return -2;
    }
    @autoreleasepool {
        NSString *ns_title = [NSString stringWithUTF8String:title];
        if (ns_title == nil) {
            return -2;
        }
        [ctx->window setTitle:ns_title];
        if (ctx->init_w != width || ctx->init_h != height) {
            [ctx->window setContentSize:NSMakeSize((CGFloat)width, (CGFloat)height)];
            [ctx->window center];
            ctx->init_w = width;
            ctx->init_h = height;
        }
        win_sync_drawable_size(ctx->view);
        ctx->mapped = true;
        win_activate_app_and_window(ctx->window);
        [ctx->window makeFirstResponder:ctx->view];
    }
    return 0;
}

int32_t hyd_macos_win_present_vt_frame(
    uint64_t win_handle,
    uint64_t vt_handle,
    HydFrameMetrics *out_metrics) {
    if (out_metrics != NULL) {
        memset(out_metrics, 0, sizeof(*out_metrics));
    }
    if (![NSThread isMainThread]) {
        return HYD_METAL_ERR_WRONG_THREAD;
    }
    if (vt_handle == 0u) {
        return -2;
    }

    pthread_mutex_lock(&g_win_mu);
    HydMacosWinCtx *ctx = win_lookup_locked(win_handle);
    pthread_mutex_unlock(&g_win_mu);
    if (ctx == NULL || ctx->metal_layer == nil || ctx->tex_cache == NULL) {
        return -1;
    }

    CVPixelBufferRef pb = NULL;
    uint32_t w = 0u, h = 0u;
    int full_range = 0, bt709 = 0;
    uint64_t frame_index = 0u;
    if (!vt_borrow_latest_pb(vt_handle, &pb, &w, &h, &full_range, &bt709, &frame_index)) {
        return -2;
    }

    OSType pfmt = CVPixelBufferGetPixelFormatType(pb);
    if (w == 0u || h == 0u || w > HYD_MACOS_MAX_DIM || h > HYD_MACOS_MAX_DIM ||
        (pfmt != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
         pfmt != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) ||
        CVPixelBufferGetPlaneCount(pb) < 2u) {
        CVPixelBufferRelease(pb);
        return -2;
    }

    uint64_t start_us = monotonic_us();
    int32_t rc = 0;
    @autoreleasepool {
        win_sync_drawable_size(ctx->view);
        id<CAMetalDrawable> drawable = [ctx->metal_layer nextDrawable];
        if (drawable == nil) {
            CVPixelBufferRelease(pb);
            return HYD_METAL_PRESENT_SKIPPED;
        }

        CVMetalTextureCacheFlush(ctx->tex_cache, 0u);
        size_t uv_w = (size_t)((w + 1u) >> 1u);
        size_t uv_h = (size_t)((h + 1u) >> 1u);
        CVMetalTextureRef y_ref = NULL;
        CVMetalTextureRef uv_ref = NULL;
        CVReturn crc0 = CVMetalTextureCacheCreateTextureFromImage(
            kCFAllocatorDefault, ctx->tex_cache, pb, NULL,
            MTLPixelFormatR8Unorm, (size_t)w, (size_t)h, 0u, &y_ref);
        CVReturn crc1 = CVMetalTextureCacheCreateTextureFromImage(
            kCFAllocatorDefault, ctx->tex_cache, pb, NULL,
            MTLPixelFormatRG8Unorm, uv_w, uv_h, 1u, &uv_ref);

        if (crc0 != kCVReturnSuccess || crc1 != kCVReturnSuccess || y_ref == NULL || uv_ref == NULL) {
            if (y_ref != NULL) CFRelease(y_ref);
            if (uv_ref != NULL) CFRelease(uv_ref);
            CVPixelBufferRelease(pb);
            return -3;
        }

        id<MTLTexture> y_tex = CVMetalTextureGetTexture(y_ref);
        id<MTLTexture> uv_tex = CVMetalTextureGetTexture(uv_ref);
        id<MTLTexture> dst_tex = [drawable texture];
        id<MTLCommandBuffer> cmd = [ctx->cmd_queue commandBuffer];
        if (y_tex == nil || uv_tex == nil || dst_tex == nil || cmd == nil) {
            CFRelease(y_ref);
            CFRelease(uv_ref);
            CVPixelBufferRelease(pb);
            return -4;
        }

        uint32_t orient = ctx->orientation;
        bool is_swap = (orient & 1u) != 0u;
        uint32_t disp_w = is_swap ? h : w;
        uint32_t disp_h = is_swap ? w : h;
        uint32_t out_w = (uint32_t)[dst_tex width];
        uint32_t out_h = (uint32_t)[dst_tex height];

        uint32_t rw = out_w;
        uint32_t rh = out_h;
        double fx = 0.0;
        double fy = 0.0;
        if (out_w > 0u && out_h > 0u && disp_w > 0u && disp_h > 0u) {
            uint64_t lhs = (uint64_t)out_w * (uint64_t)disp_h;
            uint64_t rhs = (uint64_t)out_h * (uint64_t)disp_w;
            if (lhs > rhs) {
                uint64_t w64 = rhs / (uint64_t)disp_h;
                rw = (w64 >= 1u) ? (uint32_t)w64 : 1u;
                rh = out_h;
            } else {
                rw = out_w;
                uint64_t h64 = lhs / (uint64_t)disp_w;
                rh = (h64 >= 1u) ? (uint32_t)h64 : 1u;
            }
            fx = (double)(((int64_t)out_w - (int64_t)rw) / 2);
            fy = (double)(((int64_t)out_h - (int64_t)rh) / 2);
        }

        int32_t y_off_i = 0, cy_i = 0, crv_i = 0, cgu_i = 0, cgv_i = 0, cbu_i = 0;
        hyd_yuv_coeffs(full_range, bt709, &y_off_i, &cy_i, &crv_i, &cgu_i, &cgv_i, &cbu_i);
        float m00 = 1.0f, m01 = 0.0f, m10 = 0.0f, m11 = 1.0f, ox = 0.0f, oy = 0.0f;
        hyd_d4_params(orient, &m00, &m01, &m10, &m11, &ox, &oy);

        HydYuvUniforms uniforms;
        uniforms.c0[0] = (float)y_off_i;
        uniforms.c0[1] = (float)cy_i;
        uniforms.c0[2] = (float)crv_i;
        uniforms.c0[3] = (float)cgu_i;
        uniforms.c1[0] = (float)cgv_i;
        uniforms.c1[1] = (float)cbu_i;
        uniforms.c1[2] = 0.0f;
        uniforms.c1[3] = 0.0f;
        uniforms.c2[0] = m00;
        uniforms.c2[1] = m01;
        uniforms.c2[2] = m10;
        uniforms.c2[3] = m11;
        uniforms.c3[0] = ox;
        uniforms.c3[1] = oy;
        uniforms.c3[2] = 0.0f;
        uniforms.c3[3] = 0.0f;

        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        MTLRenderPassColorAttachmentDescriptor *att = [rpd colorAttachments][0];
        [att setTexture:dst_tex];
        [att setLoadAction:MTLLoadActionClear];
        [att setClearColor:MTLClearColorMake(0.0, 0.0, 0.0, 1.0)];
        [att setStoreAction:MTLStoreActionStore];

        id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rpd];
        if (enc == nil) {
            CFRelease(y_ref);
            CFRelease(uv_ref);
            CVPixelBufferRelease(pb);
            return -5;
        }
        [enc setCullMode:MTLCullModeNone];
        [enc setRenderPipelineState:ctx->pipeline];
        MTLViewport vp;
        vp.originX = fx;
        vp.originY = fy;
        vp.width = (double)rw;
        vp.height = (double)rh;
        vp.znear = 0.0;
        vp.zfar = 1.0;
        [enc setViewport:vp];
        [enc setVertexBytes:&uniforms length:sizeof(uniforms) atIndex:0u];
        [enc setFragmentBytes:&uniforms length:sizeof(uniforms) atIndex:0u];
        [enc setFragmentTexture:y_tex atIndex:0u];
        [enc setFragmentTexture:uv_tex atIndex:1u];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0u vertexCount:3u];
        [enc endEncoding];

        [cmd addCompletedHandler:^(id<MTLCommandBuffer> completed_cb) {
            (void)completed_cb;
            CFRelease(y_ref);
            CFRelease(uv_ref);
            CVPixelBufferRelease(pb);
        }];
        [cmd presentDrawable:drawable];
        [cmd commit];

        CVMetalTextureCacheFlush(ctx->tex_cache, 0u);
    }

    uint64_t end_us = monotonic_us();
    ctx->frame_index++;
    if (out_metrics != NULL) {
        out_metrics->width = w;
        out_metrics->height = h;
        out_metrics->dec_backend = HYD_DEC_VIDEOTOOLBOX;
        out_metrics->present_backend = HYD_PRESENT_MACOS_METAL;
        out_metrics->decode_us = 0u;
        out_metrics->upload_present_us = (end_us >= start_us) ? (end_us - start_us) : 0u;
        out_metrics->frame_index = (frame_index != 0u) ? frame_index : ctx->frame_index;
    }
    return rc;
}

int32_t hyd_macos_win_set_icon_rgba(
    uint64_t handle,
    const uint8_t *rgba,
    uint32_t width,
    uint32_t height) {
    if (![NSThread isMainThread]) {
        return HYD_METAL_ERR_WRONG_THREAD;
    }
    if (rgba == NULL || width == 0u || height == 0u ||
        width > HYD_MACOS_MAX_DIM || height > HYD_MACOS_MAX_DIM) {
        return -2;
    }
    uint64_t pitch64 = (uint64_t)width * 4u;
    uint64_t bytes64 = pitch64 * (uint64_t)height;
    if (bytes64 == 0u || bytes64 > (uint64_t)SIZE_MAX) {
        return -2;
    }

    pthread_mutex_lock(&g_win_mu);
    HydMacosWinCtx *ctx = win_lookup_locked(handle);
    pthread_mutex_unlock(&g_win_mu);
    if (ctx == NULL) {
        return -1;
    }

    int32_t rc = -3;
    @autoreleasepool {
        NSData *data = [NSData dataWithBytes:rgba length:(NSUInteger)bytes64];
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGDataProviderRef prov = (data != nil) ? CGDataProviderCreateWithCFData((CFDataRef)data) : NULL;
        CGImageRef cg = NULL;
        if (cs != NULL && prov != NULL) {
            cg = CGImageCreate(
                (size_t)width, (size_t)height, 8u, 32u, (size_t)pitch64, cs,
                (CGBitmapInfo)kCGBitmapByteOrderDefault | (CGBitmapInfo)kCGImageAlphaLast,
                prov, NULL, false, kCGRenderingIntentDefault);
        }
        if (cg != NULL) {
            NSImage *img = [[NSImage alloc] initWithCGImage:cg size:NSMakeSize((CGFloat)width, (CGFloat)height)];
            if (img != nil) {
                [NSApp setApplicationIconImage:img];
                [img release];
                rc = 0;
            }
            CGImageRelease(cg);
        }
        if (prov != NULL) CGDataProviderRelease(prov);
        if (cs != NULL) CGColorSpaceRelease(cs);
    }
    return rc;
}

static bool point_in_content_view(HydMetalView *view, NSPoint win_pt, NSPoint *out_local, NSSize *out_size) {
    NSPoint local = [view convertPoint:win_pt fromView:nil];
    NSRect bounds = [view bounds];
    *out_local = local;
    *out_size = bounds.size;
    return NSPointInRect(local, bounds);
}

static void emit_or_enqueue(
    HydMacosWinCtx *ctx,
    HydInputEvent *out_events,
    uint32_t cap,
    uint32_t *count,
    const HydInputEvent *ev) {
    if (*count < cap) {
        out_events[(*count)++] = *ev;
    } else {
        win_enqueue_event(ctx, ev);
    }
}

int32_t hyd_macos_win_poll_events(
    uint64_t handle,
    HydInputEvent *out_events,
    uint32_t max_events) {
    if (![NSThread isMainThread]) {
        return HYD_METAL_ERR_WRONG_THREAD;
    }
    pthread_mutex_lock(&g_win_mu);
    HydMacosWinCtx *ctx = win_lookup_locked(handle);
    pthread_mutex_unlock(&g_win_mu);
    if (ctx == NULL) {
        return -1;
    }
    if (!ctx->mapped || out_events == NULL || max_events == 0u) {
        return 0;
    }

    uint32_t cap = (max_events > (uint32_t)INT32_MAX) ? (uint32_t)INT32_MAX : max_events;
    uint32_t count = 0u;

    @autoreleasepool {
        /* Drain queued delegate/drag events first. */
        pthread_mutex_lock(&ctx->ev_mu);
        while (count < cap && event_queue_pop(&ctx->pending_events, &out_events[count])) {
            count++;
        }
        pthread_mutex_unlock(&ctx->ev_mu);

        /* Detect external pasteboard changes. */
        NSInteger pb_change = [hyd_macos_active_pasteboard() changeCount];
        if (pb_change != ctx->last_pb_change) {
            ctx->last_pb_change = pb_change;
            HydInputEvent ev;
            memset(&ev, 0, sizeof(ev));
            ev.kind = HYD_EV_CLIPBOARD_CHANGED;
            ev.flags = 0u;
            emit_or_enqueue(ctx, out_events, cap, &count, &ev);
        }

        while (count < cap) {
            NSEvent *ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                             untilDate:nil
                                                inMode:NSDefaultRunLoopMode
                                               dequeue:YES];
            if (ev == nil) {
                break;
            }
            if ([ev window] != ctx->window) {
                [NSApp sendEvent:ev];
                continue;
            }

            NSEventType type = [ev type];
            NSEventModifierFlags mflags = [ev modifierFlags];
            uint32_t mods = hyd_macos_translate_mods(mflags);

            switch (type) {
                case NSEventTypeKeyDown:
                case NSEventTypeKeyUp: {
                    /* Handle directly without sendEvent: to prevent AppKit system beep. */
                    unsigned short vk = [ev keyCode];
                    uint32_t sc = hyd_macos_vk_to_scancode(vk);
                    bool is_down = (type == NSEventTypeKeyDown);

                    if (is_down && vk == 0x0Cu && (mflags & NSEventModifierFlagCommand) != 0u) {
                        HydInputEvent qev;
                        memset(&qev, 0, sizeof(qev));
                        qev.kind = HYD_EV_QUIT;
                        emit_or_enqueue(ctx, out_events, cap, &count, &qev);
                        break;
                    }

                    HydInputEvent kev;
                    memset(&kev, 0, sizeof(kev));
                    kev.kind = is_down ? HYD_EV_KEY_DOWN : HYD_EV_KEY_UP;
                    kev.code = sc;
                    kev.sym = hyd_macos_key_sym(ev);
                    kev.mods = mods;
                    kev.flags = (is_down && [ev isARepeat]) ? 1u : 0u;
                    emit_or_enqueue(ctx, out_events, cap, &count, &kev);

                    if (is_down &&
                        (mflags & (NSEventModifierFlagCommand | NSEventModifierFlagControl)) == 0u) {
                        NSString *chars = [ev characters];
                        if (hyd_macos_text_is_printable(chars)) {
                            const char *utf8 = [chars UTF8String];
                            if (utf8 != NULL) {
                                size_t tlen = utf8_safe_prefix_len(utf8, sizeof(kev.text));
                                if (tlen > 0u) {
                                    HydInputEvent tev;
                                    memset(&tev, 0, sizeof(tev));
                                    tev.kind = HYD_EV_TEXT;
                                    tev.mods = mods;
                                    tev.text_len = (uint32_t)tlen;
                                    memcpy(tev.text, utf8, tlen);
                                    emit_or_enqueue(ctx, out_events, cap, &count, &tev);
                                }
                            }
                        }
                    }
                    break;
                }

                case NSEventTypeFlagsChanged: {
                    uint32_t sc = hyd_macos_vk_to_scancode([ev keyCode]);
                    uint32_t bit = hyd_macos_mod_bit_for_scancode(sc);
                    uint32_t prev = ctx->last_mods;
                    ctx->last_mods = mods;
                    if (bit != 0u) {
                        bool was_down = (prev & bit) != 0u;
                        bool now_down = (mods & bit) != 0u;
                        if (was_down != now_down) {
                            HydInputEvent fev;
                            memset(&fev, 0, sizeof(fev));
                            fev.kind = now_down ? HYD_EV_KEY_DOWN : HYD_EV_KEY_UP;
                            fev.code = sc;
                            fev.mods = mods;
                            emit_or_enqueue(ctx, out_events, cap, &count, &fev);
                        }
                    }
                    break;
                }

                case NSEventTypeLeftMouseDown:
                case NSEventTypeLeftMouseUp:
                case NSEventTypeRightMouseDown:
                case NSEventTypeRightMouseUp:
                case NSEventTypeOtherMouseDown:
                case NSEventTypeOtherMouseUp: {
                    bool is_down = (type == NSEventTypeLeftMouseDown ||
                                    type == NSEventTypeRightMouseDown ||
                                    type == NSEventTypeOtherMouseDown);
                    uint32_t btn_code = 0u;
                    uint32_t btn_bit = 0u;
                    if (type == NSEventTypeLeftMouseDown || type == NSEventTypeLeftMouseUp) {
                        btn_code = 1u;
                        btn_bit = HYD_HOST_MOUSE_LEFT;
                    } else if (type == NSEventTypeRightMouseDown || type == NSEventTypeRightMouseUp) {
                        btn_code = 3u;
                        btn_bit = HYD_HOST_MOUSE_RIGHT;
                    } else {
                        NSInteger bn = [ev buttonNumber];
                        if (bn == 2) {
                            btn_code = 2u;
                            btn_bit = HYD_HOST_MOUSE_MIDDLE;
                        } else if (bn == 3) {
                            btn_code = 4u;
                            btn_bit = HYD_HOST_MOUSE_X1;
                        } else if (bn == 4) {
                            btn_code = 5u;
                            btn_bit = HYD_HOST_MOUSE_X2;
                        }
                    }
                    if (btn_bit == 0u) {
                        [NSApp sendEvent:ev];
                        break;
                    }

                    NSPoint local;
                    NSSize csize;
                    bool in_content = point_in_content_view(ctx->view, [ev locationInWindow], &local, &csize);
                    if (is_down && !in_content) {
                        [NSApp sendEvent:ev];
                        break;
                    }
                    if (!is_down && (ctx->mouse_buttons & btn_bit) == 0u) {
                        [NSApp sendEvent:ev];
                        break;
                    }
                    if (is_down && ![ctx->window isKeyWindow]) {
                        [ctx->window makeKeyAndOrderFront:nil];
                        [ctx->window makeFirstResponder:ctx->view];
                    }

                    if (is_down) {
                        ctx->mouse_buttons |= btn_bit;
                    } else {
                        ctx->mouse_buttons &= ~btn_bit;
                    }
                    HydInputEvent mev;
                    memset(&mev, 0, sizeof(mev));
                    mev.kind = is_down ? HYD_EV_MOUSE_DOWN : HYD_EV_MOUSE_UP;
                    mev.code = btn_code;
                    mev.mods = mods;
                    mev.x = clamp_i32_double((double)local.x);
                    mev.y = clamp_i32_double((double)(csize.height - local.y));
                    mev.buttons = ctx->mouse_buttons;
                    mev.flags = ((uint32_t)[ev clickCount] & 0xFFu) << 8u;
                    emit_or_enqueue(ctx, out_events, cap, &count, &mev);
                    break;
                }

                case NSEventTypeMouseMoved:
                case NSEventTypeLeftMouseDragged:
                case NSEventTypeRightMouseDragged:
                case NSEventTypeOtherMouseDragged: {
                    NSPoint local;
                    NSSize csize;
                    bool in_content = point_in_content_view(ctx->view, [ev locationInWindow], &local, &csize);
                    if (!ctx->relative_mouse && ctx->mouse_buttons == 0u && !in_content) {
                        [NSApp sendEvent:ev];
                        break;
                    }
                    HydInputEvent mev;
                    memset(&mev, 0, sizeof(mev));
                    mev.kind = HYD_EV_MOUSE_MOVE;
                    mev.mods = mods;
                    mev.x = clamp_i32_double((double)local.x);
                    mev.y = clamp_i32_double((double)(csize.height - local.y));
                    mev.dx = clamp_i32_double((double)[ev deltaX]);
                    mev.dy = clamp_i32_double((double)[ev deltaY]);
                    mev.buttons = ctx->mouse_buttons;
                    mev.flags = ctx->relative_mouse ? 2u : 0u;
                    emit_or_enqueue(ctx, out_events, cap, &count, &mev);
                    break;
                }

                case NSEventTypeScrollWheel: {
                    NSPoint local;
                    NSSize csize;
                    bool in_content = point_in_content_view(ctx->view, [ev locationInWindow], &local, &csize);
                    if (!in_content) {
                        [NSApp sendEvent:ev];
                        break;
                    }
                    double wx = [ev hasPreciseScrollingDeltas]
                        ? ((double)[ev scrollingDeltaX] * 12.0)
                        : ((double)[ev deltaX] * 120.0);
                    double wy = [ev hasPreciseScrollingDeltas]
                        ? ((double)[ev scrollingDeltaY] * 12.0)
                        : ((double)[ev deltaY] * 120.0);
                    double sign = [ev isDirectionInvertedFromDevice] ? -1.0 : 1.0;

                    HydInputEvent wev;
                    memset(&wev, 0, sizeof(wev));
                    wev.kind = HYD_EV_MOUSE_WHEEL;
                    wev.mods = mods;
                    wev.x = clamp_i32_double((double)local.x);
                    wev.y = clamp_i32_double((double)(csize.height - local.y));
                    wev.dx = clamp_i32_double(wx * sign);
                    wev.dy = clamp_i32_double(wy * sign);
                    wev.buttons = ctx->mouse_buttons;
                    emit_or_enqueue(ctx, out_events, cap, &count, &wev);
                    break;
                }

                default:
                    [NSApp sendEvent:ev];
                    break;
            }
        }
    }

    return (int32_t)count;
}

int32_t hyd_macos_win_is_suspended(uint64_t handle) {
    if (![NSThread isMainThread]) {
        return HYD_METAL_ERR_WRONG_THREAD;
    }
    pthread_mutex_lock(&g_win_mu);
    HydMacosWinCtx *ctx = win_lookup_locked(handle);
    int32_t suspended = (ctx != NULL && (ctx->minimized || ctx->occluded)) ? 1 : 0;
    pthread_mutex_unlock(&g_win_mu);
    return suspended;
}

int32_t hyd_macos_win_set_title(uint64_t handle, const char *title) {
    if (![NSThread isMainThread]) {
        return HYD_METAL_ERR_WRONG_THREAD;
    }
    if (title == NULL) {
        return -2;
    }
    pthread_mutex_lock(&g_win_mu);
    HydMacosWinCtx *ctx = win_lookup_locked(handle);
    pthread_mutex_unlock(&g_win_mu);
    if (ctx == NULL || ctx->window == nil) {
        return -1;
    }
    @autoreleasepool {
        NSString *ns_title = [NSString stringWithUTF8String:title];
        if (ns_title == nil) {
            return -2;
        }
        [ctx->window setTitle:ns_title];
    }
    return 0;
}

int32_t hyd_macos_win_raise_window(uint64_t handle) {
    if (![NSThread isMainThread]) {
        return HYD_METAL_ERR_WRONG_THREAD;
    }
    pthread_mutex_lock(&g_win_mu);
    HydMacosWinCtx *ctx = win_lookup_locked(handle);
    pthread_mutex_unlock(&g_win_mu);
    if (ctx == NULL || ctx->window == nil) {
        return -1;
    }
    @autoreleasepool {
        win_activate_app_and_window(ctx->window);
    }
    return 0;
}

int32_t hyd_macos_win_set_fullscreen(uint64_t handle, int32_t fullscreen) {
    if (![NSThread isMainThread]) {
        return HYD_METAL_ERR_WRONG_THREAD;
    }
    pthread_mutex_lock(&g_win_mu);
    HydMacosWinCtx *ctx = win_lookup_locked(handle);
    pthread_mutex_unlock(&g_win_mu);
    if (ctx == NULL || ctx->window == nil) {
        return -1;
    }
    @autoreleasepool {
        bool is_fs = (([ctx->window styleMask] & NSWindowStyleMaskFullScreen) != 0u);
        bool want = (fullscreen != 0);
        if (is_fs != want) {
            [ctx->window toggleFullScreen:nil];
        }
    }
    return 0;
}

int32_t hyd_macos_win_set_relative_mouse(uint64_t handle, int32_t enabled) {
    if (![NSThread isMainThread]) {
        return HYD_METAL_ERR_WRONG_THREAD;
    }
    pthread_mutex_lock(&g_win_mu);
    HydMacosWinCtx *ctx = win_lookup_locked(handle);
    pthread_mutex_unlock(&g_win_mu);
    if (ctx == NULL) {
        return -1;
    }
    bool want = (enabled != 0);
    ctx->relative_mouse = want;
    @autoreleasepool {
        if (!want || (ctx->window != nil && [ctx->window isKeyWindow])) {
            win_apply_relative_mouse(ctx, want);
        }
    }
    return 0;
}

int32_t hyd_macos_win_set_orientation(uint64_t handle, uint32_t orientation) {
    if (![NSThread isMainThread]) {
        return HYD_METAL_ERR_WRONG_THREAD;
    }
    if (orientation >= 8u) {
        return -2;
    }
    pthread_mutex_lock(&g_win_mu);
    HydMacosWinCtx *ctx = win_lookup_locked(handle);
    if (ctx == NULL) {
        pthread_mutex_unlock(&g_win_mu);
        return -1;
    }
    ctx->orientation = orientation;
    pthread_mutex_unlock(&g_win_mu);
    return 0;
}

int32_t hyd_macos_win_pop_drop_path(uint64_t handle, uint8_t *out_buf, uint32_t cap) {
    if (![NSThread isMainThread]) {
        return HYD_METAL_ERR_WRONG_THREAD;
    }
    if (out_buf == NULL || cap == 0u) {
        return -2;
    }
    pthread_mutex_lock(&g_win_mu);
    HydMacosWinCtx *ctx = win_lookup_locked(handle);
    pthread_mutex_unlock(&g_win_mu);
    if (ctx == NULL) {
        return -1;
    }
    pthread_mutex_lock(&ctx->ev_mu);
    int32_t n = drop_queue_pop(&ctx->drop_queue, out_buf, cap);
    pthread_mutex_unlock(&ctx->ev_mu);
    return n;
}

int32_t hyd_macos_win_get_clipboard(uint64_t handle, uint8_t *out_buf, uint32_t cap) {
    if (![NSThread isMainThread]) {
        return HYD_METAL_ERR_WRONG_THREAD;
    }
    if (out_buf == NULL || cap == 0u) {
        return -2;
    }
    pthread_mutex_lock(&g_win_mu);
    HydMacosWinCtx *ctx = win_lookup_locked(handle);
    pthread_mutex_unlock(&g_win_mu);
    if (ctx == NULL) {
        return -1;
    }
    int32_t copied = 0;
    @autoreleasepool {
        NSString *s = [hyd_macos_active_pasteboard() stringForType:NSPasteboardTypeString];
        if (s == nil) {
            out_buf[0] = 0u;
            return 0;
        }
        const char *utf8 = [s UTF8String];
        if (utf8 == NULL) {
            out_buf[0] = 0u;
            return 0;
        }
        size_t max_copy = (size_t)(cap - 1u);
        if (max_copy > (size_t)INT32_MAX) {
            max_copy = (size_t)INT32_MAX;
        }
        size_t n = utf8_safe_prefix_len(utf8, max_copy);
        if (n > 0u) {
            memcpy(out_buf, utf8, n);
        }
        out_buf[n] = 0u;
        copied = (int32_t)n;
    }
    return copied;
}

int32_t hyd_macos_win_set_clipboard(uint64_t handle, const char *text) {
    if (![NSThread isMainThread]) {
        return HYD_METAL_ERR_WRONG_THREAD;
    }
    if (text == NULL) {
        return -2;
    }
    pthread_mutex_lock(&g_win_mu);
    HydMacosWinCtx *ctx = win_lookup_locked(handle);
    pthread_mutex_unlock(&g_win_mu);
    if (ctx == NULL) {
        return -1;
    }
    int32_t rc = -3;
    @autoreleasepool {
        NSString *s = [NSString stringWithUTF8String:text];
        if (s == nil) {
            return -2;
        }
        NSPasteboard *pb = hyd_macos_active_pasteboard();
        [pb clearContents];
        BOOL ok = [pb setString:s forType:NSPasteboardTypeString];
        ctx->last_pb_change = [pb changeCount];
        rc = ok ? 0 : -3;
    }
    return rc;
}

void hyd_macos_win_close(uint64_t handle) {
    if (handle == 0u) {
        return;
    }
    pthread_mutex_lock(&g_win_mu);
    uint64_t idx = (handle & 0xFFu);
    if (idx == 0u || idx > HYD_MACOS_MAX_SLOTS ||
        !g_win_slots[idx - 1u].in_use || g_win_slots[idx - 1u].handle != handle) {
        pthread_mutex_unlock(&g_win_mu);
        return;
    }
    HydMacosWinCtx *ctx = g_win_slots[idx - 1u].ctx;
    g_win_slots[idx - 1u].in_use = false;
    g_win_slots[idx - 1u].handle = 0u;
    g_win_slots[idx - 1u].ctx = NULL;
    pthread_mutex_unlock(&g_win_mu);

    if (ctx == NULL) {
        return;
    }
    if ([NSThread isMainThread]) {
        win_destroy_ctx(ctx);
    } else {
        dispatch_async(dispatch_get_main_queue(), ^{
            win_destroy_ctx(ctx);
        });
    }
}
