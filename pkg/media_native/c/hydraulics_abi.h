#ifndef HYDRAULICS_ABI_H
#define HYDRAULICS_ABI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Unified host window & input event kinds shared by Wayland and SDL3 backends. */
enum HydEventKind {
    HYD_EV_NONE = 0,
    HYD_EV_QUIT = 1,
    HYD_EV_RESIZE = 2,
    HYD_EV_KEY_DOWN = 3,
    HYD_EV_KEY_UP = 4,
    HYD_EV_TEXT = 5,
    HYD_EV_MOUSE_DOWN = 6,
    HYD_EV_MOUSE_UP = 7,
    HYD_EV_MOUSE_MOVE = 8,
    HYD_EV_MOUSE_WHEEL = 9,
    HYD_EV_TOUCH_DOWN = 10,
    HYD_EV_TOUCH_UP = 11,
    HYD_EV_TOUCH_MOVE = 12,
    HYD_EV_FOCUS_IN = 13,
    HYD_EV_FOCUS_OUT = 14,
    HYD_EV_CLIPBOARD_CHANGED = 15,
    HYD_EV_GAMEPAD_ADDED = 16,
    HYD_EV_GAMEPAD_REMOVED = 17,
    HYD_EV_GAMEPAD_BUTTON = 18,
    HYD_EV_GAMEPAD_AXIS = 19,
    HYD_EV_DROP_FILE = 20,
};

/* Unified codec IDs matching scrcpy v5.2 wire protocol. */
#define HYD_CODEC_H264 0x68323634u
#define HYD_CODEC_H265 0x68323635u
#define HYD_CODEC_AV1  0x00617631u
#define HYD_CODEC_VP8  0x00767038u
#define HYD_CODEC_VP9  0x00767039u

/* Decode backend tags reported by the native decoder. */
enum HydDecBackend {
    HYD_DEC_NONE = 0,
    HYD_DEC_VULKAN_VIDEO = 1,
    HYD_DEC_VAAPI = 2,
    HYD_DEC_VIDEOTOOLBOX = 3,
    HYD_DEC_D3D11VA = 4,
    HYD_DEC_SOFTWARE = 5,
};

/* Present backend tags reported by the native window/renderer. */
enum HydPresentBackend {
    HYD_PRESENT_NONE = 0,
    HYD_PRESENT_VULKAN_WAYLAND = 1,
    HYD_PRESENT_WAYLAND_SHM = 2,
    HYD_PRESENT_SDL3 = 3,
    HYD_PRESENT_HEADLESS = 4,
    HYD_PRESENT_MACOS_METAL = 5,
};

typedef struct HydInputEvent {
    uint32_t kind;
    uint32_t code;      /* evdev/SDL scancode, mouse button, gamepad button/axis */
    uint32_t sym;       /* xkb keysym / SDL keycode / unicode scalar */
    uint32_t mods;      /* HOST_MOD_* bitmask */
    int32_t x;          /* pixel x or window width or relative dx */
    int32_t y;          /* pixel y or window height or relative dy */
    int32_t dx;         /* relative dx or wheel x (1/120 units) */
    int32_t dy;         /* relative dy or wheel y (1/120 units) */
    uint64_t pointer_id;/* touch finger id or gamepad id */
    uint32_t buttons;   /* mouse button mask */
    uint32_t flags;     /* bit0=repeat, bit1=relative, bit2=from_touch, bits8..15=clicks */
    float pressure;
    uint32_t text_len;
    uint8_t text[32];   /* UTF-8 text payload for HYD_EV_TEXT */
} HydInputEvent;

typedef struct HydVkCaps {
    uint32_t available;
    uint32_t has_video_decode_queue;
    uint32_t has_h264_decode;
    uint32_t has_h265_decode;
    uint32_t has_av1_decode;
    uint32_t has_vp9_decode;
    uint32_t has_ycbcr_sampler;
    uint32_t has_wayland_surface;
    uint32_t has_dmabuf_ext;
    uint32_t video_queue_family;
    uint32_t graphics_queue_family;
} HydVkCaps;

typedef struct HydFrameMetrics {
    uint32_t width;
    uint32_t height;
    uint32_t dec_backend;
    uint32_t present_backend;
    uint64_t decode_us;
    uint64_t upload_present_us;
    uint64_t frame_index;
} HydFrameMetrics;

#ifdef __cplusplus
}
#endif

#endif
