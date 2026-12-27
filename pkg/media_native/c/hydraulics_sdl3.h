#ifndef HYDRAULICS_SDL3_H
#define HYDRAULICS_SDL3_H

#include <stdint.h>
#include "hydraulics_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Dynamically loads libSDL3.so.0 (Linux) or libSDL3.dylib (macOS) and returns
 * the packed SDL3 version (major*1000000 + minor*1000 + micro, >= 3002000 for
 * SDL 3.2+), or 0 if SDL3 is unavailable. */
int32_t hyd_sdl3_probe_version(void);

/* Returns 1 if libSDL3 is currently dynamically loaded in this process by the
 * SDL3 window backend, or 0 otherwise. Never triggers dlopen(). */
int32_t hyd_sdl3_is_loaded(void);

/* Initializes SDL_INIT_VIDEO | SDL_INIT_GAMEPAD (gamepad best-effort), creates
 * a resizable HiDPI window and renderer, enables text input, and writes
 * HYD_PRESENT_SDL3 to out_present_backend if non-NULL. Returns a non-zero
 * opaque handle on success, or 0 on failure. */
uint64_t hyd_sdl3_open(const char *title, uint32_t width, uint32_t height,
                       uint32_t *out_present_backend);

/* Same as hyd_sdl3_open(), creating a borderless window when borderless is
 * non-zero. Returns a non-zero opaque handle on success, or 0 on failure. */
uint64_t hyd_sdl3_open_ex(const char *title, uint32_t width, uint32_t height,
                          uint32_t borderless, uint32_t *out_present_backend);

/* Initializes SDL_INIT_VIDEO | SDL_INIT_GAMEPAD (gamepad best-effort), creates
 * a hidden resizable HiDPI placeholder window (borderless when non-zero) and
 * its renderer so GPU/Metal setup overlaps startup. Does not show the window
 * or start text input until hyd_sdl3_map() is called. Writes HYD_PRESENT_SDL3
 * to out_present_backend if non-NULL. Returns a non-zero opaque handle on
 * success, or 0 on failure. */
uint64_t hyd_sdl3_prepare(uint32_t borderless, uint32_t *out_present_backend);

/* Same as hyd_sdl3_prepare(), pre-sizing the hidden window to (width x height)
 * when non-zero to avoid a Metal/GPU drawable resize on first map. */
uint64_t hyd_sdl3_prepare_sized(uint32_t width, uint32_t height,
                                uint32_t borderless,
                                uint32_t *out_present_backend);

/* Updates title and size on a prepared SDL3 window, shows and raises it,
 * starts text input, and marks it mapped so events are emitted.
 * Returns 0 on success, -1 for invalid handle, -2 for invalid args or already
 * mapped, or -3 on SDL failure. */
int32_t hyd_sdl3_map(uint64_t handle, const char *title, uint32_t width, uint32_t height);

/* Uploads and presents a BGRA8 frame using a persistent streaming SDL_Texture
 * (SDL_PIXELFORMAT_ARGB8888), recreating the texture only when width or height
 * changes. Draws centered with aspect preservation over a black clear and
 * writes timing/backend metadata to out_metrics when non-NULL.
 * Returns 0 on success or a negative error code on failure. */
int32_t hyd_sdl3_present_bgra(uint64_t handle, const uint8_t *bgra,
                              uint32_t width, uint32_t height, uint32_t stride,
                              HydFrameMetrics *out_metrics);

/* Fetches the latest decoded BGRA8 frame directly from a hydraulics video
 * decoder handle (vdec_handle) and presents it without copying through Blood.
 * Returns 0 on success or a negative error code on failure. */
int32_t hyd_sdl3_present_decoder_frame(uint64_t handle, uint64_t vdec_handle,
                                       HydFrameMetrics *out_metrics);

/* Sets the window icon from tightly-packed RGBA8 pixels (stride = width * 4).
 * Returns 0 on success or a negative error code on failure. */
int32_t hyd_sdl3_set_icon_rgba(uint64_t handle, const uint8_t *rgba,
                               uint32_t width, uint32_t height);

/* Polls pending SDL events and translates up to max_events into out_events.
 * Returns the number of events written (>= 0), or a negative error code if
 * handle is invalid. */
int32_t hyd_sdl3_poll_events(uint64_t handle, HydInputEvent *out_events,
                             uint32_t max_events);

/* Returns 1 when the window is currently minimized, hidden, or occluded,
 * or 0 otherwise (including invalid or zero handles). */
int32_t hyd_sdl3_is_suspended(uint64_t handle);

/* Updates the UTF-8 window title. Returns 0 on success or negative on error. */
int32_t hyd_sdl3_set_title(uint64_t handle, const char *title);

/* Raises the window above other windows and requests input focus.
 * Returns 0 on success or negative on error. */
int32_t hyd_sdl3_raise_window(uint64_t handle);

/* Toggles fullscreen mode (non-zero enables). Returns 0 or negative on error. */
int32_t hyd_sdl3_set_fullscreen(uint64_t handle, int32_t fullscreen);

/* Toggles relative mouse mode (non-zero enables). Returns 0 or negative. */
int32_t hyd_sdl3_set_relative_mouse(uint64_t handle, int32_t enabled);

/* Sets client-side D4 orientation (0..7 matching hydraulics.core.Orientation).
 * Returns 0 on success, -2 for invalid orientation, -1 for invalid handle. */
int32_t hyd_sdl3_set_orientation(uint64_t handle, uint32_t orientation);

/* Pops the next dropped UTF-8 file path from the window's drop queue.
 * Returns byte length written (> 0), 0 if empty, or negative on error. */
int32_t hyd_sdl3_pop_drop_path(uint64_t handle, uint8_t *out_buf, uint32_t cap);

/* Reads UTF-8 clipboard text into out_buf (up to cap - 1 bytes plus NUL when
 * cap > 0, never splitting a UTF-8 codepoint). Returns byte length copied
 * (>= 0), or a negative error code on failure. */
int32_t hyd_sdl3_get_clipboard(uint64_t handle, uint8_t *out_buf, uint32_t cap);

/* Writes UTF-8 text to the system clipboard. Returns 0 or negative on error. */
int32_t hyd_sdl3_set_clipboard(uint64_t handle, const char *text);

/* Closes and frees all resources associated with handle. Safe on handle == 0
 * or any invalid/already-closed handle. */
void hyd_sdl3_close(uint64_t handle);

#ifdef __cplusplus
}
#endif

#endif
