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

int32_t hyd_vdec_get_bgra(
    uint64_t handle,
    uint8_t **out_ptr,
    uint32_t *out_w,
    uint32_t *out_h,
    uint32_t *out_stride);

int32_t hyd_vdec_reset(uint64_t handle);

void hyd_vdec_close(uint64_t handle);

/* Self-test verifying SIMD NV12/YUV420P->BGRA8 accuracy against scalar fallback. */
int32_t hyd_vdec_self_test_simd(void);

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

int32_t hyd_wl_get_fd(uint64_t handle);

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
int32_t hyd_wl_get_clipboard(uint64_t handle, uint8_t *out_buf, uint32_t cap);
int32_t hyd_wl_set_clipboard(uint64_t handle, const char *text);
void hyd_wl_close(uint64_t handle);

#ifdef __cplusplus
}
#endif

#endif
