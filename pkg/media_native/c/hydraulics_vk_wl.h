#ifndef HYDRAULICS_VK_WL_H
#define HYDRAULICS_VK_WL_H

#include <stddef.h>
#include <stdint.h>
#include "hydraulics_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Vulkan Video capability probe (loads libvulkan.so.1 via dlopen). */
int32_t hyd_vk_probe_caps(HydVkCaps *out_caps);

/* Single-threaded startup hint: on Linux with known hardware DRM render nodes
 * and matching Vulkan ICD manifests, sets VK_LOADER_DRIVERS_SELECT (if no user
 * VK_DRIVER_FILES / VK_ICD_FILENAMES / VK_LOADER_DRIVERS_* override is set) so
 * libvulkan does not dlopen unused software/foreign ICDs (e.g. lavapipe/LLVM). */
void hyd_vk_prepare_loader_env(void);

/* Pure helper mapping DRM PCI vendor IDs to VK_LOADER_DRIVERS_SELECT globs.
 * Returns length written (>0), or 0 when empty/unrecognised/buffer too small. */
int32_t hyd_vk_build_driver_select(
    const uint32_t *vendors,
    size_t count,
    char *out,
    size_t out_cap);

/* Hardware video decoder backed by FFmpeg (Vulkan Video -> VA-API -> SW). */
uint64_t hyd_vdec_open(
    uint32_t codec_id,
    uint32_t requested_hwdec,
    uint32_t *out_active_backend);

int32_t hyd_vdec_decode_packet(
    uint64_t handle,
    const uint8_t *data,
    size_t len,
    int64_t pts_us,
    int32_t is_config,
    HydFrameMetrics *out_metrics);

/* Borrowed frame descriptor for direct-plane / zero-copy presentation.
 * kind:
 *   0 = unsupported (fall back to hyd_vdec_get_bgra)
 *   1 = NV12 planar (planes[0]=Y, planes[1]=UV)
 *   2 = YUV420P planar (planes[0]=Y, planes[1]=U, planes[2]=V)
 *   3 = macOS CVPixelBufferRef (cv_pixel_buffer holds the borrowed buffer)
 */
typedef struct HydRawFrame {
    uint32_t kind;
    uint32_t width;
    uint32_t height;
    int32_t full_range;
    int32_t bt709;
    uint32_t dec_backend;
    uint64_t frame_index;
    const uint8_t *planes[3];
    int32_t linesize[3];
    void *cv_pixel_buffer;
} HydRawFrame;

int32_t hyd_vdec_get_raw_frame(
    uint64_t handle,
    HydRawFrame *out_frame);

int32_t hyd_vdec_get_bgra(
    uint64_t handle,
    uint8_t **out_ptr,
    uint32_t *out_w,
    uint32_t *out_h,
    uint32_t *out_stride);

/* Snapshot the latest decoded frame into tightly packed RGBA8 (w * h * 4 bytes).
 * Returns 0 on success, -EAGAIN when no frame has been decoded yet, -ENOBUFS when
 * out_rgba is NULL or out_cap < w * h * 4 (still writes out_w/out_h), or a negative
 * errno code on invalid handle, transfer failure, or unsupported pixel format. */
int32_t hyd_dec_snapshot_rgba(
    uint64_t dec_handle,
    uint8_t *out_rgba,
    size_t out_cap,
    uint32_t *out_w,
    uint32_t *out_h);

int32_t hyd_vdec_reset(uint64_t handle);

void hyd_vdec_close(uint64_t handle);

/* Returns 1 if libavcodec/libavutil is currently dynamically loaded in this
 * process by the video decoder, or 0 otherwise. Never triggers dlopen(). */
int32_t hyd_vdec_is_ffmpeg_loaded(void);

/* Self-test verifying SIMD NV12/YUV420P->BGRA8 accuracy against scalar fallback. */
int32_t hyd_vdec_self_test_simd(void);

/* Self-test exercising Vulkan pipeline cache loading/validation/atomic saving in tmp_dir. */
int32_t hyd_vk_self_test_pipeline_cache(const char *tmp_dir);

/* Selects the xdg_wm_base version to bind (capped at v6 for SUSPENDED support). */
uint32_t hyd_wl_select_xdg_wm_base_version(uint32_t advertised);

/* Self-test exercising xdg_toplevel suspended state parsing and configure commit transitions. */
int32_t hyd_wl_self_test_suspended(void);

/* Native Wayland window & input host with Vulkan swapchain (wl_shm fallback). */
uint64_t hyd_wl_open(
    const char *title,
    uint32_t width,
    uint32_t height,
    uint32_t *out_present_backend);

uint64_t hyd_wl_open_ex(
    const char *title,
    uint32_t width,
    uint32_t height,
    int32_t borderless,
    uint32_t *out_present_backend);

/* Two-phase Wayland + Vulkan window creation for overlapped pre-warming.
 * Call hyd_wl_prepare_ex early (e.g. during server boot) without mapping any
 * visible window, then call hyd_wl_map once dimensions and title are known.
 * hyd_wl_close safely releases a prepared handle even if hyd_wl_map is never called. */
uint64_t hyd_wl_prepare_ex(
    int32_t borderless,
    uint32_t *out_present_backend);

int32_t hyd_wl_map(
    uint64_t handle,
    const char *title,
    uint32_t width,
    uint32_t height,
    uint32_t *out_present_backend);

int32_t hyd_wl_get_fd(uint64_t handle);

/* Returns 1 when the compositor reports the window suspended
 * (XDG_TOPLEVEL_STATE_SUSPENDED / LIBDECOR_WINDOW_STATE_SUSPENDED),
 * or 0 otherwise (including invalid or zero handles). */
int32_t hyd_wl_is_suspended(uint64_t handle);

int32_t hyd_wl_poll_events(
    uint64_t handle,
    HydInputEvent *out_events,
    uint32_t max_events);

int32_t hyd_wl_present_decoder_frame(
    uint64_t handle,
    uint64_t vdec_handle,
    HydFrameMetrics *out_metrics);

int32_t hyd_wl_set_title(uint64_t handle, const char *title);
int32_t hyd_wl_set_fullscreen(uint64_t handle, int32_t fullscreen);
int32_t hyd_wl_set_relative_pointer(uint64_t handle, int32_t enabled);
int32_t hyd_wl_set_orientation(uint64_t handle, uint32_t orientation);
int32_t hyd_wl_raise_window(uint64_t handle);
int32_t hyd_wl_raise_window_with_token(uint64_t handle, const char *token_or_null);
int32_t hyd_wl_get_clipboard(uint64_t handle, uint8_t *out_buf, uint32_t cap);
int32_t hyd_wl_set_clipboard(uint64_t handle, const char *text);
int32_t hyd_wl_pop_drop_path(uint64_t handle, uint8_t *out_buf, uint32_t cap);
void hyd_wl_close(uint64_t handle);

#ifdef __cplusplus
}
#endif

#endif
