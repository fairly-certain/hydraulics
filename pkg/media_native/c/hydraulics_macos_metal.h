#ifndef HYDRAULICS_MACOS_METAL_H
#define HYDRAULICS_MACOS_METAL_H

#include <stddef.h>
#include <stdint.h>
#include "hydraulics_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Returned by hyd_macos_win_present_vt_frame when nextDrawable is nil (frame skipped). */
#define HYD_METAL_PRESENT_SKIPPED   1

/* Distinct negative error codes returned by macOS VideoToolbox / Metal APIs. */
#define HYD_METAL_ERR_SESSION_INIT  (-10)
#define HYD_METAL_ERR_WRONG_THREAD  (-11)

/* Returns 1 if a native Metal device is available on macOS, or 0 otherwise. */
int32_t hyd_macos_metal_probe(void);

/* VideoToolbox hardware decoder (H.264 / H.265 Annex-B -> zero-copy CVPixelBuffer).
 * All hyd_macos_vt_* functions are mutex-protected and safe to call from any thread. */
uint64_t hyd_macos_vt_open(uint32_t codec_id);
int32_t hyd_macos_vt_decode_packet(uint64_t handle, const uint8_t *data, size_t len,
                                   int64_t pts_us, int32_t is_config,
                                   HydFrameMetrics *out_metrics);
int32_t hyd_macos_vt_reset(uint64_t handle);
int32_t hyd_macos_vt_snapshot_rgba(uint64_t handle, uint8_t *out_rgba, size_t out_cap,
                                   uint32_t *out_w, uint32_t *out_h);
void hyd_macos_vt_close(uint64_t handle);

/* Native Cocoa NSWindow + CAMetalLayer + CVMetalTextureCache zero-copy presenter.
 *
 * Thread ownership:
 * All hyd_macos_win_* AppKit/NSWindow/CAMetalLayer functions MUST be called on
 * the macOS main thread ([NSThread isMainThread]). Calling off the main thread
 * returns 0 for open/prepare functions and HYD_METAL_ERR_WRONG_THREAD (-11) for
 * status-returning functions. hyd_macos_win_close detaches the handle safely
 * and dispatches AppKit cleanup to the main queue if called off-thread. */
uint64_t hyd_macos_win_prepare_sized(uint32_t width, uint32_t height, uint32_t borderless,
                                     uint32_t *out_present_backend);
uint64_t hyd_macos_win_open_ex(const char *title, uint32_t width, uint32_t height,
                               uint32_t borderless, uint32_t *out_present_backend);
int32_t hyd_macos_win_map(uint64_t handle, const char *title, uint32_t width, uint32_t height);
int32_t hyd_macos_win_present_vt_frame(uint64_t win_handle, uint64_t vt_handle,
                                       HydFrameMetrics *out_metrics);
int32_t hyd_macos_win_set_icon_rgba(uint64_t handle, const uint8_t *rgba,
                                    uint32_t width, uint32_t height);
int32_t hyd_macos_win_poll_events(uint64_t handle, HydInputEvent *out_events, uint32_t max_events);
int32_t hyd_macos_win_is_suspended(uint64_t handle);
int32_t hyd_macos_win_set_title(uint64_t handle, const char *title);
int32_t hyd_macos_win_raise_window(uint64_t handle);
int32_t hyd_macos_win_set_fullscreen(uint64_t handle, int32_t fullscreen);
int32_t hyd_macos_win_set_relative_mouse(uint64_t handle, int32_t enabled);
int32_t hyd_macos_win_set_orientation(uint64_t handle, uint32_t orientation);
int32_t hyd_macos_win_pop_drop_path(uint64_t handle, uint8_t *out_buf, uint32_t cap);
int32_t hyd_macos_win_get_clipboard(uint64_t handle, uint8_t *out_buf, uint32_t cap);
int32_t hyd_macos_win_set_clipboard(uint64_t handle, const char *text);
void hyd_macos_win_close(uint64_t handle);

#ifdef HYD_TESTING
/* Test-only hook redirecting pasteboard access to an isolated NSPasteboard (NULL restores default). */
void hyd_macos_set_pasteboard_for_test(void *pb_ptr);
#endif

#ifdef __cplusplus
}
#endif

#endif
