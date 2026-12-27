#include "hydraulics_macos_metal.h"

#include <errno.h>
#include <string.h>

int32_t hyd_macos_metal_probe(void) {
    return 0;
}

uint64_t hyd_macos_vt_open(uint32_t codec_id) {
    (void)codec_id;
    return 0u;
}

int32_t hyd_macos_vt_decode_packet(uint64_t handle, const uint8_t *data, size_t len,
                                   int64_t pts_us, int32_t is_config,
                                   HydFrameMetrics *out_metrics) {
    (void)handle;
    (void)data;
    (void)len;
    (void)pts_us;
    (void)is_config;
    if (out_metrics != NULL) {
        memset(out_metrics, 0, sizeof(*out_metrics));
    }
    return -ENOSYS;
}

int32_t hyd_macos_vt_reset(uint64_t handle) {
    return (handle == 0u) ? -EINVAL : -ENOSYS;
}

int32_t hyd_macos_vt_snapshot_rgba(uint64_t handle, uint8_t *out_rgba, size_t out_cap,
                                   uint32_t *out_w, uint32_t *out_h) {
    (void)out_rgba;
    (void)out_cap;
    if (out_w != NULL) *out_w = 0u;
    if (out_h != NULL) *out_h = 0u;
    return (handle == 0u) ? -EINVAL : -ENOSYS;
}

void hyd_macos_vt_close(uint64_t handle) {
    (void)handle;
}

uint64_t hyd_macos_win_prepare_sized(uint32_t width, uint32_t height, uint32_t borderless,
                                     uint32_t *out_present_backend) {
    (void)width;
    (void)height;
    (void)borderless;
    if (out_present_backend != NULL) {
        *out_present_backend = HYD_PRESENT_NONE;
    }
    return 0u;
}

uint64_t hyd_macos_win_open_ex(const char *title, uint32_t width, uint32_t height,
                               uint32_t borderless, uint32_t *out_present_backend) {
    (void)title;
    (void)width;
    (void)height;
    (void)borderless;
    if (out_present_backend != NULL) {
        *out_present_backend = HYD_PRESENT_NONE;
    }
    return 0u;
}

int32_t hyd_macos_win_map(uint64_t handle, const char *title, uint32_t width, uint32_t height) {
    if (title == NULL || width == 0u || height == 0u || width > 16384u || height > 16384u) {
        return -2;
    }
    (void)handle;
    return -1;
}

int32_t hyd_macos_win_present_vt_frame(uint64_t win_handle, uint64_t vt_handle,
                                       HydFrameMetrics *out_metrics) {
    if (out_metrics != NULL) {
        memset(out_metrics, 0, sizeof(*out_metrics));
    }
    if (vt_handle == 0u) {
        return -2;
    }
    (void)win_handle;
    return -1;
}

int32_t hyd_macos_win_set_icon_rgba(uint64_t handle, const uint8_t *rgba,
                                    uint32_t width, uint32_t height) {
    if (rgba == NULL || width == 0u || height == 0u || width > 16384u || height > 16384u) {
        return -2;
    }
    (void)handle;
    return -1;
}

int32_t hyd_macos_win_poll_events(uint64_t handle, HydInputEvent *out_events, uint32_t max_events) {
    (void)handle;
    (void)out_events;
    (void)max_events;
    return -1;
}

int32_t hyd_macos_win_is_suspended(uint64_t handle) {
    (void)handle;
    return 0;
}

int32_t hyd_macos_win_set_title(uint64_t handle, const char *title) {
    if (title == NULL) {
        return -2;
    }
    (void)handle;
    return -1;
}

int32_t hyd_macos_win_raise_window(uint64_t handle) {
    (void)handle;
    return -1;
}

int32_t hyd_macos_win_set_fullscreen(uint64_t handle, int32_t fullscreen) {
    (void)handle;
    (void)fullscreen;
    return -1;
}

int32_t hyd_macos_win_set_relative_mouse(uint64_t handle, int32_t enabled) {
    (void)handle;
    (void)enabled;
    return -1;
}

int32_t hyd_macos_win_set_orientation(uint64_t handle, uint32_t orientation) {
    if (orientation >= 8u) {
        return -2;
    }
    (void)handle;
    return -1;
}

int32_t hyd_macos_win_pop_drop_path(uint64_t handle, uint8_t *out_buf, uint32_t cap) {
    if (out_buf == NULL || cap == 0u) {
        return -2;
    }
    (void)handle;
    return -1;
}

int32_t hyd_macos_win_get_clipboard(uint64_t handle, uint8_t *out_buf, uint32_t cap) {
    if (out_buf == NULL || cap == 0u) {
        return -2;
    }
    (void)handle;
    return -1;
}

int32_t hyd_macos_win_set_clipboard(uint64_t handle, const char *text) {
    if (text == NULL) {
        return -2;
    }
    (void)handle;
    return -1;
}

void hyd_macos_win_close(uint64_t handle) {
    (void)handle;
}
