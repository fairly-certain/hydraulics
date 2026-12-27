#ifndef HYDRAULICS_AUDIO_H
#define HYDRAULICS_AUDIO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Fixed output format for all decoders and audio outputs (48 kHz stereo S16LE). */
#define HYD_AUDIO_SAMPLE_RATE 48000u
#define HYD_AUDIO_CHANNELS    2u
#define HYD_AUDIO_FRAME_BYTES 4u

/* Audio wire codec IDs matching scrcpy v5.2 and hydraulics.proto. */
#define HYD_AUDIO_OPUS 0x6f707573u
#define HYD_AUDIO_AAC  0x00616163u
#define HYD_AUDIO_FLAC 0x666c6163u
#define HYD_AUDIO_RAW  0x00726177u

/* Audio output backend selection / active backend tags. */
enum HydAudioOutBackend {
    HYD_AOUT_AUTO = 0,
    HYD_AOUT_PIPEWIRE = 1,
    HYD_AOUT_SDL3 = 2,
    HYD_AOUT_NULL = 3,
    HYD_AOUT_COREAUDIO = 4,
};

/* Negative error codes returned by hyd_adec_* and hyd_aout_* functions. */
enum HydAudioErr {
    HYD_AUDIO_ERR_INVALID_HANDLE = -1,
    HYD_AUDIO_ERR_INVALID_ARG = -2,
    HYD_AUDIO_ERR_UNAVAILABLE = -3,
    HYD_AUDIO_ERR_FAILED = -4,
    HYD_AUDIO_ERR_BUFFER_TOO_SMALL = -5,
};

/* Lock-free ring / output statistics mirroring AudioStats in audio.blood. */
typedef struct HydAudioStats {
    uint64_t frames_pushed;
    uint64_t frames_played;
    uint64_t frames_dropped;
    uint64_t underrun_events;
    uint64_t underrun_frames;
    uint32_t ring_capacity_frames;
    uint32_t queued_frames;
} HydAudioStats;

/* Opens an audio decoder outputting interleaved 48000 Hz stereo S16LE PCM.
 * - HYD_AUDIO_OPUS: dynamically loads libopus.so.0 / libopus.dylib (no FFmpeg).
 * - HYD_AUDIO_RAW:  pass-through for interleaved S16LE stereo PCM.
 * - HYD_AUDIO_AAC:  on macOS uses native AudioToolbox AudioConverter first,
 *   falling back to FFmpeg only if AudioConverter creation fails; elsewhere
 *   dynamically loads libavcodec/libavutil pinned to compile-time major versions.
 * - HYD_AUDIO_FLAC: pure-Blood decoding is preferred in Blood callers; native
 *   fallback dynamically loads libavcodec/libavutil.
 * Returns a non-zero opaque handle on success, or 0 on failure. */
uint64_t hyd_adec_open(uint32_t codec_id, const uint8_t *extradata,
                       size_t extradata_len);

/* Updates codec extradata (re-creating the AudioToolbox AAC converter on macOS
 * or re-opening the FFmpeg decoder context for AAC/FLAC).
 * Returns 0 on success or a negative HydAudioErr code. */
int32_t hyd_adec_set_extradata(uint64_t handle, const uint8_t *extradata,
                               size_t extradata_len);

/* Decodes one encoded packet into caller-supplied interleaved stereo S16LE PCM.
 * Returns decoded stereo frame count (>= 0) or a negative HydAudioErr code. */
int32_t hyd_adec_decode(uint64_t handle, const uint8_t *data, size_t len,
                        int16_t *pcm_out, uint32_t max_frames);

/* Closes and frees handle. Safe on 0 or any invalid/already-closed handle. */
void hyd_adec_close(uint64_t handle);

/* Returns 1 if libavcodec/libavutil is currently dynamically loaded in this
 * process by the audio decoder, or 0 otherwise. Never triggers dlopen(). */
int32_t hyd_audio_is_ffmpeg_loaded(void);

/* Returns 1 if libSDL3 is currently dynamically loaded in this process by the
 * audio output backend, or 0 otherwise. Never triggers dlopen(). */
int32_t hyd_audio_is_sdl3_loaded(void);

/* Probes whether the PipeWire daemon socket is currently reachable.
 * Returns 1 if available, 0 otherwise. */
int32_t hyd_aout_probe_pipewire(void);

/* Probes whether macOS CoreAudio has a default output device available.
 * Returns 1 if available, 0 otherwise (always 0 on non-Apple platforms). */
int32_t hyd_aout_probe_coreaudio(void);

/* Opens a low-latency 48 kHz stereo S16LE audio output stream.
 * - HYD_AOUT_AUTO tries PipeWire (Linux) or CoreAudio (macOS) first, then SDL3.
 * - HYD_AOUT_PIPEWIRE / HYD_AOUT_COREAUDIO / HYD_AOUT_SDL3 require that backend.
 * - HYD_AOUT_NULL opens an in-memory SPSC ring sink for headless testing.
 * Writes the active HydAudioOutBackend to out_active_backend if non-NULL.
 * Returns a non-zero opaque handle on success, or 0 on failure. */
uint64_t hyd_aout_open(const char *app_name, uint32_t requested_backend,
                       uint32_t target_buffer_ms,
                       uint32_t *out_active_backend);

/* Pushes interleaved 48 kHz stereo S16LE frames into the output stream/ring.
 * On overflow, excess newest frames are dropped and tracked in HydAudioStats.
 * Returns frames accepted (>= 0) or a negative HydAudioErr code. */
int32_t hyd_aout_push_pcm(uint64_t handle, const int16_t *pcm,
                          uint32_t frames);

/* Returns currently queued stereo frames (>= 0) or negative on invalid handle. */
int32_t hyd_aout_queued_frames(uint64_t handle);

/* Copies current output statistics into out_stats. Returns 0 or negative. */
int32_t hyd_aout_get_stats(uint64_t handle, HydAudioStats *out_stats);

/* Closes and frees handle. Safe on 0 or any invalid/already-closed handle. */
void hyd_aout_close(uint64_t handle);

#ifdef __cplusplus
}
#endif

#endif
