#include "hydraulics_wl_csd.h"

#include <limits.h>
#include <string.h>

/* Compact 5x7 column-major ASCII font (0x20..0x7E, 475 bytes, bit 0 = top row). */
static const uint8_t g_hyd_csd_font_5x7[95][5] = {
    {0x00, 0x00, 0x00, 0x00, 0x00}, /* 0x20 ' ' */
    {0x00, 0x00, 0x5F, 0x00, 0x00}, /* 0x21 '!' */
    {0x00, 0x07, 0x00, 0x07, 0x00}, /* 0x22 '"' */
    {0x14, 0x7F, 0x14, 0x7F, 0x14}, /* 0x23 '#' */
    {0x24, 0x2A, 0x7F, 0x2A, 0x12}, /* 0x24 '$' */
    {0x23, 0x13, 0x08, 0x64, 0x62}, /* 0x25 '%' */
    {0x36, 0x49, 0x55, 0x22, 0x50}, /* 0x26 '&' */
    {0x00, 0x05, 0x03, 0x00, 0x00}, /* 0x27 '\'' */
    {0x00, 0x1C, 0x22, 0x41, 0x00}, /* 0x28 '(' */
    {0x00, 0x41, 0x22, 0x1C, 0x00}, /* 0x29 ')' */
    {0x08, 0x2A, 0x1C, 0x2A, 0x08}, /* 0x2A '*' */
    {0x08, 0x08, 0x3E, 0x08, 0x08}, /* 0x2B '+' */
    {0x00, 0x50, 0x30, 0x00, 0x00}, /* 0x2C ',' */
    {0x08, 0x08, 0x08, 0x08, 0x08}, /* 0x2D '-' */
    {0x00, 0x60, 0x60, 0x00, 0x00}, /* 0x2E '.' */
    {0x20, 0x10, 0x08, 0x04, 0x02}, /* 0x2F '/' */
    {0x3E, 0x51, 0x49, 0x45, 0x3E}, /* 0x30 '0' */
    {0x00, 0x42, 0x7F, 0x40, 0x00}, /* 0x31 '1' */
    {0x42, 0x61, 0x51, 0x49, 0x46}, /* 0x32 '2' */
    {0x21, 0x41, 0x45, 0x4B, 0x31}, /* 0x33 '3' */
    {0x18, 0x14, 0x12, 0x7F, 0x10}, /* 0x34 '4' */
    {0x27, 0x45, 0x45, 0x45, 0x39}, /* 0x35 '5' */
    {0x3C, 0x4A, 0x49, 0x49, 0x30}, /* 0x36 '6' */
    {0x01, 0x71, 0x09, 0x05, 0x03}, /* 0x37 '7' */
    {0x36, 0x49, 0x49, 0x49, 0x36}, /* 0x38 '8' */
    {0x06, 0x49, 0x49, 0x29, 0x1E}, /* 0x39 '9' */
    {0x00, 0x36, 0x36, 0x00, 0x00}, /* 0x3A ':' */
    {0x00, 0x56, 0x36, 0x00, 0x00}, /* 0x3B ';' */
    {0x00, 0x08, 0x14, 0x22, 0x41}, /* 0x3C '<' */
    {0x14, 0x14, 0x14, 0x14, 0x14}, /* 0x3D '=' */
    {0x41, 0x22, 0x14, 0x08, 0x00}, /* 0x3E '>' */
    {0x02, 0x01, 0x51, 0x09, 0x06}, /* 0x3F '?' */
    {0x32, 0x49, 0x79, 0x41, 0x3E}, /* 0x40 '@' */
    {0x7E, 0x11, 0x11, 0x11, 0x7E}, /* 0x41 'A' */
    {0x7F, 0x49, 0x49, 0x49, 0x36}, /* 0x42 'B' */
    {0x3E, 0x41, 0x41, 0x41, 0x22}, /* 0x43 'C' */
    {0x7F, 0x41, 0x41, 0x22, 0x1C}, /* 0x44 'D' */
    {0x7F, 0x49, 0x49, 0x49, 0x41}, /* 0x45 'E' */
    {0x7F, 0x09, 0x09, 0x01, 0x01}, /* 0x46 'F' */
    {0x3E, 0x41, 0x41, 0x51, 0x32}, /* 0x47 'G' */
    {0x7F, 0x08, 0x08, 0x08, 0x7F}, /* 0x48 'H' */
    {0x00, 0x41, 0x7F, 0x41, 0x00}, /* 0x49 'I' */
    {0x20, 0x40, 0x41, 0x3F, 0x01}, /* 0x4A 'J' */
    {0x7F, 0x08, 0x14, 0x22, 0x41}, /* 0x4B 'K' */
    {0x7F, 0x40, 0x40, 0x40, 0x40}, /* 0x4C 'L' */
    {0x7F, 0x02, 0x04, 0x02, 0x7F}, /* 0x4D 'M' */
    {0x7F, 0x04, 0x08, 0x10, 0x7F}, /* 0x4E 'N' */
    {0x3E, 0x41, 0x41, 0x41, 0x3E}, /* 0x4F 'O' */
    {0x7F, 0x09, 0x09, 0x09, 0x06}, /* 0x50 'P' */
    {0x3E, 0x41, 0x51, 0x21, 0x5E}, /* 0x51 'Q' */
    {0x7F, 0x09, 0x19, 0x29, 0x46}, /* 0x52 'R' */
    {0x46, 0x49, 0x49, 0x49, 0x31}, /* 0x53 'S' */
    {0x01, 0x01, 0x7F, 0x01, 0x01}, /* 0x54 'T' */
    {0x3F, 0x40, 0x40, 0x40, 0x3F}, /* 0x55 'U' */
    {0x1F, 0x20, 0x40, 0x20, 0x1F}, /* 0x56 'V' */
    {0x7F, 0x20, 0x18, 0x20, 0x7F}, /* 0x57 'W' */
    {0x63, 0x14, 0x08, 0x14, 0x63}, /* 0x58 'X' */
    {0x03, 0x04, 0x78, 0x04, 0x03}, /* 0x59 'Y' */
    {0x61, 0x51, 0x49, 0x45, 0x43}, /* 0x5A 'Z' */
    {0x00, 0x00, 0x7F, 0x41, 0x41}, /* 0x5B '[' */
    {0x02, 0x04, 0x08, 0x10, 0x20}, /* 0x5C '\\' */
    {0x41, 0x41, 0x7F, 0x00, 0x00}, /* 0x5D ']' */
    {0x04, 0x02, 0x01, 0x02, 0x04}, /* 0x5E '^' */
    {0x40, 0x40, 0x40, 0x40, 0x40}, /* 0x5F '_' */
    {0x00, 0x01, 0x02, 0x04, 0x00}, /* 0x60 '`' */
    {0x20, 0x54, 0x54, 0x54, 0x78}, /* 0x61 'a' */
    {0x7F, 0x48, 0x44, 0x44, 0x38}, /* 0x62 'b' */
    {0x38, 0x44, 0x44, 0x44, 0x20}, /* 0x63 'c' */
    {0x38, 0x44, 0x44, 0x48, 0x7F}, /* 0x64 'd' */
    {0x38, 0x54, 0x54, 0x54, 0x18}, /* 0x65 'e' */
    {0x08, 0x7E, 0x09, 0x01, 0x02}, /* 0x66 'f' */
    {0x08, 0x54, 0x54, 0x54, 0x3C}, /* 0x67 'g' */
    {0x7F, 0x08, 0x04, 0x04, 0x78}, /* 0x68 'h' */
    {0x00, 0x44, 0x7D, 0x40, 0x00}, /* 0x69 'i' */
    {0x20, 0x40, 0x44, 0x3D, 0x00}, /* 0x6A 'j' */
    {0x00, 0x7F, 0x10, 0x28, 0x44}, /* 0x6B 'k' */
    {0x00, 0x41, 0x7F, 0x40, 0x00}, /* 0x6C 'l' */
    {0x7C, 0x04, 0x18, 0x04, 0x78}, /* 0x6D 'm' */
    {0x7C, 0x08, 0x04, 0x04, 0x78}, /* 0x6E 'n' */
    {0x38, 0x44, 0x44, 0x44, 0x38}, /* 0x6F 'o' */
    {0x7C, 0x14, 0x14, 0x14, 0x08}, /* 0x70 'p' */
    {0x08, 0x14, 0x14, 0x18, 0x7C}, /* 0x71 'q' */
    {0x7C, 0x08, 0x04, 0x04, 0x08}, /* 0x72 'r' */
    {0x48, 0x54, 0x54, 0x54, 0x20}, /* 0x73 's' */
    {0x04, 0x3F, 0x44, 0x40, 0x20}, /* 0x74 't' */
    {0x3C, 0x40, 0x40, 0x20, 0x7C}, /* 0x75 'u' */
    {0x1C, 0x20, 0x40, 0x20, 0x1C}, /* 0x76 'v' */
    {0x3C, 0x40, 0x30, 0x40, 0x3C}, /* 0x77 'w' */
    {0x44, 0x28, 0x10, 0x28, 0x44}, /* 0x78 'x' */
    {0x0C, 0x50, 0x50, 0x50, 0x3C}, /* 0x79 'y' */
    {0x44, 0x64, 0x54, 0x4C, 0x44}, /* 0x7A 'z' */
    {0x00, 0x08, 0x36, 0x41, 0x00}, /* 0x7B '{' */
    {0x00, 0x00, 0x7F, 0x00, 0x00}, /* 0x7C '|' */
    {0x00, 0x41, 0x36, 0x08, 0x00}, /* 0x7D '}' */
    {0x08, 0x08, 0x2A, 0x1C, 0x08}, /* 0x7E '~' */
};

const uint8_t *hyd_csd_glyph_5x7(char ch) {
    unsigned char u = (unsigned char)ch;
    if (u < 0x20u || u > 0x7Eu) {
        return NULL;
    }
    return g_hyd_csd_font_5x7[u - 0x20u];
}

int32_t hyd_csd_compute_scale(int has_frac, uint32_t scale_120, int32_t output_scale) {
    int32_t s = 1;
    if (has_frac && scale_120 > 0u) {
        s = (int32_t)((scale_120 + 119u) / 120u);
    } else if (output_scale > 0) {
        s = output_scale;
    }
    if (s < 1) s = 1;
    if (s > 3) s = 3;
    return s;
}

int32_t hyd_csd_effective_scale(
    uint32_t logical_w,
    uint32_t logical_h,
    int32_t wanted_scale,
    int32_t max_surface_scale) {
    int32_t s = wanted_scale;
    if (s > max_surface_scale) s = max_surface_scale;
    if (s < 1) s = 1;
    while (s > 1 &&
           ((uint64_t)logical_w * (uint64_t)s > HYD_CSD_MAX_BUF_W ||
            (uint64_t)logical_h * (uint64_t)s > HYD_CSD_MAX_BUF_W)) {
        s--;
    }
    return s;
}

void hyd_csd_configure_content_size(
    uint32_t cfg_w,
    uint32_t cfg_h,
    int csd_active,
    int fullscreen,
    uint32_t *out_w,
    uint32_t *out_h) {
    uint32_t cw = cfg_w;
    uint32_t ch = cfg_h;
    if (csd_active && !fullscreen) {
        if (cw < HYD_CSD_CFG_MIN_DIM) cw = HYD_CSD_CFG_MIN_DIM;
        if (ch > (uint32_t)HYD_CSD_TITLE_H) {
            ch -= (uint32_t)HYD_CSD_TITLE_H;
        } else {
            ch = HYD_CSD_CFG_MIN_DIM;
        }
        if (ch < HYD_CSD_CFG_MIN_DIM) ch = HYD_CSD_CFG_MIN_DIM;
    } else if (csd_active) {
        if (cw < HYD_CSD_CFG_MIN_DIM) cw = HYD_CSD_CFG_MIN_DIM;
        if (ch < HYD_CSD_CFG_MIN_DIM) ch = HYD_CSD_CFG_MIN_DIM;
    }
    if (cw > HYD_CSD_MAX_DIM) cw = HYD_CSD_MAX_DIM;
    if (ch > HYD_CSD_MAX_DIM) ch = HYD_CSD_MAX_DIM;
    *out_w = cw;
    *out_h = ch;
}

int hyd_csd_button_rect(int32_t title_w, int btn, HydCsdRect *out) {
    int slot = -1;
    if (btn == HYD_CSD_BTN_CLOSE) slot = 0;
    else if (btn == HYD_CSD_BTN_MAX) slot = 1;
    else if (btn == HYD_CSD_BTN_MIN) slot = 2;
    if (out == NULL) {
        return 0;
    }
    if (slot < 0 || title_w <= 0) {
        out->x0 = 0;
        out->y0 = 0;
        out->x1 = 0;
        out->y1 = 0;
        return 0;
    }
    int32_t x1 = title_w - HYD_CSD_BTN_PAD_R - slot * (HYD_CSD_BTN_W + HYD_CSD_BTN_GAP);
    int32_t x0 = x1 - HYD_CSD_BTN_W;
    if (x0 < 0 || x1 > title_w || x0 >= x1) {
        out->x0 = 0;
        out->y0 = 0;
        out->x1 = 0;
        out->y1 = 0;
        return 0;
    }
    out->x0 = x0;
    out->y0 = 0;
    out->x1 = x1;
    out->y1 = HYD_CSD_BTN_H;
    return 1;
}

int hyd_csd_hit_titlebar(
    int32_t title_w,
    int32_t x,
    int32_t y,
    int maximized,
    uint32_t *out_edge) {
    if (out_edge != NULL) *out_edge = HYD_CSD_EDGE_NONE;
    if (title_w <= 0 || x < 0 || x >= title_w || y < 0 || y >= HYD_CSD_TITLE_H) {
        return HYD_CSD_HIT_NONE;
    }
    if (!maximized && y < HYD_CSD_TOP_RESIZE_H) {
        uint32_t edge = HYD_CSD_EDGE_TOP;
        if (x < HYD_CSD_CORNER_W) {
            edge = HYD_CSD_EDGE_TOP_LEFT;
        } else if (x >= title_w - HYD_CSD_CORNER_W) {
            edge = HYD_CSD_EDGE_TOP_RIGHT;
        }
        if (out_edge != NULL) *out_edge = edge;
        return HYD_CSD_HIT_RESIZE;
    }
    static const int k_btns[3] = { HYD_CSD_BTN_CLOSE, HYD_CSD_BTN_MAX, HYD_CSD_BTN_MIN };
    static const int k_hits[3] = { HYD_CSD_HIT_CLOSE, HYD_CSD_HIT_MAX, HYD_CSD_HIT_MIN };
    for (int i = 0; i < 3; i++) {
        HydCsdRect r;
        if (hyd_csd_button_rect(title_w, k_btns[i], &r) &&
            x >= r.x0 && x < r.x1 && y >= r.y0 && y < r.y1) {
            return k_hits[i];
        }
    }
    return HYD_CSD_HIT_DRAG;
}

uint32_t hyd_csd_hit_border(
    int part,
    uint32_t content_w,
    uint32_t content_h,
    int32_t x,
    int32_t y,
    int maximized) {
    if (maximized || x < 0 || y < 0) {
        return HYD_CSD_EDGE_NONE;
    }
    int64_t strip_h64 = (int64_t)HYD_CSD_TITLE_H + (int64_t)content_h + (int64_t)HYD_CSD_BORDER;
    if (strip_h64 > (int64_t)HYD_CSD_MAX_BUF_W) {
        strip_h64 = (int64_t)HYD_CSD_MAX_BUF_W;
    }
    int32_t strip_h = (int32_t)strip_h64;
    if (part == HYD_CSD_LEFT) {
        if (x >= HYD_CSD_BORDER || y >= strip_h) return HYD_CSD_EDGE_NONE;
        if (y < HYD_CSD_CORNER_W) return HYD_CSD_EDGE_TOP_LEFT;
        if (y >= strip_h - HYD_CSD_CORNER_W) return HYD_CSD_EDGE_BOTTOM_LEFT;
        return HYD_CSD_EDGE_LEFT;
    }
    if (part == HYD_CSD_RIGHT) {
        if (x >= HYD_CSD_BORDER || y >= strip_h) return HYD_CSD_EDGE_NONE;
        if (y < HYD_CSD_CORNER_W) return HYD_CSD_EDGE_TOP_RIGHT;
        if (y >= strip_h - HYD_CSD_CORNER_W) return HYD_CSD_EDGE_BOTTOM_RIGHT;
        return HYD_CSD_EDGE_RIGHT;
    }
    if (part == HYD_CSD_BOTTOM) {
        if ((uint32_t)x >= content_w || y >= HYD_CSD_BORDER) return HYD_CSD_EDGE_NONE;
        if (x < HYD_CSD_CORNER_W) return HYD_CSD_EDGE_BOTTOM_LEFT;
        if ((int64_t)x >= (int64_t)content_w - HYD_CSD_CORNER_W) {
            return HYD_CSD_EDGE_BOTTOM_RIGHT;
        }
        return HYD_CSD_EDGE_BOTTOM;
    }
    return HYD_CSD_EDGE_NONE;
}

static inline uint32_t hyd_csd_blend_px(uint32_t dst, uint32_t src, uint32_t alpha) {
    if (alpha == 0u) return dst;
    if (alpha >= 255u) return src;
    uint32_t inv = 255u - alpha;
    uint32_t sr = (src >> 16) & 0xFFu;
    uint32_t sg = (src >> 8) & 0xFFu;
    uint32_t sb = src & 0xFFu;
    uint32_t dr = (dst >> 16) & 0xFFu;
    uint32_t dg = (dst >> 8) & 0xFFu;
    uint32_t db = dst & 0xFFu;
    uint32_t r = (sr * alpha + dr * inv + 127u) / 255u;
    uint32_t g = (sg * alpha + dg * inv + 127u) / 255u;
    uint32_t b = (sb * alpha + db * inv + 127u) / 255u;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static void hyd_csd_fill_rect(
    uint32_t *px,
    int32_t buf_w,
    int32_t buf_h,
    int32_t stride_px,
    int32_t x0,
    int32_t y0,
    int32_t x1,
    int32_t y1,
    uint32_t color) {
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > buf_w) x1 = buf_w;
    if (y1 > buf_h) y1 = buf_h;
    for (int32_t y = y0; y < y1; y++) {
        uint32_t *row = px + (size_t)y * (size_t)stride_px;
        for (int32_t x = x0; x < x1; x++) {
            row[x] = color;
        }
    }
}

static uint32_t hyd_csd_isqrt_u32(uint32_t v) {
    uint32_t res = 0u;
    uint32_t bit = 1u << 30;
    while (bit > v) bit >>= 2;
    while (bit != 0u) {
        if (v >= res + bit) {
            v -= res + bit;
            res = (res >> 1) + bit;
        } else {
            res >>= 1;
        }
        bit >>= 2;
    }
    return res;
}

static void hyd_csd_fill_round_rect(
    uint32_t *px,
    int32_t buf_w,
    int32_t buf_h,
    int32_t stride_px,
    int32_t x0,
    int32_t y0,
    int32_t x1,
    int32_t y1,
    int32_t radius,
    uint32_t color) {
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > buf_w) x1 = buf_w;
    if (y1 > buf_h) y1 = buf_h;
    if (x0 >= x1 || y0 >= y1) return;
    int32_t rw = x1 - x0;
    int32_t rh = y1 - y0;
    if (radius > rw / 2) radius = rw / 2;
    if (radius > rh / 2) radius = rh / 2;
    if (radius <= 0) {
        hyd_csd_fill_rect(px, buf_w, buf_h, stride_px, x0, y0, x1, y1, color);
        return;
    }
    for (int32_t y = y0; y < y1; y++) {
        uint32_t *row = px + (size_t)y * (size_t)stride_px;
        int32_t dy = 0;
        if (y < y0 + radius) dy = (y0 + radius) - y;
        else if (y >= y1 - radius) dy = y - (y1 - radius - 1);
        for (int32_t x = x0; x < x1; x++) {
            int32_t dx = 0;
            if (x < x0 + radius) dx = (x0 + radius) - x;
            else if (x >= x1 - radius) dx = x - (x1 - radius - 1);
            if (dx == 0 || dy == 0) {
                row[x] = color;
            } else {
                uint32_t dist_q8 = hyd_csd_isqrt_u32(
                    (uint32_t)(dx * dx + dy * dy) * 65536u);
                int32_t rad_q8 = radius * 256;
                int32_t cov = rad_q8 + 128 - (int32_t)dist_q8;
                if (cov > 0) {
                    if (cov > 255) cov = 255;
                    row[x] = hyd_csd_blend_px(row[x], color, (uint32_t)cov);
                }
            }
        }
    }
}

uint32_t hyd_csd_title_to_ascii(const char *title, char *out, uint32_t out_cap) {
    if (out == NULL || out_cap == 0u) return 0u;
    if (title == NULL) {
        out[0] = '\0';
        return 0u;
    }
    uint32_t n = 0u;
    const uint8_t *p = (const uint8_t *)title;
    while (*p != '\0' && n + 1u < out_cap) {
        uint8_t c = *p++;
        if (c < 0x80u) {
            out[n++] = (c >= 0x20u && c <= 0x7Eu) ? (char)c : ' ';
        } else {
            while ((*p & 0xC0u) == 0x80u) p++;
            out[n++] = '?';
        }
    }
    out[n] = '\0';
    return n;
}

static void hyd_csd_draw_glyph(
    uint32_t *px,
    int32_t buf_w,
    int32_t buf_h,
    int32_t stride_px,
    int32_t gx,
    int32_t gy,
    int32_t scale,
    char ch,
    uint32_t color) {
    const uint8_t *cols = hyd_csd_glyph_5x7(ch);
    if (cols == NULL) return;
    for (int32_t c = 0; c < 5; c++) {
        uint8_t bits = cols[c];
        if (bits == 0u) continue;
        for (int32_t r = 0; r < 7; r++) {
            if ((bits & (1u << r)) != 0u) {
                int32_t x0 = gx + c * scale;
                int32_t y0 = gy + r * scale;
                hyd_csd_fill_rect(px, buf_w, buf_h, stride_px,
                                  x0, y0, x0 + scale, y0 + scale, color);
            }
        }
    }
}

void hyd_csd_render_titlebar(
    uint8_t *buf,
    uint32_t buf_w_u,
    uint32_t buf_h_u,
    uint32_t stride_bytes,
    int32_t logical_w,
    int32_t scale,
    int activated,
    int maximized,
    int hovered_btn,
    int pressed_btn,
    const char *title) {
    if (buf == NULL || buf_w_u == 0u || buf_h_u == 0u || scale < 1) return;
    if ((stride_bytes % 4u) != 0u || (uint64_t)stride_bytes < (uint64_t)buf_w_u * 4ull) return;
    if (buf_w_u > (uint32_t)INT32_MAX || buf_h_u > (uint32_t)INT32_MAX) return;
    int32_t bw = (int32_t)buf_w_u;
    int32_t bh = (int32_t)buf_h_u;
    int32_t spx = (int32_t)(stride_bytes / 4u);
    uint32_t *px = (uint32_t *)(void *)buf;

    uint32_t bg = activated ? HYD_CSD_COL_BG_ACTIVE : HYD_CSD_COL_BG_INACTIVE;
    uint32_t fg = activated ? HYD_CSD_COL_FG_ACTIVE : HYD_CSD_COL_FG_INACTIVE;
    hyd_csd_fill_rect(px, bw, bh, spx, 0, 0, bw, bh, bg);

    /* 1px top hairline when not maximized, and 1px bottom hairline separating video. */
    if (!maximized) {
        hyd_csd_fill_rect(px, bw, bh, spx, 0, 0, bw, 1, HYD_CSD_COL_HAIRLINE);
    }
    if (bh > 0) {
        hyd_csd_fill_rect(px, bw, bh, spx, 0, bh - 1, bw, bh, HYD_CSD_COL_HAIRLINE);
    }

    /* Buttons: Minimize, Maximize/Restore, Close. */
    int32_t leftmost_btn_x = logical_w;
    static const int k_btns[3] = { HYD_CSD_BTN_MIN, HYD_CSD_BTN_MAX, HYD_CSD_BTN_CLOSE };
    for (int i = 0; i < 3; i++) {
        int btn = k_btns[i];
        HydCsdRect r;
        if (!hyd_csd_button_rect(logical_w, btn, &r)) {
            continue;
        }
        if (r.x0 < leftmost_btn_x) leftmost_btn_x = r.x0;

        int is_hover = (hovered_btn == btn);
        int is_press = (pressed_btn == btn && is_hover);
        uint32_t gcol = fg;
        if (is_hover) {
            uint32_t pill = (btn == HYD_CSD_BTN_CLOSE)
                ? (is_press ? HYD_CSD_COL_CLOSE_PRESSED : HYD_CSD_COL_CLOSE_HOVER)
                : (is_press ? HYD_CSD_COL_BTN_PRESSED : HYD_CSD_COL_BTN_HOVER);
            if (btn == HYD_CSD_BTN_CLOSE) gcol = HYD_CSD_COL_FG_WHITE;
            hyd_csd_fill_round_rect(
                px, bw, bh, spx,
                (r.x0 + 2) * scale,
                4 * scale,
                (r.x1 - 2) * scale,
                (HYD_CSD_BTN_H - 4) * scale,
                4 * scale,
                pill);
        }

        int32_t cx = ((r.x0 + r.x1) * scale) / 2;
        int32_t cy = (HYD_CSD_BTN_H * scale) / 2;
        int32_t stroke = scale;

        if (btn == HYD_CSD_BTN_MIN) {
            int32_t half = 5 * scale;
            hyd_csd_fill_rect(px, bw, bh, spx,
                              cx - half, cy, cx + half, cy + stroke, gcol);
        } else if (btn == HYD_CSD_BTN_MAX) {
            if (!maximized) {
                int32_t sz = 9 * scale;
                int32_t x0 = cx - sz / 2;
                int32_t y0 = cy - sz / 2;
                int32_t x1 = x0 + sz;
                int32_t y1 = y0 + sz;
                hyd_csd_fill_rect(px, bw, bh, spx, x0, y0, x1, y0 + stroke, gcol);
                hyd_csd_fill_rect(px, bw, bh, spx, x0, y1 - stroke, x1, y1, gcol);
                hyd_csd_fill_rect(px, bw, bh, spx, x0, y0, x0 + stroke, y1, gcol);
                hyd_csd_fill_rect(px, bw, bh, spx, x1 - stroke, y0, x1, y1, gcol);
            } else {
                /* Restore double-square icon. */
                int32_t sz = 7 * scale;
                int32_t fx0 = cx - (sz / 2) - scale;
                int32_t fy0 = cy - (sz / 2) + scale;
                int32_t fx1 = fx0 + sz;
                int32_t fy1 = fy0 + sz;
                hyd_csd_fill_rect(px, bw, bh, spx, fx0, fy0, fx1, fy0 + stroke, gcol);
                hyd_csd_fill_rect(px, bw, bh, spx, fx0, fy1 - stroke, fx1, fy1, gcol);
                hyd_csd_fill_rect(px, bw, bh, spx, fx0, fy0, fx0 + stroke, fy1, gcol);
                hyd_csd_fill_rect(px, bw, bh, spx, fx1 - stroke, fy0, fx1, fy1, gcol);
                int32_t bx0 = fx0 + 2 * scale;
                int32_t by0 = fy0 - 2 * scale;
                int32_t bx1 = bx0 + sz;
                int32_t by1 = by0 + sz;
                hyd_csd_fill_rect(px, bw, bh, spx, bx0, by0, bx1, by0 + stroke, gcol);
                hyd_csd_fill_rect(px, bw, bh, spx, bx1 - stroke, by0, bx1, by1, gcol);
                hyd_csd_fill_rect(px, bw, bh, spx, bx0, by0, bx0 + stroke, fy0, gcol);
                hyd_csd_fill_rect(px, bw, bh, spx, fx1, by1 - stroke, bx1, by1, gcol);
            }
        } else if (btn == HYD_CSD_BTN_CLOSE) {
            /* Crisp anti-aliased 10x10 cross (Q8 fixed-point, zero libm). */
            int32_t half = 5 * scale;
            int32_t x0 = cx - half;
            int32_t y0 = cy - half;
            int32_t x1 = cx + half;
            int32_t y1 = cy + half;
            if (x0 < 0) x0 = 0;
            if (y0 < 0) y0 = 0;
            if (x1 > bw) x1 = bw;
            if (y1 > bh) y1 = bh;
            /* Half stroke width in Q8 = 0.65 * scale (keeps 1px crisp diagonal at 1x, 1.3px at 2x). */
            int32_t hw_q8 = (166 * scale);
            for (int32_t y = y0; y < y1; y++) {
                uint32_t *row = px + (size_t)y * (size_t)spx;
                int32_t dy = y - cy;
                for (int32_t x = x0; x < x1; x++) {
                    int32_t dx = x - cx;
                    int32_t a = dx - dy;
                    int32_t b = dx + dy;
                    if (a < 0) a = -a;
                    if (b < 0) b = -b;
                    int32_t m = a < b ? a : b;
                    /* m * (1/sqrt(2)) in Q8 ≈ m * 181 */
                    int32_t dist_q8 = m * 181;
                    int32_t cov = hw_q8 + 128 - dist_q8;
                    if (cov > 0) {
                        if (cov > 255) cov = 255;
                        row[x] = hyd_csd_blend_px(row[x], gcol, (uint32_t)cov);
                    }
                }
            }
        }
    }

    /* Left-aligned title with '...' ellipsis clipping before buttons. */
    int32_t avail_w = leftmost_btn_x - HYD_CSD_TITLE_PAD_L - 8;
    if (avail_w >= 6) {
        char ascii[HYD_CSD_TITLE_MAX];
        uint32_t tlen = hyd_csd_title_to_ascii(title, ascii, HYD_CSD_TITLE_MAX);
        int32_t max_chars = avail_w / 6;
        int32_t gy = (HYD_CSD_TITLE_H * scale - 7 * scale) / 2;
        int32_t gx = HYD_CSD_TITLE_PAD_L * scale;
        if ((int32_t)tlen <= max_chars) {
            for (uint32_t i = 0; i < tlen; i++) {
                hyd_csd_draw_glyph(px, bw, bh, spx, gx, gy, scale, ascii[i], fg);
                gx += 6 * scale;
            }
        } else if (max_chars >= 3) {
            int32_t prefix = max_chars - 3;
            for (int32_t i = 0; i < prefix; i++) {
                hyd_csd_draw_glyph(px, bw, bh, spx, gx, gy, scale, ascii[i], fg);
                gx += 6 * scale;
            }
            for (int32_t i = 0; i < 3; i++) {
                hyd_csd_draw_glyph(px, bw, bh, spx, gx, gy, scale, '.', fg);
                gx += 6 * scale;
            }
        }
    }
}

void hyd_csd_render_border(
    int part,
    uint8_t *buf,
    uint32_t buf_w_u,
    uint32_t buf_h_u,
    uint32_t stride_bytes,
    int32_t scale) {
    if (buf == NULL || buf_w_u == 0u || buf_h_u == 0u) return;
    if ((stride_bytes % 4u) != 0u || (uint64_t)stride_bytes < (uint64_t)buf_w_u * 4ull) return;
    if (buf_w_u > (uint32_t)INT32_MAX || buf_h_u > (uint32_t)INT32_MAX) return;
    if (scale < 1) scale = 1;
    int32_t bw = (int32_t)buf_w_u;
    int32_t bh = (int32_t)buf_h_u;
    int32_t spx = (int32_t)(stride_bytes / 4u);
    uint32_t *px = (uint32_t *)(void *)buf;
    memset(buf, 0, (size_t)stride_bytes * (size_t)buf_h_u);

    /* Subtle 1px inner frame hairline touching the window perimeter; outer strip stays transparent. */
    if (part == HYD_CSD_LEFT) {
        int32_t grab_px = HYD_CSD_BORDER * scale;
        int32_t y_end = (bh > grab_px) ? (bh - grab_px + 1) : bh;
        if (y_end > bh) y_end = bh;
        hyd_csd_fill_rect(px, bw, bh, spx, bw - 1, 0, bw, y_end, HYD_CSD_COL_HAIRLINE);
    } else if (part == HYD_CSD_RIGHT) {
        int32_t grab_px = HYD_CSD_BORDER * scale;
        int32_t y_end = (bh > grab_px) ? (bh - grab_px + 1) : bh;
        if (y_end > bh) y_end = bh;
        hyd_csd_fill_rect(px, bw, bh, spx, 0, 0, 1, y_end, HYD_CSD_COL_HAIRLINE);
    } else if (part == HYD_CSD_BOTTOM) {
        hyd_csd_fill_rect(px, bw, bh, spx, 0, 0, bw, 1, HYD_CSD_COL_HAIRLINE);
    }
}

/* -------------------------------------------------------------------------- */
/* Content-surface-only touch slot tracking (isolates CSD touches)            */
/* -------------------------------------------------------------------------- */

int hyd_touch_slot_find(const HydTouchSlot slots[HYD_TOUCH_SLOT_CAP], int32_t id) {
    if (slots == NULL) {
        return -1;
    }
    for (uint32_t i = 0; i < HYD_TOUCH_SLOT_CAP; i++) {
        if (slots[i].active && slots[i].id == id) {
            return (int)i;
        }
    }
    return -1;
}

int hyd_touch_slot_down(
    HydTouchSlot slots[HYD_TOUCH_SLOT_CAP],
    int is_content,
    int32_t id,
    int32_t x,
    int32_t y) {
    if (slots == NULL || !is_content) {
        return 0;
    }
    int existing = hyd_touch_slot_find(slots, id);
    if (existing >= 0) {
        slots[existing].x = x;
        slots[existing].y = y;
        return 1;
    }
    for (uint32_t i = 0; i < HYD_TOUCH_SLOT_CAP; i++) {
        if (!slots[i].active) {
            slots[i].active = 1;
            slots[i].id = id;
            slots[i].x = x;
            slots[i].y = y;
            return 1;
        }
    }
    return 0;
}

int hyd_touch_slot_motion(
    HydTouchSlot slots[HYD_TOUCH_SLOT_CAP],
    int32_t id,
    int32_t x,
    int32_t y) {
    int idx = hyd_touch_slot_find(slots, id);
    if (idx < 0) {
        return 0;
    }
    slots[idx].x = x;
    slots[idx].y = y;
    return 1;
}

int hyd_touch_slot_up(
    HydTouchSlot slots[HYD_TOUCH_SLOT_CAP],
    int32_t id,
    int32_t *out_x,
    int32_t *out_y) {
    if (out_x != NULL) *out_x = 0;
    if (out_y != NULL) *out_y = 0;
    int idx = hyd_touch_slot_find(slots, id);
    if (idx < 0) {
        return 0;
    }
    if (out_x != NULL) *out_x = slots[idx].x;
    if (out_y != NULL) *out_y = slots[idx].y;
    slots[idx].active = 0;
    slots[idx].id = 0;
    slots[idx].x = 0;
    slots[idx].y = 0;
    return 1;
}

uint32_t hyd_touch_slot_cancel_all(
    HydTouchSlot slots[HYD_TOUCH_SLOT_CAP],
    HydTouchSlot *out_cancelled,
    uint32_t cap) {
    if (slots == NULL) {
        return 0u;
    }
    uint32_t count = 0u;
    for (uint32_t i = 0; i < HYD_TOUCH_SLOT_CAP; i++) {
        if (slots[i].active) {
            if (out_cancelled != NULL && count < cap) {
                out_cancelled[count] = slots[i];
            }
            count++;
            slots[i].active = 0;
            slots[i].id = 0;
            slots[i].x = 0;
            slots[i].y = 0;
        }
    }
    return count;
}
