#ifndef HYD_HYD1_H
#define HYD_HYD1_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Locked HYD1 wire constants (must match pkg/proto/hyd1.blood byte-for-byte)
 * ========================================================================== */

#define HYD1_MAGIC             0x48594431u /* "HYD1" */
#define HYD1_PROTO_VERSION     1u
#define HYD1_FRAME_HEADER_LEN  8u
#define HYD1_AUTH_TOKEN_LEN    16u
#define HYD1_MAX_PAYLOAD_LEN   67108864u   /* 64 MiB */
#define HYD1_MAX_CTRL_LEN      262144u     /* 256 KiB */

/* Frame types */
#define HYD1_FRAME_CLIENT_HELLO 0x01u
#define HYD1_FRAME_SERVER_HELLO 0x02u
#define HYD1_FRAME_ERROR        0x03u
#define HYD1_FRAME_VIDEO        0x10u
#define HYD1_FRAME_AUDIO        0x11u
#define HYD1_FRAME_CONTROL      0x20u
#define HYD1_FRAME_DEVICE_MSG   0x21u
#define HYD1_FRAME_EVENT        0x22u
#define HYD1_FRAME_STREAM_CTRL  0x30u
#define HYD1_FRAME_PING         0x40u
#define HYD1_FRAME_PONG         0x41u
#define HYD1_FRAME_RPC_REQ      0x50u
#define HYD1_FRAME_RPC_RESP     0x51u

/* Stream IDs */
#define HYD1_STREAM_CTRL    0u
#define HYD1_STREAM_VIDEO   1u
#define HYD1_STREAM_AUDIO   2u
#define HYD1_STREAM_RPC_MIN 3u

/* Frame flags */
#define HYD1_FLAG_CONFIG        0x01u
#define HYD1_FLAG_KEY_FRAME     0x02u
#define HYD1_FLAG_SESSION_RESET 0x04u

/* Error codes */
#define HYD1_ERR_AUTH_FAILED    1u
#define HYD1_ERR_UNSUP_VERSION  2u
#define HYD1_ERR_INVALID_CONFIG 3u
#define HYD1_ERR_ENCODER_FAILED 4u
#define HYD1_ERR_DISPLAY_GONE   5u
#define HYD1_ERR_BUSY           6u
#define HYD1_ERR_RPC_FAILED     7u
#define HYD1_ERR_INTERNAL       8u

/* Stream control actions */
#define HYD1_SCTRL_SET_BITRATE      1u
#define HYD1_SCTRL_SET_MAX_FPS      2u
#define HYD1_SCTRL_REQUEST_KEYFRAME 3u
#define HYD1_SCTRL_PAUSE_STREAM     4u
#define HYD1_SCTRL_RESUME_STREAM    5u
#define HYD1_SCTRL_SWITCH_DISPLAY   6u

/* Client capability bits */
#define HYD1_CAP_VIDEO        0x0001u
#define HYD1_CAP_AUDIO        0x0002u
#define HYD1_CAP_CONTROL      0x0004u
#define HYD1_CAP_RPC_ONLY     0x0008u
#define HYD1_CAP_ABR          0x0010u
#define HYD1_CAP_PAUSE_RESUME 0x0020u

/* RPC opcodes */
#define HYD1_RPC_PING        1u
#define HYD1_RPC_STATUS      2u
#define HYD1_RPC_SHUTDOWN    3u
#define HYD1_RPC_SNAPSHOT    10u
#define HYD1_RPC_UI_TREE     11u
#define HYD1_RPC_INPUT       12u
#define HYD1_RPC_OPEN_URL    13u
#define HYD1_RPC_LAUNCH_APP      14u
#define HYD1_RPC_DEVICE_INFO     15u
#define HYD1_RPC_WAIT            16u
#define HYD1_RPC_SEMANTIC_ACTION 17u
#define HYD1_RPC_BATCH           18u
#define HYD1_RPC_LOGCAT          19u
#define HYD1_RPC_APP_STATE       20u
#define HYD1_RPC_STREAM_EVENTS   21u
#define HYD1_RPC_DISPLAY         22u
#define HYD1_RPC_CLIPBOARD       23u

/* Snapshot RPC response header constants */
#define HYD1_SNAP_HEADER_LEN 12u
#define HYD1_SNAP_FMT_PNG    1u
#define HYD1_SNAP_FMT_JPEG   2u
#define HYD1_SNAP_FMT_RGBA   3u
#define HYD1_SNAP_FMT_WEBP   4u

/* TLV config tags (u16 tag + u16 len + value) */
#define HYD1_TLV_VIDEO              0x0001u
#define HYD1_TLV_AUDIO              0x0002u
#define HYD1_TLV_CONTROL            0x0003u
#define HYD1_TLV_VIDEO_CODEC        0x0004u
#define HYD1_TLV_AUDIO_CODEC        0x0005u
#define HYD1_TLV_MAX_SIZE           0x0006u
#define HYD1_TLV_VIDEO_BIT_RATE     0x0007u
#define HYD1_TLV_AUDIO_BIT_RATE     0x0008u
#define HYD1_TLV_MAX_FPS_MILLI      0x0009u
#define HYD1_TLV_DISPLAY_ID         0x000Au
#define HYD1_TLV_VIDEO_SOURCE       0x000Bu
#define HYD1_TLV_AUDIO_SOURCE       0x000Cu
#define HYD1_TLV_AUDIO_DUP          0x000Du
#define HYD1_TLV_CROP               0x000Eu
#define HYD1_TLV_NEW_DISPLAY        0x000Fu
#define HYD1_TLV_VIDEO_ENCODER      0x0010u
#define HYD1_TLV_AUDIO_ENCODER      0x0011u
#define HYD1_TLV_VIDEO_CODEC_OPTS   0x0012u
#define HYD1_TLV_AUDIO_CODEC_OPTS   0x0013u
#define HYD1_TLV_CAPTURE_ORIENT     0x0014u
#define HYD1_TLV_CAPTURE_ANGLE_MDEG 0x0015u
#define HYD1_TLV_STAY_AWAKE         0x0016u
#define HYD1_TLV_SHOW_TOUCHES       0x0017u
#define HYD1_TLV_POWER_OFF_CLOSE    0x0018u
#define HYD1_TLV_POWER_ON           0x0019u
#define HYD1_TLV_CLIPBOARD_AUTO     0x001Au
#define HYD1_TLV_DOWNSIZE_ERR       0x001Bu
#define HYD1_TLV_CLEANUP            0x001Cu
#define HYD1_TLV_DISPLAY_IME        0x001Du
#define HYD1_TLV_SCREEN_OFF_MS      0x001Eu
#define HYD1_TLV_CAMERA_ID          0x001Fu
#define HYD1_TLV_CAMERA_FACING      0x0020u
#define HYD1_TLV_CAMERA_SIZE        0x0021u
#define HYD1_TLV_CAMERA_FPS         0x0022u
#define HYD1_TLV_CAMERA_HIGH_SPD    0x0023u
#define HYD1_TLV_MIN_ALIGN          0x0024u
#define HYD1_TLV_IGNORE_ENC_CON     0x0025u
#define HYD1_TLV_FLEX_DISPLAY       0x0026u
#define HYD1_TLV_VD_DESTROY         0x0027u
#define HYD1_TLV_VD_SYSTEM_DEC      0x0028u
#define HYD1_TLV_LOG_LEVEL          0x0029u
#define HYD1_TLV_WARM_ENCODER        0x002Au
#define HYD1_TLV_WARM_ENCODER_TTL_MS 0x002Bu

/* Media frame timestamp prefix lengths */
#define HYD1_VIDEO_TS_HEADER_LEN 24u /* pts_us(8) + capture_us(8) + encode_done_us(8) */
#define HYD1_VIDEO_RESET_LEN     12u /* width(4) + height(4) + flags(4) */
#define HYD1_AUDIO_TS_HEADER_LEN 16u /* pts_us(8) + capture_us(8) */

/* ==========================================================================
 * Utility & security primitives
 * ========================================================================== */

uint64_t hyd_hyd1_mono_us(void);
bool hyd_hyd1_consttime_eq(const uint8_t *a, const uint8_t *b, size_t len);
int32_t hyd_hyd1_random_bytes(uint8_t *out, size_t len);
bool hyd_hyd1_check_peer_uid(uint32_t peer_uid, uint32_t extra_allowed_uid, bool allow_extra);

/* ==========================================================================
 * Authenticated resident daemon listener (abstract Unix socket + 0600 state)
 * ========================================================================== */

uint64_t hyd_hyd1_daemon_open(
    const char *socket_name,
    const char *state_path,
    const char *jar_sha256,
    uint8_t out_token[HYD1_AUTH_TOKEN_LEN]);

/* Accepts one peer connection and checks SO_PEERCRED (uid 2000 or 0 on Android).
 * Returns >= 0 client fd on success, -EAGAIN on timeout, -ECANCELED on shutdown,
 * or negative errno on error. */
int32_t hyd_hyd1_daemon_accept(uint64_t daemon_handle, int32_t timeout_ms);

/* Host-testable accept variant permitting one explicit extra UID when allow_extra is true. */
int32_t hyd_hyd1_daemon_accept_uid(
    uint64_t daemon_handle,
    int32_t timeout_ms,
    uint32_t extra_allowed_uid,
    bool allow_extra);

bool hyd_hyd1_daemon_verify_token(uint64_t daemon_handle, const uint8_t *token, size_t token_len);
void hyd_hyd1_daemon_shutdown(uint64_t daemon_handle);
void hyd_hyd1_daemon_close(uint64_t daemon_handle);

/* ==========================================================================
 * Thread-safe multiplexed HYD1 connection
 * ========================================================================== */

uint64_t hyd_hyd1_conn_wrap(int fd);
uint64_t hyd_hyd1_conn_try_retain(uint64_t conn_handle);
void hyd_hyd1_conn_retain(uint64_t conn_handle);
void hyd_hyd1_conn_release(uint64_t conn_handle);
int32_t hyd_hyd1_conn_get_fd(uint64_t conn_handle);
/* Non-blockingly checks whether the peer has disconnected or the handle is closed.
 * Returns 1 if disconnected/closed/error, 0 if still connected. */
int32_t hyd_hyd1_peer_disconnected(uint64_t conn_handle);
void hyd_hyd1_conn_shutdown(uint64_t conn_handle);
void hyd_hyd1_conn_close(uint64_t conn_handle);

int32_t hyd_hyd1_write_frame(
    uint64_t conn_handle,
    uint8_t type,
    uint8_t flags,
    uint16_t stream_id,
    const uint8_t *payload,
    size_t len);

int32_t hyd_hyd1_write_video_packet(
    uint64_t conn_handle,
    uint8_t flags,
    uint64_t pts_us,
    uint64_t capture_us,
    uint64_t encode_done_us,
    const uint8_t *data,
    size_t len);

int32_t hyd_hyd1_write_video_reset(
    uint64_t conn_handle,
    uint32_t width,
    uint32_t height,
    uint32_t flags);

int32_t hyd_hyd1_write_audio_packet(
    uint64_t conn_handle,
    uint8_t flags,
    uint64_t pts_us,
    uint64_t capture_us,
    const uint8_t *data,
    size_t len);

int32_t hyd_hyd1_write_error(
    uint64_t conn_handle,
    uint16_t stream_id,
    uint32_t error_code,
    const char *msg,
    size_t msg_len);

/* Reads one HYD1 frame with strict bounds checks.
 * Returns 0 on success, -EAGAIN on timeout, -EPIPE on clean EOF, -EMSGSIZE if
 * payload exceeds max_cap or protocol limit, or negative errno on error. */
int32_t hyd_hyd1_read_frame(
    uint64_t conn_handle,
    uint8_t *out_type,
    uint8_t *out_flags,
    uint16_t *out_stream_id,
    uint8_t *out_buf,
    size_t max_cap,
    size_t *out_len,
    int32_t timeout_ms);

/* Reads one HYD1 frame into the connection's lazily-grown scratch buffer.
 * Single-reader invariant: *out_payload remains valid until the next read or
 * final conn release. */
int32_t hyd_hyd1_read_frame_cached(
    uint64_t conn_handle,
    uint8_t *out_type,
    uint8_t *out_flags,
    uint16_t *out_stream_id,
    const uint8_t **out_payload,
    size_t max_cap,
    size_t *out_len,
    int32_t timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* HYD_HYD1_H */
