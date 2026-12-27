#ifndef HYDRAULICS_IO_H
#define HYDRAULICS_IO_H

#include <stddef.h>
#include <stdint.h>
#include "hydraulics_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Unified error codes returned by hyd_rec_*, hyd_v4l2_*, and hyd_usb_*. */
#define HYD_IO_ERR_INVALID_HANDLE (-1)
#define HYD_IO_ERR_INVALID_ARG    (-2)
#define HYD_IO_ERR_UNAVAILABLE    (-3)
#define HYD_IO_ERR_TIMEOUT        (-4)
#define HYD_IO_ERR_DISCONNECTED   (-5)
#define HYD_IO_ERR_FAILED         (-6)
#define HYD_IO_ERR_EXISTS         (-7)

/* Audio codec IDs matching scrcpy v5.2 wire protocol and pkg/proto. */
#define HYD_CODEC_OPUS 0x6f707573u
#define HYD_CODEC_AAC  0x00616163u
#define HYD_CODEC_FLAC 0x666c6163u
#define HYD_CODEC_RAW  0x00726177u

/* Recording container formats. */
#define HYD_REC_FMT_MKV  1u
#define HYD_REC_FMT_MP4  2u
#define HYD_REC_FMT_OPUS 3u
#define HYD_REC_FMT_FLAC 4u
#define HYD_REC_FMT_WAV  5u

/* --- Container Recorder / Muxer (dlopen libavformat/libavcodec/libavutil) --- */

/* Opens a muxer context writing to `path` using `format` (HYD_REC_FMT_*).
 * Pass 0 for `video_codec_id` or `audio_codec_id` to omit that stream; at
 * least one stream must be enabled. Returns a non-zero opaque handle or 0 on
 * failure. */
uint64_t hyd_rec_open(const char *path, uint32_t format,
                      uint32_t video_codec_id, uint32_t width, uint32_t height,
                      uint32_t audio_codec_id);

/* Copies video codec extradata (e.g. H.264 Annex-B SPS+PPS) into the video
 * stream. Writes the container header lazily once all expected stream configs
 * are present (or on the first media packet). Returns 0 or HYD_IO_ERR_*. */
int32_t hyd_rec_set_video_config(uint64_t handle, const uint8_t *extradata,
                                 size_t len);

/* Copies audio codec extradata (e.g. 19-byte OpusHead) into the audio stream.
 * Writes the container header lazily once all expected stream configs are
 * present (or on the first media packet). Returns 0 or HYD_IO_ERR_*. */
int32_t hyd_rec_set_audio_config(uint64_t handle, const uint8_t *extradata,
                                 size_t len);

/* Sets the explicit microsecond PTS origin used to rebase packet timestamps.
 * Call before writing the first media packet so earlier packets from either
 * stream are not clamped to 0. Returns 0 or HYD_IO_ERR_*. */
int32_t hyd_rec_set_pts_origin(uint64_t handle, int64_t origin_us);

/* Writes one encoded video (`is_audio == 0`) or audio (`is_audio != 0`) packet
 * with microsecond timestamp `pts_us`. Rebases timestamps from the first media
 * packet, rescales to the stream time_base, enforces monotonic PTS per stream,
 * and calls av_interleaved_write_frame. Returns 0 or HYD_IO_ERR_*. */
int32_t hyd_rec_write_packet(uint64_t handle, int32_t is_audio,
                             const uint8_t *data, size_t len, int64_t pts_us,
                             int32_t is_keyframe);

/* Finalizes the container (writes trailer if header was written), closes the
 * output file, and frees all FFmpeg resources. Returns 0 or HYD_IO_ERR_*. */
int32_t hyd_rec_close(uint64_t handle);

/* Returns 1 if libavformat/libavcodec/libavutil is currently dynamically loaded
 * in this process by the container recorder/muxer, or 0 otherwise. Never
 * triggers dlopen(). */
int32_t hyd_rec_is_ffmpeg_loaded(void);

/* Probes the runtime FFmpeg libavcodec license string via dlopen and copies the
 * NUL-terminated string into `out_buf`. Returns byte length excluding NUL
 * (> 0) when available, or 0 if unavailable or `out_cap` is too small. */
int32_t hyd_probe_ffmpeg_license(char *out_buf, uint32_t out_cap);

/* --- Linux V4L2 Loopback Sink (direct <linux/videodev2.h> ioctl/write) --- */

/* Opens a V4L2 output device (e.g. /dev/videoN), verifies
 * V4L2_CAP_VIDEO_OUTPUT via VIDIOC_QUERYCAP, and configures BGR32 or YUV420
 * format (validating 1 <= width, height <= 16384). Returns non-zero handle or
 * 0 on failure / non-Linux platforms. */
uint64_t hyd_v4l2_open(const char *dev_path, uint32_t width, uint32_t height);

/* Writes one raw frame (must be at least the configured frame size in bytes)
 * to the V4L2 output device. Returns 0 or HYD_IO_ERR_*. */
int32_t hyd_v4l2_write_frame(uint64_t handle, const uint8_t *data, size_t len);

/* Fetches the latest decoded BGRA8 frame directly from a hydraulics video
 * decoder handle (vdec_handle) and writes it to the V4L2 output device without
 * copying through Blood. Returns 0 or HYD_IO_ERR_*. */
int32_t hyd_v4l2_write_decoder_frame(uint64_t v4l2_handle, uint64_t vdec_handle);

/* Closes the V4L2 device handle. Safe on 0 or invalid/closed handles. */
void hyd_v4l2_close(uint64_t handle);

/* --- Direct USB / ADB Bulk Transport & AOA2 HID (dlopen libusb-1.0.so.0) --- */

/* Stable error codes returned by hyd_usb_last_open_error() after a failed
 * hyd_usb_open_adb() or hyd_usb_open_aoa() call on the calling thread. */
#define HYD_USB_ERR_OK        0
#define HYD_USB_ERR_NO_LIBUSB 1
#define HYD_USB_ERR_NO_DEVICE 2
#define HYD_USB_ERR_AMBIGUOUS 3
#define HYD_USB_ERR_ACCESS    4
#define HYD_USB_ERR_BUSY      5
#define HYD_USB_ERR_IO        6

/* Returns the thread-local HYD_USB_ERR_* status from the most recent
 * hyd_usb_open_adb() or hyd_usb_open_aoa() call on the current thread. */
int32_t hyd_usb_last_open_error(void);

/* Dynamically loads libusb-1.0.so.0 and returns `major*10000 + minor*100 +
 * micro`, or 0 if libusb is unavailable. */
int32_t hyd_usb_probe_version(void);

/* Non-destructively loads libusb and counts attached USB devices exposing an
 * ADB interface (class 0xFF, subclass 0x42, protocol 0x01) without opening,
 * detaching, or claiming any device. Writes the count (>= 0) to
 * `out_device_count` when non-NULL. Returns 0 on success,
 * HYD_IO_ERR_UNAVAILABLE if libusb cannot be loaded, or HYD_IO_ERR_FAILED. */
int32_t hyd_usb_probe_adb(int32_t *out_device_count);

/* Enumerates USB devices exposing an ADB interface (class 0xFF, subclass 0x42,
 * protocol 0x01) and returns the count (>= 0), or HYD_IO_ERR_* on failure. */
int32_t hyd_usb_count_adb_devices(void);

/* Opens the matching Android ADB USB device (any ADB device when
 * `serial_or_null` is NULL or empty), claims the ADB bulk interface, and
 * writes wMaxPacketSize (512 HS / 1024 SS) to `out_max_packet_size` when
 * non-NULL. Returns non-zero handle or 0 on failure. */
uint64_t hyd_usb_open_adb(const char *serial_or_null,
                          uint16_t *out_max_packet_size);

/* Opens an attached non-hub USB device with a readable serial descriptor for
 * AOA2 HID control transfers without requiring an ADB interface or claiming
 * any interface. When `serial_or_null` is NULL or empty, fails if more than
 * one candidate USB device is attached. Returns non-zero handle or 0. */
uint64_t hyd_usb_open_aoa(const char *serial_or_null);

/* Writes `len` bytes to the ADB bulk OUT endpoint and appends a zero-length
 * packet when `send_zlp != 0`. Returns bytes written (>= 0) or HYD_IO_ERR_*. */
int32_t hyd_usb_bulk_write(uint64_t handle, const uint8_t *data, uint32_t len,
                           int32_t send_zlp, uint32_t timeout_ms);

/* Reads up to `cap` bytes from the ADB bulk IN endpoint. Returns bytes read
 * (>= 0) or HYD_IO_ERR_*. */
int32_t hyd_usb_bulk_read(uint64_t handle, uint8_t *out_buf, uint32_t cap,
                          uint32_t timeout_ms);

/* AOA2 HID control transfers (Android Open Accessory v2, vendor OUT reqs 54-57).
 * Each returns 0 on success or HYD_IO_ERR_* on failure. */
int32_t hyd_usb_aoa_register_hid(uint64_t handle, uint16_t accessory_id,
                                 uint16_t desc_len);
int32_t hyd_usb_aoa_set_hid_report_desc(uint64_t handle, uint16_t accessory_id,
                                        const uint8_t *desc, uint16_t desc_len);
int32_t hyd_usb_aoa_send_hid_event(uint64_t handle, uint16_t accessory_id,
                                   const uint8_t *report, uint16_t report_len);
int32_t hyd_usb_aoa_unregister_hid(uint64_t handle, uint16_t accessory_id);

/* Releases the claimed ADB interface, closes the USB handle, and exits the
 * libusb context. Safe on 0 or invalid/closed handles. Callers should ensure
 * concurrent bulk transfers have stopped or timed out before closing. */
void hyd_usb_close(uint64_t handle);

/* --- POSIX IPC Directory & Socket Permission Hardening --- */

/* Explicit connect error codes returned via `out_err` from
 * `hyd_ipc_connect_unix_timeout`. */
#define HYD_IPC_CONNECT_OK        0
#define HYD_IPC_CONNECT_NOT_FOUND (-10)
#define HYD_IPC_CONNECT_REFUSED   (-11)
#define HYD_IPC_CONNECT_TIMED_OUT (-12)
#define HYD_IPC_CONNECT_BAD_PEER  (-13)
#define HYD_IPC_CONNECT_FAILED    (-14)

/* Atomically opens `path` with O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC,
 * verifies via fstat that it is a directory owned by geteuid(), then sets its
 * permissions to 0700 via fchmod. Returns 0 or HYD_IO_ERR_*. */
int32_t hyd_ipc_harden_dir(const char *path);

/* Atomically opens `path` with O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC
 * and verifies via fstat that it is a directory owned by geteuid() WITHOUT
 * calling chmod. Returns 0 or HYD_IO_ERR_*. */
int32_t hyd_ipc_verify_dir_no_symlink(const char *path);

/* Verifies via lstat that `path` is not a symlink and is owned by geteuid(),
 * then sets its permissions to 0600. Returns 0 or HYD_IO_ERR_*. */
int32_t hyd_ipc_chmod_0600(const char *path);

/* Atomically opens the parent directory of `path` with
 * O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, verifies via fstat that it
 * is owned by geteuid() (and has exact mode 0700 when
 * `require_parent_0700 != 0`), then verifies via fstatat(AT_SYMLINK_NOFOLLOW)
 * that `path` is a non-symlink Unix domain socket owned by geteuid() with
 * exact mode 0600. Returns 0 or HYD_IO_ERR_*. */
int32_t hyd_ipc_verify_private_socket_0600(const char *path,
                                           int32_t require_parent_0700);

/* Probes `path` via non-symlink parent dir + fstatat(AT_SYMLINK_NOFOLLOW).
 * Returns HYD_IO_ERR_UNAVAILABLE on ENOENT, 0 if and only if `path` is a
 * non-symlink Unix socket owned by geteuid() (writing st_dev/st_ino when
 * non-NULL), or HYD_IO_ERR_FAILED for regular files, FIFOs, device nodes,
 * directories, symlinks, or other UIDs. */
int32_t hyd_ipc_probe_owned_socket(const char *path,
                                   uint64_t *out_dev,
                                   uint64_t *out_ino);

/* Stats `path` (following symlinks, matching JAR path resolution) and writes
 * (st_dev, st_ino, st_size, mtime_ns). Uses st_mtimespec on macOS and st_mtim
 * on Linux. Returns 0, HYD_IO_ERR_UNAVAILABLE on ENOENT, HYD_IO_ERR_INVALID_ARG
 * on NULL/empty path, or HYD_IO_ERR_FAILED otherwise. */
int32_t hyd_ipc_stat_file_id(const char *path,
                             uint64_t *out_dev,
                             uint64_t *out_ino,
                             uint64_t *out_size,
                             int64_t *out_mtime_ns);

/* Opens the parent directory of `path` with
 * O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, verifies `path` via
 * fstatat(AT_SYMLINK_NOFOLLOW) is a non-symlink Unix socket owned by geteuid()
 * with matching `(expected_dev, expected_ino)`, and only then calls unlinkat.
 * Returns 0 on match+unlink or ENOENT, or HYD_IO_ERR_FAILED on mismatch. */
int32_t hyd_ipc_unlink_if_same_socket(const char *path,
                                      uint64_t expected_dev,
                                      uint64_t expected_ino);

/* Opens `lock_path` with O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC (mode 0600)
 * inside a non-symlink owned parent dir, verifies fstat S_ISREG and
 * st_uid == geteuid(), and calls flock(LOCK_EX | LOCK_NB). Returns fd >= 0 on
 * success, HYD_IO_ERR_TIMEOUT on EWOULDBLOCK/EAGAIN, or HYD_IO_ERR_FAILED. */
int32_t hyd_ipc_lock_file_nb(const char *lock_path);

/* Releases flock and closes `lock_fd`. Safe on negative fds. */
void hyd_ipc_unlock_file(int32_t lock_fd);

/* Connects a non-blocking, CLOEXEC (and SO_NOSIGPIPE on macOS) Unix domain
 * stream socket to `path` within monotonic `timeout_ms`, handling EINPROGRESS
 * and full-backlog EAGAIN, and verifies peer EUID via
 * hyd_ipc_verify_peer_euid(). Returns fd >= 0 on success (with
 * `*out_err == HYD_IPC_CONNECT_OK`), or -1 with HYD_IPC_CONNECT_*. */
int32_t hyd_ipc_connect_unix_timeout(const char *path,
                                     uint32_t timeout_ms,
                                     int32_t *out_err);

/* Sends all `len` bytes over non-blocking `fd` within monotonic `timeout_ms`
 * (using MSG_NOSIGNAL where available). Always writes progress to `*out_sent`
 * when non-NULL. Returns 0 or HYD_IO_ERR_*. */
int32_t hyd_ipc_send_all_timeout(int32_t fd,
                                 const uint8_t *buf,
                                 size_t len,
                                 uint32_t timeout_ms,
                                 size_t *out_sent);

/* Receives up to `cap` bytes from non-blocking `fd` within monotonic
 * `timeout_ms`. Writes byte count (0 on clean EOF) to `*out_len` when
 * non-NULL. Returns 0 or HYD_IO_ERR_*. */
int32_t hyd_ipc_recv_chunk_timeout(int32_t fd,
                                   uint8_t *buf,
                                   size_t cap,
                                   uint32_t timeout_ms,
                                   size_t *out_len);

/* Closes a raw IPC fd if `fd >= 0`. */
void hyd_ipc_close_fd(int32_t fd);

/* Verifies that the peer connected to Unix domain socket `fd` has effective
 * UID equal to geteuid() (SO_PEERCRED on Linux, getpeereid on macOS).
 * Returns 0 or HYD_IO_ERR_*. */
int32_t hyd_ipc_verify_peer_euid(int32_t fd);

/* Atomically opens `path` with O_RDONLY | O_NOFOLLOW | O_CLOEXEC, verifies via
 * fstat that it is a regular file owned by geteuid() with exact mode 0600 and
 * size in [1, out_cap], and reads its exact contents into `out_buf`.
 * Returns bytes read (> 0) on success, or HYD_IO_ERR_* (<= 0) on rejection. */
int32_t hyd_ipc_read_private_file_0600(const char *path, uint8_t *out_buf, uint32_t out_cap);

/* Checks whether `path` already exists (without following a trailing symlink)
 * inside a non-symlink directory owned by geteuid().
 * Returns 1 if it exists, 0 if ENOENT, or HYD_IO_ERR_* on error. */
int32_t hyd_ipc_path_exists_nofollow(const char *path);

/* Atomically creates a new private regular file (`O_CREAT|O_EXCL|O_NOFOLLOW`,
 * mode 0600) inside a verified non-symlink directory owned by geteuid().
 * Returns 0 on success, HYD_IO_ERR_EXISTS on EEXIST, or HYD_IO_ERR_*. */
int32_t hyd_ipc_create_private_file_0600(const char *path);

/* Atomically creates a new private regular file (`O_CREAT|O_EXCL|O_NOFOLLOW`,
 * mode 0600 with explicit fchmod(0600)) for CLI/live recording staging.
 * Works in user-owned and shared temp directories (e.g. /tmp) without
 * following a trailing symlink or exposing 0644 under umask 022.
 * Returns 0 on success, HYD_IO_ERR_EXISTS on EEXIST, or HYD_IO_ERR_*. */
int32_t hyd_rec_create_private_file_0600(const char *path);

/* Atomically publishes `src_path` to `dst_path` using linkat() + unlinkat()
 * without overwriting any existing file or symlink (no-clobber). Both parent
 * directories must be non-symlink directories owned by geteuid(), and
 * `src_path` must be a non-symlink regular file owned by geteuid().
 * Returns 0 on success, HYD_IO_ERR_EXISTS if `dst_path` exists, or HYD_IO_ERR_*. */
int32_t hyd_ipc_publish_no_clobber(const char *src_path, const char *dst_path);

/* Resolves the symlink-resolved directory containing the running executable
 * into `out_buf` (NUL-terminated; `out_cap` must include space for the NUL).
 * Returns byte length excluding NUL (> 0), or HYD_IO_ERR_* (<= 0) on error. */
int32_t hyd_resolve_exe_dir(char *out_buf, uint32_t out_cap);

/* Resolves the process current working directory into `out_buf` (NUL-terminated).
 * Returns byte length excluding NUL (> 0), or HYD_IO_ERR_* (<= 0) on error. */
int32_t hyd_resolve_cwd(char *out_buf, uint32_t out_cap);

/* --- Fast PNG RGBA8 Encoder (dlopen libz, zero link-time -lz dependency) --- */

/* Returns the worst-case PNG byte size for `width x height` RGBA8 pixels using
 * dynamically loaded libz (`compressBound`), or 0 on invalid/overflowing dims
 * or when libz is unavailable. */
uint64_t hyd_png_encode_bound(uint32_t width, uint32_t height);

/* Encodes `width x height` tightly packed RGBA8 pixels (`rgba_len >= w * h * 4`)
 * into caller-owned `out_buf` (`out_cap` bytes) as a spec-compliant 8-bit RGBA PNG
 * using dynamically loaded libz (`Z_BEST_SPEED`, Sub filter). Returns exact PNG
 * byte length (> 0) on success, or HYD_IO_ERR_* (<= 0) on error/unavailable. */
int32_t hyd_png_encode_rgba(const uint8_t *rgba, uint64_t rgba_len,
                            uint32_t width, uint32_t height,
                            uint8_t *out_buf, uint32_t out_cap);

/* --- Set-of-Mark RGBA8 Overlay & Visual Diff (zero-dependency C11) --- */

/* Draws up to 1024 clipped 2px high-contrast bounding boxes and filled label
 * pills with a built-in 5x7 ASCII bitmap font directly onto tightly packed
 * RGBA8 pixels. `rects8` stores `8 * count` int32_t entries:
 *   [box_x, box_y, box_w, box_h, label_x, label_y, label_w, label_h].
 * `colors` stores packed `0xRRGGBBAA` colors (alpha forced to 255 on draw).
 * Returns 0 on success or HYD_IO_ERR_INVALID_ARG on invalid arguments/bounds. */
int32_t hyd_som_draw_rgba(uint8_t *rgba, uint64_t rgba_len,
                          uint32_t width, uint32_t height,
                          uint32_t count,
                          const int32_t *rects8,
                          const uint32_t *colors,
                          const uint8_t *labels_buf, uint64_t labels_buf_len,
                          const uint32_t *label_offsets,
                          const uint32_t *label_lens);

/* Compares two tightly packed RGBA8 frames of equal dimensions (`width x height`).
 * A pixel is counted as changed iff any RGB channel differs by strictly more
 * than `channel_tolerance`. Writes changed count to `*out_changed_pixels` and
 * tight bbox `[x, y, w, h]` (all zeros when unchanged) to `out_bbox4`.
 * Returns 0 on success or HYD_IO_ERR_INVALID_ARG on invalid arguments/bounds. */
int32_t hyd_rgba_visual_diff(const uint8_t *prev_rgba, uint64_t prev_len,
                             const uint8_t *curr_rgba, uint64_t curr_len,
                             uint32_t width, uint32_t height,
                             uint8_t channel_tolerance,
                             uint64_t *out_changed_pixels,
                             uint32_t out_bbox4[4]);

/* Downscales tightly packed RGBA8 pixels from (src_w x src_h) to (dst_w x dst_h)
 * using overflow-safe integer box averaging. Requires dimensions in 1..16384
 * and dst_w <= src_w, dst_h <= src_h. Returns 0 or HYD_IO_ERR_INVALID_ARG. */
int32_t hyd_rgba_downscale(const uint8_t *src, uint64_t src_len,
                           uint32_t src_w, uint32_t src_h,
                           uint8_t *dst, uint64_t dst_len,
                           uint32_t dst_w, uint32_t dst_h);

#ifdef __cplusplus
}
#endif

#endif
