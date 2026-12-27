#include "../hydraulics_macos_metal.h"

#import <Cocoa/Cocoa.h>

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint8_t SAMPLE_H264_128X128[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xc0, 0x1e, 0xdc, 0x20, 0x46, 0xc0,
    0x44, 0x00, 0x00, 0x03, 0x00, 0x04, 0x00, 0x00, 0x03, 0x00, 0xc8, 0x3c,
    0x58, 0xbe, 0x00, 0x00, 0x00, 0x01, 0x68, 0xce, 0x0f, 0x2c, 0x80,
    0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x04, 0xbc, 0x46, 0x28, 0x00,
    0x0a, 0x8b, 0xc7, 0x00, 0x01, 0x28, 0xd8, 0xe0, 0x00, 0x2f, 0xad, 0x27,
    0x27, 0x27, 0x27, 0x27, 0x27, 0x27, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7,
    0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7,
    0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7,
    0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7,
    0x80,
};

static const uint8_t SAMPLE_H264_256X256[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xc0, 0x1e, 0xdc, 0x10, 0x08, 0x6c,
    0x04, 0x40, 0x00, 0x00, 0x03, 0x00, 0x40, 0x00, 0x00, 0x0c, 0x83, 0xc5,
    0x8b, 0xe0, 0x00, 0x00, 0x00, 0x01, 0x68, 0xce, 0x0f, 0x2c, 0x80,
    0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x04, 0xbc, 0x46, 0x28, 0x00,
    0x0c, 0xc4, 0xc7, 0x00, 0x01, 0x7d, 0x68, 0xe0, 0x00, 0x22, 0x43, 0x27,
    0x27, 0x27, 0x27, 0x27, 0x27, 0x27, 0x27, 0x27, 0x27, 0x27, 0x27, 0x27,
    0x27, 0x27, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d,
    0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d,
    0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d,
    0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d,
    0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d,
    0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d,
    0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d,
    0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d,
    0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d,
    0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d,
    0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d,
    0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d,
    0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d,
    0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d,
    0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d,
    0x75, 0xd7, 0x80,
};

/* Genuine ffmpeg/libx265-encoded 128x128 HEVC Main Profile L3.0 solid green
 * Annex-B VPS + SPS + PPS + IDR_N_LP frame. */
static const uint8_t SAMPLE_H265_128X128[] = {
    0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x01, 0x60,
    0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00,
    0x1e, 0x92, 0x80, 0x90, 0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x01,
    0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03,
    0x00, 0x1e, 0xa0, 0x10, 0x20, 0x20, 0x59, 0x64, 0xa9, 0x24, 0xca, 0xf0,
    0x16, 0x80, 0x80, 0x00, 0x00, 0x03, 0x00, 0x80, 0x00, 0x00, 0x0c, 0x84,
    0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xc1, 0x72, 0xb4, 0x22, 0x40, 0x00,
    0x00, 0x01, 0x28, 0x01, 0xaf, 0x1d, 0x80, 0xf7, 0xcf, 0x80, 0xdc, 0x57,
    0x21, 0xfe, 0x5b, 0x41, 0xfc, 0x21, 0x16, 0xba, 0xfa, 0xcd, 0x61, 0xb5,
    0xe3, 0xc1, 0x8f,
};

/* Malformed H.264 SPS + PPS pair that triggers VideoToolbox session init failure. */
static const uint8_t SAMPLE_H264_CORRUPT_PS[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0xFF, 0xFF, 0xFF,
    0x00, 0x00, 0x00, 0x01, 0x68, 0xFF, 0xFF, 0xFF,
};

static void assert_solid_rgba_channel(
    const uint8_t *rgba,
    size_t pixel_count,
    uint32_t dominant_chan) {
    for (size_t i = 0u; i < pixel_count; i++) {
        uint8_t r = rgba[i * 4u + 0u];
        uint8_t g = rgba[i * 4u + 1u];
        uint8_t b = rgba[i * 4u + 2u];
        uint8_t a = rgba[i * 4u + 3u];
        assert(a == 255u);
        if (dominant_chan == 0u) {
            assert(r >= 200u && g <= 40u && b <= 40u);
        } else if (dominant_chan == 1u) {
            assert(g >= 200u && r <= 40u && b <= 40u);
        } else {
            assert(b >= 200u && r <= 40u && g <= 40u);
        }
    }
}

static void test_invalid_handles(void) {
    HydFrameMetrics m;
    HydInputEvent evs[4];
    uint8_t buf[64];
    uint32_t w = 99u, h = 99u;

    assert(hyd_macos_vt_open(HYD_CODEC_AV1) == 0u);
    assert(hyd_macos_vt_open(HYD_CODEC_VP8) == 0u);
    assert(hyd_macos_vt_decode_packet(0u, NULL, 0u, 0, 0, &m) == -EINVAL);
    assert(hyd_macos_vt_decode_packet(0u, SAMPLE_H264_128X128, sizeof(SAMPLE_H264_128X128), 0, 0, &m) == -EINVAL);
    assert(hyd_macos_vt_reset(0u) == -EINVAL);
    assert(hyd_macos_vt_reset(0xDEADBEEFu) == -EINVAL);
    assert(hyd_macos_vt_snapshot_rgba(0u, NULL, 0u, &w, &h) == -EINVAL);
    assert(w == 0u && h == 0u);
    hyd_macos_vt_close(0u);
    hyd_macos_vt_close(0xDEADBEEFu);

    assert(hyd_macos_win_map(0u, "bad", 64u, 64u) == -1);
    assert(hyd_macos_win_map(0u, NULL, 64u, 64u) == -2);
    assert(hyd_macos_win_map(0u, "bad", 0u, 64u) == -2);
    assert(hyd_macos_win_present_vt_frame(0u, 0u, &m) == -2);
    assert(hyd_macos_win_present_vt_frame(0u, 1u, &m) == -1);
    assert(hyd_macos_win_poll_events(0u, evs, 4u) == -1);
    assert(hyd_macos_win_is_suspended(0u) == 0);
    assert(hyd_macos_win_set_title(0u, "x") == -1);
    assert(hyd_macos_win_set_title(0u, NULL) == -2);
    assert(hyd_macos_win_raise_window(0u) == -1);
    assert(hyd_macos_win_set_fullscreen(0u, 1) == -1);
    assert(hyd_macos_win_set_relative_mouse(0u, 1) == -1);
    assert(hyd_macos_win_set_orientation(0u, 0u) == -1);
    assert(hyd_macos_win_set_orientation(0u, 8u) == -2);
    assert(hyd_macos_win_pop_drop_path(0u, buf, sizeof(buf)) == -1);
    assert(hyd_macos_win_pop_drop_path(0u, buf, 0u) == -2);
    assert(hyd_macos_win_get_clipboard(0u, buf, sizeof(buf)) == -1);
    assert(hyd_macos_win_get_clipboard(0u, buf, 0u) == -2);
    assert(hyd_macos_win_set_clipboard(0u, "hi") == -1);
    assert(hyd_macos_win_set_clipboard(0u, NULL) == -2);
    assert(hyd_macos_win_set_icon_rgba(0u, buf, 4u, 4u) == -1);
    hyd_macos_win_close(0u);
    hyd_macos_win_close(0xDEADBEEFu);
}

static void test_vt_decode_and_resolution_switch(void) {
    assert(hyd_macos_metal_probe() == 1);
    assert((uint32_t)HYD_PRESENT_MACOS_METAL == 5u);

    uint64_t vt = hyd_macos_vt_open(HYD_CODEC_H264);
    assert(vt != 0u);

    uint32_t w = 0u, h = 0u;
    assert(hyd_macos_vt_snapshot_rgba(vt, NULL, 0u, &w, &h) == -EAGAIN);

    HydFrameMetrics m;
    memset(&m, 0, sizeof(m));
    int32_t rc = hyd_macos_vt_decode_packet(
        vt, SAMPLE_H264_128X128, sizeof(SAMPLE_H264_128X128), 0, 0, &m);
    assert(rc == 1);
    assert(m.width == 128u && m.height == 128u);
    assert(m.dec_backend == (uint32_t)HYD_DEC_VIDEOTOOLBOX);
    assert(m.frame_index == 1u);

    /* Probe sizing returns -ENOBUFS and exact dimensions. */
    assert(hyd_macos_vt_snapshot_rgba(vt, NULL, 0u, &w, &h) == -ENOBUFS);
    assert(w == 128u && h == 128u);

    size_t sz128 = 128u * 128u * 4u;
    uint8_t *rgba128 = (uint8_t *)malloc(sz128);
    assert(rgba128 != NULL);
    assert(hyd_macos_vt_snapshot_rgba(vt, rgba128, sz128, &w, &h) == 0);
    assert(w == 128u && h == 128u);
    assert_solid_rgba_channel(rgba128, 128u * 128u, 0u);
    free(rgba128);

    /* Mid-stream switch to 256x256 SPS+PPS+IDR. */
    memset(&m, 0, sizeof(m));
    rc = hyd_macos_vt_decode_packet(
        vt, SAMPLE_H264_256X256, sizeof(SAMPLE_H264_256X256), 33333, 0, &m);
    assert(rc == 1);
    assert(m.width == 256u && m.height == 256u);
    assert(m.dec_backend == (uint32_t)HYD_DEC_VIDEOTOOLBOX);
    assert(m.frame_index == 2u);

    size_t sz256 = 256u * 256u * 4u;
    uint8_t *rgba256 = (uint8_t *)malloc(sz256);
    assert(rgba256 != NULL);
    assert(hyd_macos_vt_snapshot_rgba(vt, rgba256, sz256, &w, &h) == 0);
    assert(w == 256u && h == 256u);
    assert_solid_rgba_channel(rgba256, 256u * 256u, 2u);
    free(rgba256);

    /* Reset clears state and allows clean re-decode. */
    assert(hyd_macos_vt_reset(vt) == 0);
    assert(hyd_macos_vt_snapshot_rgba(vt, NULL, 0u, &w, &h) == -EAGAIN);

    rc = hyd_macos_vt_decode_packet(
        vt, SAMPLE_H264_128X128, sizeof(SAMPLE_H264_128X128), 66666, 0, &m);
    assert(rc == 1);
    assert(m.width == 128u && m.height == 128u);
    assert(m.frame_index == 1u);

    hyd_macos_vt_close(vt);
    /* Double-close and stale handle use must fail safely. */
    hyd_macos_vt_close(vt);
    assert(hyd_macos_vt_reset(vt) == -EINVAL);
}

static void test_vt_hevc_decode(void) {
    uint64_t vt = hyd_macos_vt_open(HYD_CODEC_H265);
    assert(vt != 0u);

    HydFrameMetrics m;
    memset(&m, 0, sizeof(m));
    int32_t rc = hyd_macos_vt_decode_packet(
        vt, SAMPLE_H265_128X128, sizeof(SAMPLE_H265_128X128), 0, 0, &m);
    assert(rc == 1);
    assert(m.width == 128u && m.height == 128u);
    assert(m.dec_backend == (uint32_t)HYD_DEC_VIDEOTOOLBOX);
    assert(m.frame_index == 1u);

    uint32_t w = 0u, h = 0u;
    size_t sz = 128u * 128u * 4u;
    uint8_t *rgba = (uint8_t *)malloc(sz);
    assert(rgba != NULL);
    assert(hyd_macos_vt_snapshot_rgba(vt, rgba, sz, &w, &h) == 0);
    assert(w == 128u && h == 128u);
    assert_solid_rgba_channel(rgba, 128u * 128u, 1u);
    free(rgba);

    assert(hyd_macos_vt_reset(vt) == 0);
    assert(hyd_macos_vt_snapshot_rgba(vt, NULL, 0u, &w, &h) == -EAGAIN);
    hyd_macos_vt_close(vt);
}

static void test_vt_session_init_error(void) {
    uint64_t vt = hyd_macos_vt_open(HYD_CODEC_H264);
    assert(vt != 0u);

    HydFrameMetrics m;
    memset(&m, 0, sizeof(m));
    int32_t rc = hyd_macos_vt_decode_packet(
        vt, SAMPLE_H264_CORRUPT_PS, sizeof(SAMPLE_H264_CORRUPT_PS), 0, 1, &m);
    assert(rc == HYD_METAL_ERR_SESSION_INIT);
    hyd_macos_vt_close(vt);
}

static void *worker_thread_guard_fn(void *arg) {
    bool *ok = (bool *)arg;
    uint32_t backend = HYD_PRESENT_MACOS_METAL;
    HydFrameMetrics m;
    HydInputEvent evs[4];
    uint8_t buf[64];
    uint8_t rgba[64];
    memset(rgba, 0, sizeof(rgba));

    if (hyd_macos_win_open_ex("off-thread", 160u, 120u, 0u, &backend) != 0u) return NULL;
    if (backend != HYD_PRESENT_NONE) return NULL;
    backend = HYD_PRESENT_MACOS_METAL;
    if (hyd_macos_win_prepare_sized(160u, 120u, 0u, &backend) != 0u) return NULL;
    if (backend != HYD_PRESENT_NONE) return NULL;
    if (hyd_macos_win_map(1u, "off-thread", 160u, 120u) != HYD_METAL_ERR_WRONG_THREAD) return NULL;

    memset(&m, 0x55, sizeof(m));
    if (hyd_macos_win_present_vt_frame(1u, 1u, &m) != HYD_METAL_ERR_WRONG_THREAD) return NULL;
    if (m.width != 0u || m.height != 0u || m.upload_present_us != 0u || m.frame_index != 0u) return NULL;

    if (hyd_macos_win_set_icon_rgba(1u, rgba, 4u, 4u) != HYD_METAL_ERR_WRONG_THREAD) return NULL;
    if (hyd_macos_win_poll_events(1u, evs, 4u) != HYD_METAL_ERR_WRONG_THREAD) return NULL;
    if (hyd_macos_win_is_suspended(1u) != HYD_METAL_ERR_WRONG_THREAD) return NULL;
    if (hyd_macos_win_set_title(1u, "x") != HYD_METAL_ERR_WRONG_THREAD) return NULL;
    if (hyd_macos_win_raise_window(1u) != HYD_METAL_ERR_WRONG_THREAD) return NULL;
    if (hyd_macos_win_set_fullscreen(1u, 1) != HYD_METAL_ERR_WRONG_THREAD) return NULL;
    if (hyd_macos_win_set_relative_mouse(1u, 1) != HYD_METAL_ERR_WRONG_THREAD) return NULL;
    if (hyd_macos_win_set_orientation(1u, 0u) != HYD_METAL_ERR_WRONG_THREAD) return NULL;
    if (hyd_macos_win_pop_drop_path(1u, buf, sizeof(buf)) != HYD_METAL_ERR_WRONG_THREAD) return NULL;
    if (hyd_macos_win_get_clipboard(1u, buf, sizeof(buf)) != HYD_METAL_ERR_WRONG_THREAD) return NULL;
    if (hyd_macos_win_set_clipboard(1u, "hi") != HYD_METAL_ERR_WRONG_THREAD) return NULL;

    *ok = true;
    return NULL;
}

static void test_main_thread_guard(void) {
    bool ok = false;
    pthread_t th;
    assert(pthread_create(&th, NULL, worker_thread_guard_fn, &ok) == 0);
    assert(pthread_join(th, NULL) == 0);
    assert(ok);
}

static void test_window_main_thread(void) {
    @autoreleasepool {
        NSPasteboard *gen_pb = [NSPasteboard generalPasteboard];
        NSInteger gen_change_before = [gen_pb changeCount];
        NSPasteboard *test_pb = [NSPasteboard pasteboardWithUniqueName];
        assert(test_pb != nil);
        hyd_macos_set_pasteboard_for_test((void *)test_pb);

        uint64_t vt = hyd_macos_vt_open(HYD_CODEC_H264);
        assert(vt != 0u);
        HydFrameMetrics dec_m;
        memset(&dec_m, 0, sizeof(dec_m));
        assert(hyd_macos_vt_decode_packet(
            vt, SAMPLE_H264_128X128, sizeof(SAMPLE_H264_128X128), 0, 0, &dec_m) == 1);

        uint32_t backend = HYD_PRESENT_NONE;
        uint64_t win = hyd_macos_win_prepare_sized(160u, 120u, 0u, &backend);
        assert(win != 0u);
        assert(backend == (uint32_t)HYD_PRESENT_MACOS_METAL);

        for (uint32_t o = 0u; o < 8u; o++) {
            assert(hyd_macos_win_set_orientation(win, o) == 0);
        }
        assert(hyd_macos_win_set_orientation(win, 8u) == -2);
        assert(hyd_macos_win_set_title(win, "hyd-test-title") == 0);

        /* Before map on a hidden window, nextDrawable may be skipped or succeed. */
        HydFrameMetrics pm;
        memset(&pm, 0x55, sizeof(pm));
        int32_t prc = hyd_macos_win_present_vt_frame(win, vt, &pm);
        if (prc == HYD_METAL_PRESENT_SKIPPED) {
            assert(pm.width == 0u && pm.height == 0u);
            assert(pm.dec_backend == 0u && pm.present_backend == 0u);
            assert(pm.upload_present_us == 0u && pm.frame_index == 0u);
        } else {
            assert(prc == 0);
            assert(pm.width == 128u && pm.height == 128u);
            assert(pm.present_backend == (uint32_t)HYD_PRESENT_MACOS_METAL);
        }

        assert(hyd_macos_win_map(win, "hyd-test-resize", 240u, 180u) == 0);
        HydInputEvent evs[8];
        assert(hyd_macos_win_poll_events(win, evs, 8u) >= 0);

        /* Clipboard round-trip against isolated unique NSPasteboard (never touches generalPasteboard). */
        uint8_t readback[256];
        memset(readback, 0, sizeof(readback));
        const char *needle = "hyd-metal-clip-test-42";
        assert(hyd_macos_win_set_clipboard(win, needle) == 0);
        int32_t got_len = hyd_macos_win_get_clipboard(win, readback, (uint32_t)sizeof(readback));
        assert(got_len == (int32_t)strlen(needle));
        assert(strcmp((const char *)readback, needle) == 0);

        /* Verify external update to the isolated pasteboard triggers HYD_EV_CLIPBOARD_CHANGED. */
        [test_pb clearContents];
        assert([test_pb setString:@"hyd-metal-clip-ext-99" forType:NSPasteboardTypeString] == YES);
        HydInputEvent clip_evs[8];
        int32_t n_clip_evs = hyd_macos_win_poll_events(win, clip_evs, 8u);
        assert(n_clip_evs >= 1);
        bool saw_clip_changed = false;
        for (int32_t i = 0; i < n_clip_evs; i++) {
            if (clip_evs[i].kind == HYD_EV_CLIPBOARD_CHANGED) {
                saw_clip_changed = true;
            }
        }
        assert(saw_clip_changed);

        hyd_macos_win_close(win);
        hyd_macos_vt_close(vt);

        hyd_macos_set_pasteboard_for_test(NULL);
        [test_pb releaseGlobally];

        /* Prove [NSPasteboard generalPasteboard] was never cleared or overwritten. */
        assert([gen_pb changeCount] == gen_change_before);
    }
}

int main(void) {
    test_invalid_handles();
    test_vt_decode_and_resolution_switch();
    test_vt_hevc_decode();
    test_vt_session_init_error();
    test_main_thread_guard();
    test_window_main_thread();
    printf("PASS: test_macos_metal\n");
    return 0;
}
