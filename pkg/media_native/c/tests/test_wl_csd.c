#include "../hydraulics_wl_csd.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t count_color_in_rect(
    const uint32_t *px,
    uint32_t buf_w,
    uint32_t buf_h,
    int32_t x0,
    int32_t y0,
    int32_t x1,
    int32_t y1,
    uint32_t color) {
    assert(x0 >= 0 && y0 >= 0);
    assert((uint32_t)x1 <= buf_w && (uint32_t)y1 <= buf_h);
    uint32_t count = 0u;
    for (int32_t y = y0; y < y1; y++) {
        const uint32_t *row = px + (size_t)y * (size_t)buf_w;
        for (int32_t x = x0; x < x1; x++) {
            if (row[x] == color) {
                count++;
            }
        }
    }
    return count;
}

static void test_font_and_utf8(void) {
    for (int c = 0x20; c <= 0x7E; c++) {
        assert(hyd_csd_glyph_5x7((char)c) != NULL);
    }
    assert(hyd_csd_glyph_5x7('\0') == NULL);
    assert(hyd_csd_glyph_5x7('\n') == NULL);
    assert(hyd_csd_glyph_5x7((char)0x7F) == NULL);
    assert(hyd_csd_glyph_5x7((char)0xC3) == NULL);

    const uint8_t *space = hyd_csd_glyph_5x7(' ');
    for (int i = 0; i < 5; i++) {
        assert(space[i] == 0u);
    }
    const uint8_t *glyph_a = hyd_csd_glyph_5x7('A');
    assert(glyph_a[0] == 0x7Eu);

    char out[32];
    assert(hyd_csd_title_to_ascii(NULL, out, 0u) == 0u);
    assert(hyd_csd_title_to_ascii(NULL, NULL, 16u) == 0u);
    assert(hyd_csd_title_to_ascii(NULL, out, sizeof(out)) == 0u);
    assert(strcmp(out, "") == 0);

    /* Control chars -> space; 2/3/4-byte UTF-8 -> single '?'. */
    uint32_t n = hyd_csd_title_to_ascii("A\t\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80Z", out, sizeof(out));
    assert(n == 6u);
    assert(strcmp(out, "A ???Z") == 0);

    /* Truncation always NUL-terminates. */
    char small[4];
    n = hyd_csd_title_to_ascii("hydraulics", small, sizeof(small));
    assert(n == 3u);
    assert(strcmp(small, "hyd") == 0);
}

static void test_titlebar_render_and_ellipsis(void) {
    const uint32_t lw = 240u;
    const uint32_t lh = (uint32_t)HYD_CSD_TITLE_H;
    const uint32_t stride = lw * 4u;
    uint8_t *buf = (uint8_t *)calloc((size_t)stride * (size_t)lh, 1u);
    assert(buf != NULL);
    uint32_t *px = (uint32_t *)(void *)buf;

    /* Defensive guards must not crash or touch memory. */
    hyd_csd_render_titlebar(NULL, lw, lh, stride, (int32_t)lw, 1, 1, 0, 0, 0, "x");
    hyd_csd_render_titlebar(buf, lw, lh, stride - 4u, (int32_t)lw, 1, 1, 0, 0, 0, "x");
    hyd_csd_render_titlebar(buf, lw, lh, stride - 1u, (int32_t)lw, 1, 1, 0, 0, 0, "x");

    /* Active unmaximized with close hover pill. */
    hyd_csd_render_titlebar(
        buf, lw, lh, stride, (int32_t)lw, 1, 1, 0,
        HYD_CSD_BTN_CLOSE, HYD_CSD_BTN_NONE,
        "A very long window title that must clip with ellipsis before buttons");
    assert(px[0] == HYD_CSD_COL_HAIRLINE);
    assert(px[(size_t)(lh - 1u) * lw] == HYD_CSD_COL_HAIRLINE);

    HydCsdRect close_r;
    assert(hyd_csd_button_rect((int32_t)lw, HYD_CSD_BTN_CLOSE, &close_r));
    assert(count_color_in_rect(px, lw, lh, close_r.x0, 4, close_r.x1, 26, HYD_CSD_COL_CLOSE_HOVER) > 100u);
    assert(count_color_in_rect(px, lw, lh, close_r.x0, 4, close_r.x1, 26, HYD_CSD_COL_FG_WHITE) > 0u);

    /* Ensure clipped title draws pixels before buttons and leaves gap clean before MIN button. */
    HydCsdRect min_r;
    assert(hyd_csd_button_rect((int32_t)lw, HYD_CSD_BTN_MIN, &min_r));
    assert(count_color_in_rect(px, lw, lh, HYD_CSD_TITLE_PAD_L, 8, min_r.x0 - 8, 22, HYD_CSD_COL_FG_ACTIVE) > 20u);
    assert(count_color_in_rect(px, lw, lh, min_r.x0 - 8, 8, min_r.x0, 22, HYD_CSD_COL_FG_ACTIVE) == 0u);

    /* Inactive maximized with pressed close button removes top hairline. */
    hyd_csd_render_titlebar(
        buf, lw, lh, stride, (int32_t)lw, 1, 0, 1,
        HYD_CSD_BTN_CLOSE, HYD_CSD_BTN_CLOSE, "Short");
    assert(px[0] == HYD_CSD_COL_BG_INACTIVE);
    assert(px[(size_t)(lh - 1u) * lw] == HYD_CSD_COL_HAIRLINE);
    assert(count_color_in_rect(px, lw, lh, close_r.x0, 4, close_r.x1, 26, HYD_CSD_COL_CLOSE_PRESSED) > 100u);

    /* Narrow 160px width renders safely with ASan checking bounds. */
    const uint32_t nw = 160u;
    hyd_csd_render_titlebar(
        buf, nw, lh, nw * 4u, (int32_t)nw, 1, 1, 0,
        HYD_CSD_BTN_MAX, HYD_CSD_BTN_MAX, "NarrowTitleOverflowCheck");
    HydCsdRect max_r;
    assert(hyd_csd_button_rect((int32_t)nw, HYD_CSD_BTN_MAX, &max_r));
    assert(count_color_in_rect(px, nw, lh, max_r.x0, 4, max_r.x1, 26, HYD_CSD_COL_BTN_PRESSED) > 100u);

    free(buf);
}

static void test_border_render(void) {
    const uint32_t bw = (uint32_t)HYD_CSD_BORDER;
    const uint32_t bh = 80u;
    uint8_t *buf = (uint8_t *)malloc((size_t)bw * bh * 4u);
    assert(buf != NULL);
    uint32_t *px = (uint32_t *)(void *)buf;

    memset(buf, 0xAA, (size_t)bw * bh * 4u);
    hyd_csd_render_border(HYD_CSD_LEFT, buf, bw, bh, bw * 4u, 1);
    assert(px[0] == 0u);
    assert(px[bw - 1u] == HYD_CSD_COL_HAIRLINE);

    memset(buf, 0xAA, (size_t)bw * bh * 4u);
    hyd_csd_render_border(HYD_CSD_RIGHT, buf, bw, bh, bw * 4u, 1);
    assert(px[0] == HYD_CSD_COL_HAIRLINE);
    assert(px[bw - 1u] == 0u);

    uint8_t *bbuf = (uint8_t *)malloc(120u * bw * 4u);
    assert(bbuf != NULL);
    uint32_t *bpx = (uint32_t *)(void *)bbuf;
    hyd_csd_render_border(HYD_CSD_BOTTOM, bbuf, 120u, bw, 120u * 4u, 1);
    assert(bpx[0] == HYD_CSD_COL_HAIRLINE);
    assert(bpx[120u] == 0u);

    free(bbuf);
    free(buf);
}

static void test_scale_and_ultrawide_alignment(void) {
    assert(hyd_csd_compute_scale(1, 120u, 1) == 1);
    assert(hyd_csd_compute_scale(1, 121u, 1) == 2);
    assert(hyd_csd_compute_scale(1, 180u, 1) == 2);
    assert(hyd_csd_compute_scale(1, 240u, 1) == 2);
    assert(hyd_csd_compute_scale(1, 241u, 1) == 3);
    assert(hyd_csd_compute_scale(1, 480u, 1) == 3);
    assert(hyd_csd_compute_scale(0, 240u, 2) == 2);
    assert(hyd_csd_compute_scale(0, 0u, 0) == 1);

    /* N1: logical width up to 16384 steps eff_scale down so buffer matches logical 1:1. */
    assert(hyd_csd_effective_scale(1920u, 30u, 2, 3) == 2);
    assert(hyd_csd_effective_scale(8192u, 30u, 2, 3) == 2);
    assert(hyd_csd_effective_scale(9000u, 30u, 2, 3) == 1);
    assert(hyd_csd_effective_scale(16384u, 30u, 3, 3) == 1);

    /* Render 9000px and 16384px titlebars at eff_scale and verify rendered close pill matches hit-test. */
    const uint32_t widths[2] = { 9000u, 16384u };
    for (size_t i = 0; i < 2; i++) {
        uint32_t lw = widths[i];
        int32_t s = hyd_csd_effective_scale(lw, (uint32_t)HYD_CSD_TITLE_H, 2, 3);
        assert(s == 1);
        uint32_t bw = lw * (uint32_t)s;
        uint32_t bh = (uint32_t)HYD_CSD_TITLE_H * (uint32_t)s;
        uint32_t stride = bw * 4u;
        uint8_t *buf = (uint8_t *)calloc((size_t)stride * (size_t)bh, 1u);
        assert(buf != NULL);
        uint32_t *px = (uint32_t *)(void *)buf;

        hyd_csd_render_titlebar(
            buf, bw, bh, stride, (int32_t)lw, s, 1, 0,
            HYD_CSD_BTN_CLOSE, HYD_CSD_BTN_NONE, "Ultrawide");

        HydCsdRect cr;
        assert(hyd_csd_button_rect((int32_t)lw, HYD_CSD_BTN_CLOSE, &cr));
        assert(cr.x1 == (int32_t)lw - HYD_CSD_BTN_PAD_R);
        assert(hyd_csd_hit_titlebar((int32_t)lw, (cr.x0 + cr.x1) / 2, 15, 0, NULL) == HYD_CSD_HIT_CLOSE);
        assert(count_color_in_rect(px, bw, bh, cr.x0 * s, 4 * s, cr.x1 * s, 26 * s, HYD_CSD_COL_CLOSE_HOVER) > 100u);
        /* Must NOT draw close hover pill at clamped 8192 offset. */
        assert(count_color_in_rect(px, bw, bh, 8100, 4, 8192, 26, HYD_CSD_COL_CLOSE_HOVER) == 0u);
        free(buf);
    }

    /* 8192px at 2x scale still fits in 16384px buffer and aligns at 2x coordinates. */
    {
        uint32_t lw = 8192u;
        int32_t s = hyd_csd_effective_scale(lw, (uint32_t)HYD_CSD_TITLE_H, 2, 3);
        assert(s == 2);
        uint32_t bw = lw * (uint32_t)s;
        uint32_t bh = (uint32_t)HYD_CSD_TITLE_H * (uint32_t)s;
        uint32_t stride = bw * 4u;
        uint8_t *buf = (uint8_t *)calloc((size_t)stride * (size_t)bh, 1u);
        assert(buf != NULL);
        uint32_t *px = (uint32_t *)(void *)buf;
        hyd_csd_render_titlebar(
            buf, bw, bh, stride, (int32_t)lw, s, 1, 0,
            HYD_CSD_BTN_CLOSE, HYD_CSD_BTN_NONE, "HiDPI-8K");
        HydCsdRect cr;
        assert(hyd_csd_button_rect((int32_t)lw, HYD_CSD_BTN_CLOSE, &cr));
        assert(count_color_in_rect(px, bw, bh, cr.x0 * s, 4 * s, cr.x1 * s, 26 * s, HYD_CSD_COL_CLOSE_HOVER) > 400u);
        free(buf);
    }
}

static void test_configure_content_size(void) {
    uint32_t cw = 0u, ch = 0u;

    /* M2: explicit size equal to requested size still subtracts titlebar height in CSD mode. */
    hyd_csd_configure_content_size(1280u, 720u, 1, 0, &cw, &ch);
    assert(cw == 1280u && ch == 720u - (uint32_t)HYD_CSD_TITLE_H);

    /* Maximized / normal CSD transition. */
    hyd_csd_configure_content_size(1920u, 1080u, 1, 0, &cw, &ch);
    assert(cw == 1920u && ch == 1050u);

    /* Fullscreen CSD keeps full height. */
    hyd_csd_configure_content_size(1920u, 1080u, 1, 1, &cw, &ch);
    assert(cw == 1920u && ch == 1080u);

    /* Very small CSD dimensions clamp to HYD_CSD_CFG_MIN_DIM. */
    hyd_csd_configure_content_size(10u, 20u, 1, 0, &cw, &ch);
    assert(cw == HYD_CSD_CFG_MIN_DIM && ch == HYD_CSD_CFG_MIN_DIM);
    hyd_csd_configure_content_size(10u, 10u, 1, 1, &cw, &ch);
    assert(cw == HYD_CSD_CFG_MIN_DIM && ch == HYD_CSD_CFG_MIN_DIM);

    /* SSD leaves size untouched up to HYD_CSD_MAX_DIM. */
    hyd_csd_configure_content_size(1280u, 720u, 0, 0, &cw, &ch);
    assert(cw == 1280u && ch == 720u);
    hyd_csd_configure_content_size(20000u, 20000u, 0, 0, &cw, &ch);
    assert(cw == HYD_CSD_MAX_DIM && ch == HYD_CSD_MAX_DIM);
}

static void test_hit_testing_across_widths(void) {
    const int32_t widths[5] = { 160, 480, 1920, 9000, 16384 };
    for (size_t i = 0; i < 5; i++) {
        int32_t w = widths[i];
        HydCsdRect rmin, rmax, rclose;
        assert(hyd_csd_button_rect(w, HYD_CSD_BTN_MIN, &rmin));
        assert(hyd_csd_button_rect(w, HYD_CSD_BTN_MAX, &rmax));
        assert(hyd_csd_button_rect(w, HYD_CSD_BTN_CLOSE, &rclose));
        assert(rmin.x1 < rmax.x0 && rmax.x1 < rclose.x0);
        assert(rclose.x1 == w - HYD_CSD_BTN_PAD_R);

        /* Buttons hit cleanly below top resize strip. */
        assert(hyd_csd_hit_titlebar(w, (rmin.x0 + rmin.x1) / 2, 15, 0, NULL) == HYD_CSD_HIT_MIN);
        assert(hyd_csd_hit_titlebar(w, (rmax.x0 + rmax.x1) / 2, 15, 0, NULL) == HYD_CSD_HIT_MAX);
        assert(hyd_csd_hit_titlebar(w, (rclose.x0 + rclose.x1) / 2, 15, 0, NULL) == HYD_CSD_HIT_CLOSE);

        /* Gap between buttons and title area are drag. */
        assert(hyd_csd_hit_titlebar(w, rclose.x0 - 1, 15, 0, NULL) == HYD_CSD_HIT_DRAG);
        assert(hyd_csd_hit_titlebar(w, 20, 15, 0, NULL) == HYD_CSD_HIT_DRAG);

        /* Top resize edges when unmaximized; drag/button when maximized. */
        uint32_t edge = HYD_CSD_EDGE_NONE;
        assert(hyd_csd_hit_titlebar(w, 0, 0, 0, &edge) == HYD_CSD_HIT_RESIZE);
        assert(edge == HYD_CSD_EDGE_TOP_LEFT);
        assert(hyd_csd_hit_titlebar(w, w / 2, 2, 0, &edge) == HYD_CSD_HIT_RESIZE);
        assert(edge == HYD_CSD_EDGE_TOP);
        assert(hyd_csd_hit_titlebar(w, w - 1, 0, 0, &edge) == HYD_CSD_HIT_RESIZE);
        assert(edge == HYD_CSD_EDGE_TOP_RIGHT);
        assert(hyd_csd_hit_titlebar(w, (rclose.x0 + rclose.x1) / 2, 2, 1, &edge) == HYD_CSD_HIT_CLOSE);
        assert(edge == HYD_CSD_EDGE_NONE);

        /* Out-of-bounds. */
        assert(hyd_csd_hit_titlebar(w, -1, 10, 0, NULL) == HYD_CSD_HIT_NONE);
        assert(hyd_csd_hit_titlebar(w, w, 10, 0, NULL) == HYD_CSD_HIT_NONE);
        assert(hyd_csd_hit_titlebar(w, 10, HYD_CSD_TITLE_H, 0, NULL) == HYD_CSD_HIT_NONE);

        /* Border strips including 16384 height clamped symmetrically to HYD_CSD_MAX_BUF_W. */
        uint32_t ch = (w == 16384) ? 16384u : 720u;
        int32_t strip_h = HYD_CSD_TITLE_H + (int32_t)ch + HYD_CSD_BORDER;
        if (strip_h > (int32_t)HYD_CSD_MAX_BUF_W) strip_h = (int32_t)HYD_CSD_MAX_BUF_W;
        assert(hyd_csd_hit_border(HYD_CSD_LEFT, (uint32_t)w, ch, 1, 2, 0) == HYD_CSD_EDGE_TOP_LEFT);
        assert(hyd_csd_hit_border(HYD_CSD_LEFT, (uint32_t)w, ch, 1, strip_h / 2, 0) == HYD_CSD_EDGE_LEFT);
        assert(hyd_csd_hit_border(HYD_CSD_LEFT, (uint32_t)w, ch, 1, strip_h - 1, 0) == HYD_CSD_EDGE_BOTTOM_LEFT);
        assert(hyd_csd_hit_border(HYD_CSD_LEFT, (uint32_t)w, ch, 1, strip_h, 0) == HYD_CSD_EDGE_NONE);
        assert(hyd_csd_hit_border(HYD_CSD_RIGHT, (uint32_t)w, ch, 1, 2, 0) == HYD_CSD_EDGE_TOP_RIGHT);
        assert(hyd_csd_hit_border(HYD_CSD_RIGHT, (uint32_t)w, ch, 1, strip_h / 2, 0) == HYD_CSD_EDGE_RIGHT);
        assert(hyd_csd_hit_border(HYD_CSD_RIGHT, (uint32_t)w, ch, 1, strip_h - 1, 0) == HYD_CSD_EDGE_BOTTOM_RIGHT);
        assert(hyd_csd_hit_border(HYD_CSD_RIGHT, (uint32_t)w, ch, 1, strip_h, 0) == HYD_CSD_EDGE_NONE);
        if (ch == 16384u) {
            assert(strip_h == (int32_t)HYD_CSD_MAX_BUF_W);
            assert(hyd_csd_hit_border(HYD_CSD_LEFT, (uint32_t)w, ch, 1, (int32_t)HYD_CSD_MAX_BUF_W - 1, 0) == HYD_CSD_EDGE_BOTTOM_LEFT);
            assert(hyd_csd_hit_border(HYD_CSD_LEFT, (uint32_t)w, ch, 1, (int32_t)HYD_CSD_MAX_BUF_W, 0) == HYD_CSD_EDGE_NONE);
            assert(hyd_csd_hit_border(HYD_CSD_RIGHT, (uint32_t)w, ch, 1, (int32_t)HYD_CSD_MAX_BUF_W, 0) == HYD_CSD_EDGE_NONE);
        }
        assert(hyd_csd_hit_border(HYD_CSD_BOTTOM, (uint32_t)w, ch, 2, 1, 0) == HYD_CSD_EDGE_BOTTOM_LEFT);
        assert(hyd_csd_hit_border(HYD_CSD_BOTTOM, (uint32_t)w, ch, w / 2, 1, 0) == HYD_CSD_EDGE_BOTTOM);
        assert(hyd_csd_hit_border(HYD_CSD_BOTTOM, (uint32_t)w, ch, w - 2, 1, 0) == HYD_CSD_EDGE_BOTTOM_RIGHT);
        assert(hyd_csd_hit_border(HYD_CSD_BOTTOM, (uint32_t)w, ch, w / 2, 1, 1) == HYD_CSD_EDGE_NONE);
    }

    /* Degenerate narrow widths reject buttons that don't fit. */
    HydCsdRect r;
    assert(hyd_csd_button_rect(0, HYD_CSD_BTN_CLOSE, &r) == 0);
    assert(hyd_csd_button_rect(50, HYD_CSD_BTN_MAX, &r) == 0);
    assert(hyd_csd_button_rect(90, HYD_CSD_BTN_MIN, &r) == 0);
}

static void test_touch_slot_isolation(void) {
    HydTouchSlot slots[HYD_TOUCH_SLOT_CAP];
    memset(slots, 0, sizeof(slots));

    /* B5: CSD touch-down ignored -> motion ignored -> unmatched up ignored. */
    assert(hyd_touch_slot_down(slots, 0, 7, 100, 10) == 0);
    assert(hyd_touch_slot_find(slots, 7) == -1);
    assert(hyd_touch_slot_motion(slots, 7, 120, 40) == 0);
    assert(hyd_touch_slot_find(slots, 7) == -1);
    int32_t ox = 999, oy = 999;
    assert(hyd_touch_slot_up(slots, 7, &ox, &oy) == 0);
    assert(ox == 0 && oy == 0);

    /* Normal content touch lifecycle. */
    assert(hyd_touch_slot_down(slots, 1, 1, 10, 20) == 1);
    assert(hyd_touch_slot_find(slots, 1) >= 0);
    assert(hyd_touch_slot_motion(slots, 1, 30, 40) == 1);
    assert(hyd_touch_slot_up(slots, 1, &ox, &oy) == 1);
    assert(ox == 30 && oy == 40);
    assert(hyd_touch_slot_up(slots, 1, &ox, &oy) == 0);

    /* Mixed concurrent CSD + content touches remain 100% isolated. */
    assert(hyd_touch_slot_down(slots, 1, 10, 50, 60) == 1);
    assert(hyd_touch_slot_down(slots, 0, 20, 5, 5) == 0);
    assert(hyd_touch_slot_down(slots, 1, 30, 70, 80) == 1);
    assert(hyd_touch_slot_motion(slots, 20, 15, 25) == 0);
    assert(hyd_touch_slot_motion(slots, 10, 55, 65) == 1);
    assert(hyd_touch_slot_up(slots, 20, &ox, &oy) == 0);
    assert(hyd_touch_slot_up(slots, 10, &ox, &oy) == 1);
    assert(ox == 55 && oy == 65);
    assert(hyd_touch_slot_up(slots, 30, &ox, &oy) == 1);
    assert(ox == 70 && oy == 80);

    /* Table capacity enforcement + cancel_all cleanup. */
    for (int32_t i = 0; i < (int32_t)HYD_TOUCH_SLOT_CAP; i++) {
        assert(hyd_touch_slot_down(slots, 1, i + 100, i, i * 2) == 1);
    }
    assert(hyd_touch_slot_down(slots, 1, 999, 1, 2) == 0);
    HydTouchSlot cancelled[HYD_TOUCH_SLOT_CAP];
    memset(cancelled, 0, sizeof(cancelled));
    uint32_t n = hyd_touch_slot_cancel_all(slots, cancelled, HYD_TOUCH_SLOT_CAP);
    assert(n == HYD_TOUCH_SLOT_CAP);
    assert(hyd_touch_slot_find(slots, 100) == -1);
    assert(hyd_touch_slot_motion(slots, 100, 1, 1) == 0);
    assert(hyd_touch_slot_up(slots, 100, &ox, &oy) == 0);
    assert(hyd_touch_slot_down(slots, 1, 999, 9, 8) == 1);
    assert(hyd_touch_slot_up(slots, 999, &ox, &oy) == 1);
    assert(ox == 9 && oy == 8);
}

int main(void) {
    test_font_and_utf8();
    test_titlebar_render_and_ellipsis();
    test_border_render();
    test_scale_and_ultrawide_alignment();
    test_configure_content_size();
    test_hit_testing_across_widths();
    test_touch_slot_isolation();
    printf("PASS: test_wl_csd\n");
    return 0;
}
