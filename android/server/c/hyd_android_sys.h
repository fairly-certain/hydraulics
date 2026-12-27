#ifndef HYD_ANDROID_SYS_H
#define HYD_ANDROID_SYS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Protocol constants matching hydraulics.proto (scrcpy v5.2). */
#define HYD_SRV_DEVICE_NAME_LEN        64u
#define HYD_SRV_PACKET_HEADER_LEN      12u
#define HYD_SRV_MSG_MAX_SIZE           262144u
#define HYD_SRV_PACKET_FLAG_SESSION    0x80000000u
#define HYD_SRV_SESSION_CLIENT_RESIZED 1u
#define HYD_SRV_PACKET_FLAG_CONFIG     0x4000000000000000ULL
#define HYD_SRV_PACKET_FLAG_KEY_FRAME  0x2000000000000000ULL
#define HYD_SRV_PACKET_PTS_MASK        0x1FFFFFFFFFFFFFFFULL

/* Codec IDs (big-endian 4-byte ASCII tags). */
#define HYD_SRV_VIDEO_CODEC_H264 0x68323634u
#define HYD_SRV_VIDEO_CODEC_H265 0x68323635u
#define HYD_SRV_VIDEO_CODEC_AV1  0x00617631u
#define HYD_SRV_VIDEO_CODEC_VP8  0x00767038u
#define HYD_SRV_VIDEO_CODEC_VP9  0x00767039u

#define HYD_SRV_AUDIO_CODEC_OPUS 0x6f707573u
#define HYD_SRV_AUDIO_CODEC_AAC  0x00616163u
#define HYD_SRV_AUDIO_CODEC_FLAC 0x666c6163u
#define HYD_SRV_AUDIO_CODEC_RAW  0x00726177u

/* Send timeout matching DesktopConnection.SEND_TIMEOUT_MS (10 seconds). */
#define HYD_SRV_SEND_TIMEOUT_MS 10000

/* Max simultaneous UHID devices managed natively per control loop. */
#define HYD_SRV_MAX_UHID_DEVICES 16

/* Logging helper (uses __android_log_print on Android, stderr on host). */
void hyd_srv_log(int level, const char *fmt, ...);
#define HYD_LOG_DEBUG 3
#define HYD_LOG_INFO  4
#define HYD_LOG_WARN  5
#define HYD_LOG_ERROR 6

/* Socket name helper: writes abstract socket name (without leading NUL) into out.
 * Returns length on success, or negative errno. */
int32_t hyd_srv_format_socket_name(int32_t scid, char *out, size_t cap);

/* Abstract Unix socket transport (forward bind/listen/accept or reverse connect). */
uint64_t hyd_srv_transport_open(
    int32_t scid,
    bool tunnel_forward,
    bool video,
    bool audio,
    bool control);
uint64_t hyd_srv_transport_wrap_hyd1(uint64_t hyd1_conn_handle);
int32_t hyd_srv_transport_get_video_fd(uint64_t handle);
int32_t hyd_srv_transport_get_audio_fd(uint64_t handle);
int32_t hyd_srv_transport_get_control_fd(uint64_t handle);
int32_t hyd_srv_transport_send_device_meta(uint64_t handle, const uint8_t *name, size_t name_len);
void hyd_srv_transport_shutdown(uint64_t handle);
void hyd_srv_transport_close(uint64_t handle);

/* Low-level abstract socket helpers (also used by host loopback tests). */
int32_t hyd_srv_abstract_listen(int32_t scid);
int32_t hyd_srv_abstract_accept(int32_t listen_fd);
int32_t hyd_srv_abstract_connect(int32_t scid);
int32_t hyd_srv_socket_set_sndtimeo(int32_t fd, int32_t timeout_ms);
int32_t hyd_srv_socketpair(int32_t *out_fds);
int32_t hyd_srv_fd_close(int32_t fd);
int32_t hyd_srv_fd_shutdown(int32_t fd);
int64_t hyd_srv_fd_read(int32_t fd, uint8_t *buf, size_t len);
int64_t hyd_srv_fd_write_all(int32_t fd, const uint8_t *buf, size_t len);

/* Single-syscall scatter-gather packet framing using sendmsg(..., MSG_NOSIGNAL).
 * Writes hdr12 (if non-NULL) and payload in one kernel call, handling EINTR & partial sends. */
int32_t hyd_srv_writev_packet(
    int32_t fd,
    const uint8_t *hdr12,
    const uint8_t *payload,
    size_t payload_len);

/* Stream metadata and packet framing helpers. */
int32_t hyd_srv_write_codec_header(int32_t fd, uint32_t codec_id);
int32_t hyd_srv_write_session_header(int32_t fd, bool client_resized, uint32_t width, uint32_t height);
int32_t hyd_srv_write_packet(
    int32_t fd,
    const uint8_t *payload,
    size_t payload_len,
    int64_t pts_us,
    bool config,
    bool key_frame,
    bool send_frame_meta);

/* Android CSD envelope strippers matching Streamer.java (zero-copy offset/len). */
int32_t hyd_srv_strip_opus_csd(const uint8_t *data, size_t len, size_t *out_off, size_t *out_len);
int32_t hyd_srv_strip_flac_csd(const uint8_t *data, size_t len, size_t *out_off, size_t *out_len);

/* Native Linux /dev/uhid controller (runs with zero JNI overhead in the control loop). */
int32_t hyd_srv_uhid_create(
    uint16_t vendor_id,
    uint16_t product_id,
    const uint8_t *name,
    size_t name_len,
    const uint8_t *phys,
    size_t phys_len,
    const uint8_t *report_desc,
    size_t desc_len);
int32_t hyd_srv_uhid_input(int32_t fd, const uint8_t *data, size_t data_len);
int32_t hyd_srv_uhid_read_output(int32_t fd, uint8_t *out_data, size_t out_cap, size_t *out_len);
int32_t hyd_srv_uhid_destroy(int32_t fd);
/* Pure builders exposed for host unit tests without requiring /dev/uhid permissions. */
int32_t hyd_srv_uhid_build_create2(
    uint16_t vendor_id,
    uint16_t product_id,
    const uint8_t *name,
    size_t name_len,
    const uint8_t *phys,
    size_t phys_len,
    const uint8_t *report_desc,
    size_t desc_len,
    uint8_t *out_buf,
    size_t out_cap,
    size_t *out_len);
int32_t hyd_srv_uhid_build_input2(
    const uint8_t *data,
    size_t data_len,
    uint8_t *out_buf,
    size_t out_cap,
    size_t *out_len);

/* Device-to-client message helpers. */
int32_t hyd_srv_send_device_clipboard(uint64_t transport_handle, const uint8_t *text, size_t len);
int32_t hyd_srv_send_ack_clipboard(uint64_t transport_handle, uint64_t sequence);
int32_t hyd_srv_transport_send_uhid_output(uint64_t handle, uint16_t id, const uint8_t *data, size_t len);
int32_t hyd_srv_send_uhid_output(int32_t control_fd, uint16_t id, const uint8_t *data, size_t len);

/* Native POSIX cleanup watchdog (replaces CleanUp.java second ART VM).
 * Args:
 *   stay_awake: restore stay_on_while_plugged_in when restore_stay_on >= 0
 *   restore_stay_on: prior stay_on_while_plugged_in value, or -1 to skip
 *   disable_show_touches: set show_touches back to 0 when true
 *   restore_screen_off_timeout: prior screen_off_timeout value, or -1 to skip
 *   power_off_on_close: issue display power-off keyevent on Android when true
 *   restore_ime_display_id: target display id (> 0) for crash-path IME restore, or <= 0 to skip
 *   restore_ime_policy: prior display_ime_policy (0..2) for crash-path IME restore, or -1 to skip
 *   ime_classpath / ime_classpath_len: CLASSPATH for crash-path app_process ImeCleanup invocation */
uint64_t hyd_srv_watchdog_start(
    bool stay_awake,
    int32_t restore_stay_on,
    bool disable_show_touches,
    int32_t restore_screen_off_timeout,
    bool power_off_on_close);
uint64_t hyd_srv_watchdog_start_ex(
    bool stay_awake,
    int32_t restore_stay_on,
    bool disable_show_touches,
    int32_t restore_screen_off_timeout,
    bool power_off_on_close,
    int32_t restore_ime_display_id,
    int32_t restore_ime_policy,
    const uint8_t *ime_classpath,
    size_t ime_classpath_len);
int32_t hyd_srv_watchdog_stop(uint64_t handle, bool skip_restore);
/* Stop codes: 0 = restore all, 1 = skip all, 2 = skip IME restore only. */
int32_t hyd_srv_watchdog_stop_mode(uint64_t handle, int32_t mode);
#if !defined(__ANDROID__)
/* Exposed on host builds for unit tests of exit-code propagation. */
int hyd_watchdog_exec_wait(char *const argv[], char *const envp[]);
#endif

/* Native Android NDK AMediaCodec video encoder (dlopen("libmediandk.so")).
 * Returns 0 on host Linux (unavailable) or error. */
uint64_t hyd_srv_venc_open(
    int32_t width,
    int32_t height,
    uint32_t codec_id,
    int32_t bit_rate,
    float max_fps,
    int32_t i_frame_interval_sec,
    int64_t repeat_prev_frame_us,
    const char *encoder_name,
    const char *codec_options);
void *hyd_srv_venc_get_native_window(uint64_t handle);
/* Status bit flags written by hyd_srv_venc_run_loop via out_status_flags. */
#define HYD_VENC_STATUS_HEADER_SENT 1
#define HYD_VENC_STATUS_FRAME_SENT  2
#define HYD_VENC_STATUS_DETACHED    4

/* Pure state-machine decision for a single HYD1 encoder output buffer.
 * Shared between Android AMediaCodec run loop and host unit tests so unexpected
 * early EOS before the first warm-reattached keyframe always returns -EPIPE and
 * triggers cold-open recovery. */
typedef struct HydVencOutputStep {
    bool emit_payload;
    bool retry_sync;
    bool end_loop;
    int32_t exit_rc;
} HydVencOutputStep;

void hyd_srv_venc_eval_output(
    bool *wait_for_keyframe,
    bool has_payload,
    bool is_config,
    bool is_key,
    bool is_eos,
    bool is_paused,
    bool stopped,
    bool detach_requested,
    HydVencOutputStep *out_step);

int32_t hyd_srv_venc_run_loop(
    uint64_t handle,
    int32_t fd,
    uint32_t codec_id,
    bool send_stream_meta,
    bool send_frame_meta,
    int32_t width,
    int32_t height,
    bool is_client_resize,
    int32_t *out_status_flags);
int32_t hyd_srv_venc_run_loop_hyd1(
    uint64_t handle,
    uint64_t hyd1_conn,
    uint32_t codec_id,
    int32_t width,
    int32_t height,
    bool is_client_resize,
    int32_t *out_status_flags);
int32_t hyd_srv_venc_set_bitrate(uint64_t handle, int32_t bps);
int32_t hyd_srv_venc_request_keyframe(uint64_t handle);
int32_t hyd_srv_venc_set_paused(uint64_t handle, bool paused);
void hyd_srv_venc_detach(uint64_t handle);
void hyd_srv_venc_stop(uint64_t handle);
void hyd_srv_venc_close(uint64_t handle);

/* Fast PNG RGBA8 encoder (dlopen("libz.so") on Android, zero link-time -lz). */
uint64_t hyd_srv_png_encode_bound(uint32_t width, uint32_t height);
int32_t hyd_srv_png_encode_rgba_ex(const uint8_t *rgba, uint32_t width, uint32_t height,
                                   int32_t premultiplied, uint8_t *out_buf, uint32_t out_cap);
int32_t hyd_srv_png_encode_rgba(const uint8_t *rgba, uint32_t width, uint32_t height,
                                uint8_t *out_buf, uint32_t out_cap);

/* Utilities for Blood unit tests / diagnostics. */
int32_t hyd_srv_file_exists(const uint8_t *path, size_t len);
int32_t hyd_srv_utf8_trunc_index(const uint8_t *data, size_t len, size_t max_len);

/* Blood @export functions implemented in exports.blood. */
extern int32_t hyd_srv_parse_options_flat(
    const uint8_t *args_packed,
    size_t args_packed_len,
    int64_t *out_ints,
    size_t out_ints_len,
    uint8_t *out_strs,
    size_t out_strs_len,
    uint32_t *out_str_offsets,
    size_t out_str_offsets_len,
    uint32_t *out_str_lens,
    size_t out_str_lens_len);
extern int32_t hyd_srv_encode_device_meta(
    const uint8_t *name,
    size_t name_len,
    uint8_t *out64,
    size_t out64_len);
extern int32_t hyd_srv_encode_media_header(
    uint32_t flags,
    uint64_t pts_us,
    uint32_t payload_len,
    uint8_t *out12,
    size_t out12_len);
extern int32_t hyd_srv_encode_session_header(
    bool client_resized,
    uint32_t width,
    uint32_t height,
    uint8_t *out12,
    size_t out12_len);
extern int32_t hyd_srv_compute_affine_matrix(
    int32_t display_w,
    int32_t display_h,
    int32_t orient_ord,
    bool flip,
    float angle_deg,
    int32_t crop_x,
    int32_t crop_y,
    int32_t crop_w,
    int32_t crop_h,
    float *out16,
    size_t out16_len);

#ifdef __cplusplus
}
#endif

#endif
