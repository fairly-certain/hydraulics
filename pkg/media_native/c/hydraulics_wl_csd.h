#ifndef HYDRAULICS_WL_CSD_H
#define HYDRAULICS_WL_CSD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HYD_CSD_MAX_DIM        16384u
#define HYD_CSD_TITLE_H        30
#define HYD_CSD_BORDER         5
#define HYD_CSD_MIN_CONTENT_W  160
#define HYD_CSD_MIN_CONTENT_H  120
#define HYD_CSD_CFG_MIN_DIM    64u
#define HYD_CSD_MAX_BUF_W      16384u
#define HYD_CSD_BTN_W          32
#define HYD_CSD_BTN_H          30
#define HYD_CSD_BTN_GAP        2
#define HYD_CSD_BTN_PAD_R      4
#define HYD_CSD_TITLE_PAD_L    12
#define HYD_CSD_TOP_RESIZE_H   5
#define HYD_CSD_CORNER_W       12
#define HYD_CSD_DBLCLICK_US    400000ull
#define HYD_CSD_TITLE_MAX      256u

#define HYD_CSD_COL_BG_ACTIVE     0xFF1E2025u
#define HYD_CSD_COL_BG_INACTIVE   0xFF282A30u
#define HYD_CSD_COL_HAIRLINE      0xFF32363Eu
#define HYD_CSD_COL_BTN_HOVER     0xFF343842u
#define HYD_CSD_COL_BTN_PRESSED   0xFF3E434Fu
#define HYD_CSD_COL_CLOSE_HOVER   0xFFC93B3Bu
#define HYD_CSD_COL_CLOSE_PRESSED 0xFFA82E2Eu
#define HYD_CSD_COL_FG_ACTIVE     0xFFE2E5ECu
#define HYD_CSD_COL_FG_INACTIVE   0xFF8C92A0u
#define HYD_CSD_COL_FG_WHITE      0xFFFFFFFFu

#define HYD_TOUCH_SLOT_CAP     16u

/* Resize edge values matching enum xdg_toplevel_resize_edge. */
enum HydCsdResizeEdge {
    HYD_CSD_EDGE_NONE         = 0u,
    HYD_CSD_EDGE_TOP          = 1u,
    HYD_CSD_EDGE_BOTTOM       = 2u,
    HYD_CSD_EDGE_LEFT         = 4u,
    HYD_CSD_EDGE_TOP_LEFT     = 5u,
    HYD_CSD_EDGE_BOTTOM_LEFT  = 6u,
    HYD_CSD_EDGE_RIGHT        = 8u,
    HYD_CSD_EDGE_TOP_RIGHT    = 9u,
    HYD_CSD_EDGE_BOTTOM_RIGHT = 10u,
};

enum HydCsdPartId {
    HYD_CSD_TOP = 0,
    HYD_CSD_LEFT = 1,
    HYD_CSD_RIGHT = 2,
    HYD_CSD_BOTTOM = 3,
    HYD_CSD_PART_COUNT = 4,
};

enum HydCsdBtn {
    HYD_CSD_BTN_NONE = 0,
    HYD_CSD_BTN_MIN = 1,
    HYD_CSD_BTN_MAX = 2,
    HYD_CSD_BTN_CLOSE = 3,
};

enum HydCsdHitKind {
    HYD_CSD_HIT_NONE = 0,
    HYD_CSD_HIT_DRAG = 1,
    HYD_CSD_HIT_RESIZE = 2,
    HYD_CSD_HIT_MIN = 3,
    HYD_CSD_HIT_MAX = 4,
    HYD_CSD_HIT_CLOSE = 5,
};

typedef struct HydCsdRect {
    int32_t x0;
    int32_t y0;
    int32_t x1;
    int32_t y1;
} HydCsdRect;

typedef struct HydTouchSlot {
    int active;
    int32_t id;
    int32_t x;
    int32_t y;
} HydTouchSlot;

/* Returns the 5 column bytes for printable ASCII (0x20..0x7E), or NULL. */
const uint8_t *hyd_csd_glyph_5x7(char ch);

/* Computes integer CSD render scale (1..3) from fractional or output scale. */
int32_t hyd_csd_compute_scale(int has_frac, uint32_t scale_120, int32_t output_scale);

/* Steps scale down so logical_w * scale and logical_h * scale stay within
 * HYD_CSD_MAX_BUF_W, preserving 1:1 button/hit-test alignment up to 16384px. */
int32_t hyd_csd_effective_scale(
    uint32_t logical_w,
    uint32_t logical_h,
    int32_t wanted_scale,
    int32_t max_surface_scale);

/* Converts an xdg_toplevel configure size into content dimensions, subtracting
 * HYD_CSD_TITLE_H when CSD is active and not fullscreen. */
void hyd_csd_configure_content_size(
    uint32_t cfg_w,
    uint32_t cfg_h,
    int csd_active,
    int fullscreen,
    uint32_t *out_w,
    uint32_t *out_h);

/* Computes the logical rect of a titlebar button (MIN, MAX, CLOSE). */
int hyd_csd_button_rect(int32_t title_w, int btn, HydCsdRect *out);

/* Hit-tests logical titlebar coordinates (0..title_w, 0..HYD_CSD_TITLE_H). */
int hyd_csd_hit_titlebar(
    int32_t title_w,
    int32_t x,
    int32_t y,
    int maximized,
    uint32_t *out_edge);

/* Hit-tests logical coordinates on a LEFT, RIGHT, or BOTTOM resize border strip. */
uint32_t hyd_csd_hit_border(
    int part,
    uint32_t content_w,
    uint32_t content_h,
    int32_t x,
    int32_t y,
    int maximized);

/* Sanitizes UTF-8 title bytes to printable ASCII for the 5x7 bitmap font. */
uint32_t hyd_csd_title_to_ascii(const char *title, char *out, uint32_t out_cap);

/* Renders the ARGB8888 CSD titlebar buffer. */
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
    const char *title);

/* Renders an ARGB8888 LEFT, RIGHT, or BOTTOM resize border strip. */
void hyd_csd_render_border(
    int part,
    uint8_t *buf,
    uint32_t buf_w_u,
    uint32_t buf_h_u,
    uint32_t stride_bytes,
    int32_t scale);

/* Pure touch-slot isolation helpers for content-only touch forwarding. */
int hyd_touch_slot_find(const HydTouchSlot slots[HYD_TOUCH_SLOT_CAP], int32_t id);
int hyd_touch_slot_down(
    HydTouchSlot slots[HYD_TOUCH_SLOT_CAP],
    int is_content,
    int32_t id,
    int32_t x,
    int32_t y);
int hyd_touch_slot_motion(
    HydTouchSlot slots[HYD_TOUCH_SLOT_CAP],
    int32_t id,
    int32_t x,
    int32_t y);
int hyd_touch_slot_up(
    HydTouchSlot slots[HYD_TOUCH_SLOT_CAP],
    int32_t id,
    int32_t *out_x,
    int32_t *out_y);
uint32_t hyd_touch_slot_cancel_all(
    HydTouchSlot slots[HYD_TOUCH_SLOT_CAP],
    HydTouchSlot *out_cancelled,
    uint32_t cap);

#ifdef __cplusplus
}
#endif

#endif
