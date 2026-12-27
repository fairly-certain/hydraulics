#include "hydraulics_audio.h"

#if defined(__APPLE__)

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HYD_TEST_NO_MORE_DATA ((OSStatus)0x6879544Eu) /* 'hyTN' */
#define HYD_CA_ERR_NO_MORE_DATA ((OSStatus)0x6879644Eu) /* 'hydN' */
#define HYD_TEST_FRAME_COUNT  1024u
#define HYD_TEST_NUM_BLOCKS   6u
#define HYD_TEST_MAX_PKTS     16u
#define HYD_TEST_PKT_CAP      4096u

extern int32_t hyd_audio_validate_ca_fill_result(OSStatus st, UInt32 out_packets,
                                                 UInt32 out_byte_size, size_t dst_cap,
                                                 size_t *out_frames);

static int check_fail(const char *expr, int line) {
    fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    return 1;
}

#define CHECK(expr) do { if (!(expr)) { return check_fail(#expr, __LINE__); } } while (0)

typedef struct EncInputCtx {
    const int16_t *pcm;
    UInt32 total_frames;
    UInt32 pos;
} EncInputCtx;

static OSStatus enc_input_cb(AudioConverterRef converter,
                             UInt32 *ioNumberDataPackets,
                             AudioBufferList *ioData,
                             AudioStreamPacketDescription **outDataPacketDescription,
                             void *inUserData) {
    (void)converter;
    if (outDataPacketDescription != NULL) {
        *outDataPacketDescription = NULL;
    }
    EncInputCtx *ctx = (EncInputCtx *)inUserData;
    if (ctx == NULL || ctx->pos >= ctx->total_frames) {
        *ioNumberDataPackets = 0u;
        return HYD_TEST_NO_MORE_DATA;
    }
    UInt32 remaining = ctx->total_frames - ctx->pos;
    UInt32 take = (*ioNumberDataPackets < remaining) ? *ioNumberDataPackets : remaining;
    ioData->mNumberBuffers = 1u;
    ioData->mBuffers[0].mNumberChannels = HYD_AUDIO_CHANNELS;
    ioData->mBuffers[0].mDataByteSize = take * HYD_AUDIO_FRAME_BYTES;
    ioData->mBuffers[0].mData =
        (void *)(uintptr_t)(ctx->pcm + (size_t)ctx->pos * HYD_AUDIO_CHANNELS);
    *ioNumberDataPackets = take;
    ctx->pos += take;
    return noErr;
}

static size_t wrap_adts(const uint8_t *raw, size_t raw_len,
                        uint8_t *dst, size_t dst_cap) {
    size_t frame_len = raw_len + 7u;
    if (frame_len > dst_cap || frame_len > 0x1FFFu) {
        return 0u;
    }
    uint32_t profile = 1u;  /* AAC-LC = AOT 2 - 1 */
    uint32_t freq_idx = 3u; /* 48000 Hz */
    uint32_t chan_cfg = 2u; /* stereo */
    dst[0] = 0xFFu;
    dst[1] = 0xF1u;
    dst[2] = (uint8_t)(((profile & 0x03u) << 6u) |
                       ((freq_idx & 0x0Fu) << 2u) |
                       ((chan_cfg >> 2u) & 0x01u));
    dst[3] = (uint8_t)(((chan_cfg & 0x03u) << 6u) |
                       ((frame_len >> 11u) & 0x03u));
    dst[4] = (uint8_t)((frame_len >> 3u) & 0xFFu);
    dst[5] = (uint8_t)(((frame_len & 0x07u) << 5u) | 0x1Fu);
    dst[6] = 0xFCu;
    memcpy(dst + 7u, raw, raw_len);
    return frame_len;
}

static int test_aac_audiotoolbox_roundtrip(void) {
    CHECK(hyd_audio_is_ffmpeg_loaded() == 0);

    const UInt32 total_frames = HYD_TEST_FRAME_COUNT * HYD_TEST_NUM_BLOCKS;
    int16_t *src_pcm = (int16_t *)calloc((size_t)total_frames * HYD_AUDIO_CHANNELS,
                                         sizeof(int16_t));
    CHECK(src_pcm != NULL);
    for (UInt32 i = 0u; i < total_frames; i++) {
        double angle = (2.0 * 3.14159265358979323846 * 440.0 * (double)i) /
                       (double)HYD_AUDIO_SAMPLE_RATE;
        int16_t s = (int16_t)lrint(sin(angle) * 12000.0);
        src_pcm[(size_t)i * 2u] = s;
        src_pcm[(size_t)i * 2u + 1u] = (int16_t)(-s);
    }

    AudioStreamBasicDescription pcm_asbd;
    memset(&pcm_asbd, 0, sizeof(pcm_asbd));
    pcm_asbd.mSampleRate = (Float64)HYD_AUDIO_SAMPLE_RATE;
    pcm_asbd.mFormatID = kAudioFormatLinearPCM;
    pcm_asbd.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked;
    pcm_asbd.mBytesPerPacket = HYD_AUDIO_FRAME_BYTES;
    pcm_asbd.mFramesPerPacket = 1u;
    pcm_asbd.mBytesPerFrame = HYD_AUDIO_FRAME_BYTES;
    pcm_asbd.mChannelsPerFrame = HYD_AUDIO_CHANNELS;
    pcm_asbd.mBitsPerChannel = 16u;

    AudioStreamBasicDescription aac_asbd;
    memset(&aac_asbd, 0, sizeof(aac_asbd));
    aac_asbd.mSampleRate = (Float64)HYD_AUDIO_SAMPLE_RATE;
    aac_asbd.mFormatID = kAudioFormatMPEG4AAC;
    aac_asbd.mFormatFlags = kMPEG4Object_AAC_LC;
    aac_asbd.mFramesPerPacket = HYD_TEST_FRAME_COUNT;
    aac_asbd.mChannelsPerFrame = HYD_AUDIO_CHANNELS;

    AudioConverterRef enc = NULL;
    OSStatus st = AudioConverterNew(&pcm_asbd, &aac_asbd, &enc);
    if (st != noErr || enc == NULL) {
        free(src_pcm);
        CHECK(st == noErr && enc != NULL);
    }

    uint8_t pkts[HYD_TEST_MAX_PKTS][HYD_TEST_PKT_CAP];
    UInt32 pkt_lens[HYD_TEST_MAX_PKTS];
    size_t pkt_count = 0u;
    EncInputCtx in_ctx = { src_pcm, total_frames, 0u };

    while (pkt_count < HYD_TEST_MAX_PKTS) {
        UInt32 out_pkts = 1u;
        AudioBufferList out_abl;
        out_abl.mNumberBuffers = 1u;
        out_abl.mBuffers[0].mNumberChannels = HYD_AUDIO_CHANNELS;
        out_abl.mBuffers[0].mDataByteSize = HYD_TEST_PKT_CAP;
        out_abl.mBuffers[0].mData = pkts[pkt_count];
        AudioStreamPacketDescription pkt_desc;
        memset(&pkt_desc, 0, sizeof(pkt_desc));

        st = AudioConverterFillComplexBuffer(enc, enc_input_cb, &in_ctx,
                                             &out_pkts, &out_abl, &pkt_desc);
        if (st != noErr && st != HYD_TEST_NO_MORE_DATA) {
            (void)AudioConverterDispose(enc);
            free(src_pcm);
            CHECK(st == noErr || st == HYD_TEST_NO_MORE_DATA);
        }
        if (out_pkts == 0u || pkt_desc.mDataByteSize == 0u) {
            break;
        }
        pkt_lens[pkt_count] = pkt_desc.mDataByteSize;
        pkt_count += 1u;
        if (st == HYD_TEST_NO_MORE_DATA) {
            break;
        }
    }
    (void)AudioConverterDispose(enc);
    free(src_pcm);
    CHECK(pkt_count >= 4u);

    /* Android MediaCodec 2-byte AudioSpecificConfig: AAC-LC, 48 kHz, stereo. */
    const uint8_t asc[2] = { 0x11u, 0x90u };
    uint64_t dec = hyd_adec_open(HYD_AUDIO_AAC, asc, sizeof(asc));
    CHECK(dec != 0u);
    CHECK(hyd_audio_is_ffmpeg_loaded() == 0);

    int16_t pcm_out[2048u * HYD_AUDIO_CHANNELS];
    int peak = 0;
    size_t decoded_pkts = 0u;
    for (size_t i = 0u; i < pkt_count; i++) {
        int32_t frames = hyd_adec_decode(dec, pkts[i], pkt_lens[i],
                                         pcm_out, 2048u);
        if (frames < 0) {
            hyd_adec_close(dec);
            CHECK(frames >= 0);
        }
        if (frames > 0) {
            CHECK(frames == (int32_t)HYD_TEST_FRAME_COUNT);
            decoded_pkts += 1u;
            for (int32_t s = 0; s < frames * (int32_t)HYD_AUDIO_CHANNELS; s++) {
                int v = abs((int)pcm_out[s]);
                if (v > peak) {
                    peak = v;
                }
            }
        }
    }
    CHECK(decoded_pkts >= 3u);
    CHECK(peak > 1000);

    /* Reset decoder via hyd_adec_set_extradata and verify clean re-decode. */
    CHECK(hyd_adec_set_extradata(dec, asc, sizeof(asc)) == 0);
    int peak_after = 0;
    size_t decoded_after = 0u;
    for (size_t i = 0u; i < pkt_count; i++) {
        int32_t frames = hyd_adec_decode(dec, pkts[i], pkt_lens[i],
                                         pcm_out, 2048u);
        if (frames < 0) {
            hyd_adec_close(dec);
            CHECK(frames >= 0);
        }
        if (frames > 0) {
            CHECK(frames == (int32_t)HYD_TEST_FRAME_COUNT);
            decoded_after += 1u;
            for (int32_t s = 0; s < frames * (int32_t)HYD_AUDIO_CHANNELS; s++) {
                int v = abs((int)pcm_out[s]);
                if (v > peak_after) {
                    peak_after = v;
                }
            }
        }
    }
    CHECK(decoded_after >= 3u);
    CHECK(peak_after > 1000);

    /* Verify ADTS header stripping on a wrapped packet. */
    uint8_t adts_pkt[HYD_TEST_PKT_CAP + 7u];
    size_t adts_len = wrap_adts(pkts[pkt_count / 2u], pkt_lens[pkt_count / 2u],
                                adts_pkt, sizeof(adts_pkt));
    CHECK(adts_len > 7u);
    int32_t adts_frames = hyd_adec_decode(dec, adts_pkt, adts_len,
                                          pcm_out, 2048u);
    CHECK(adts_frames == (int32_t)HYD_TEST_FRAME_COUNT);

    hyd_adec_close(dec);
    CHECK(hyd_audio_is_ffmpeg_loaded() == 0);
    return 0;
}

static int test_coreaudio_output(void) {
    CHECK(hyd_audio_is_sdl3_loaded() == 0);
    int32_t probe = hyd_aout_probe_coreaudio();
    int16_t silence[960u * HYD_AUDIO_CHANNELS];
    memset(silence, 0, sizeof(silence));

    if (probe == 1) {
        uint32_t backend = 0u;
        uint64_t out = hyd_aout_open("hyd-test", HYD_AOUT_AUTO, 20u, &backend);
        CHECK(out != 0u);
        CHECK(backend == (uint32_t)HYD_AOUT_COREAUDIO);
        CHECK(hyd_aout_push_pcm(out, silence, 960u) == 960);
        CHECK(hyd_aout_queued_frames(out) >= 0);
        HydAudioStats st;
        memset(&st, 0, sizeof(st));
        CHECK(hyd_aout_get_stats(out, &st) == 0);
        CHECK(st.frames_pushed == 960u);
        CHECK(st.ring_capacity_frames >= 4096u);
        hyd_aout_close(out);
        CHECK(hyd_audio_is_sdl3_loaded() == 0);
    } else {
        uint32_t backend = 0u;
        uint64_t out = hyd_aout_open("hyd-test-null", HYD_AOUT_NULL, 20u, &backend);
        CHECK(out != 0u);
        CHECK(backend == (uint32_t)HYD_AOUT_NULL);
        CHECK(hyd_aout_push_pcm(out, silence, 960u) == 960);
        CHECK(hyd_aout_queued_frames(out) == 960);
        HydAudioStats st;
        memset(&st, 0, sizeof(st));
        CHECK(hyd_aout_get_stats(out, &st) == 0);
        CHECK(st.frames_pushed == 960u);
        CHECK(st.ring_capacity_frames >= 4096u);
        hyd_aout_close(out);
        CHECK(hyd_audio_is_sdl3_loaded() == 0);
    }
    return 0;
}

static int test_raw_and_invalid_handles(void) {
    uint64_t raw = hyd_adec_open(HYD_AUDIO_RAW, NULL, 0u);
    CHECK(raw != 0u);
    const uint8_t bytes[8] = {
        0x01u, 0x00u, 0xFFu, 0xFFu,
        0xE8u, 0x03u, 0x30u, 0xF8u,
    };
    int16_t pcm[4] = { 0, 0, 0, 0 };
    CHECK(hyd_adec_decode(raw, bytes, sizeof(bytes), pcm, 2u) == 2);
    CHECK(pcm[0] == 1 && pcm[1] == -1 && pcm[2] == 1000 && pcm[3] == -2000);
    CHECK(hyd_adec_decode(raw, bytes, 3u, pcm, 2u) == HYD_AUDIO_ERR_INVALID_ARG);
    CHECK(hyd_adec_decode(raw, bytes, sizeof(bytes), pcm, 1u) ==
          HYD_AUDIO_ERR_BUFFER_TOO_SMALL);
    hyd_adec_close(raw);

    CHECK(hyd_adec_decode(0u, bytes, sizeof(bytes), pcm, 2u) ==
          HYD_AUDIO_ERR_INVALID_HANDLE);
    CHECK(hyd_adec_decode(0xDEADBEEFULL, bytes, sizeof(bytes), pcm, 2u) ==
          HYD_AUDIO_ERR_INVALID_HANDLE);
    CHECK(hyd_adec_set_extradata(0u, bytes, 2u) == HYD_AUDIO_ERR_INVALID_HANDLE);
    CHECK(hyd_adec_set_extradata(0xDEADBEEFULL, bytes, 2u) ==
          HYD_AUDIO_ERR_INVALID_HANDLE);
    hyd_adec_close(0u);
    hyd_adec_close(0xDEADBEEFULL);

    CHECK(hyd_aout_open("bad", 99u, 20u, NULL) == 0u);
    CHECK(hyd_aout_push_pcm(0u, pcm, 1u) == HYD_AUDIO_ERR_INVALID_HANDLE);
    CHECK(hyd_aout_push_pcm(0xDEADBEEFULL, pcm, 1u) ==
          HYD_AUDIO_ERR_INVALID_HANDLE);
    CHECK(hyd_aout_queued_frames(0u) == HYD_AUDIO_ERR_INVALID_HANDLE);
    CHECK(hyd_aout_queued_frames(0xDEADBEEFULL) == HYD_AUDIO_ERR_INVALID_HANDLE);
    HydAudioStats st;
    memset(&st, 0, sizeof(st));
    CHECK(hyd_aout_get_stats(0u, &st) == HYD_AUDIO_ERR_INVALID_HANDLE);
    hyd_aout_close(0u);
    hyd_aout_close(0xDEADBEEFULL);

    CHECK(hyd_audio_is_ffmpeg_loaded() == 0);
    CHECK(hyd_audio_is_sdl3_loaded() == 0);
    return 0;
}

typedef struct MonoEncInputCtx {
    const int16_t *pcm;
    UInt32 total_frames;
    UInt32 pos;
} MonoEncInputCtx;

static OSStatus mono_enc_input_cb(AudioConverterRef converter,
                                  UInt32 *ioNumberDataPackets,
                                  AudioBufferList *ioData,
                                  AudioStreamPacketDescription **outDataPacketDescription,
                                  void *inUserData) {
    (void)converter;
    if (outDataPacketDescription != NULL) {
        *outDataPacketDescription = NULL;
    }
    MonoEncInputCtx *ctx = (MonoEncInputCtx *)inUserData;
    if (ctx == NULL || ctx->pos >= ctx->total_frames) {
        *ioNumberDataPackets = 0u;
        return HYD_TEST_NO_MORE_DATA;
    }
    UInt32 remaining = ctx->total_frames - ctx->pos;
    UInt32 take = (*ioNumberDataPackets < remaining) ? *ioNumberDataPackets : remaining;
    ioData->mNumberBuffers = 1u;
    ioData->mBuffers[0].mNumberChannels = 1u;
    ioData->mBuffers[0].mDataByteSize = take * 2u;
    ioData->mBuffers[0].mData = (void *)(uintptr_t)(ctx->pcm + (size_t)ctx->pos);
    *ioNumberDataPackets = take;
    ctx->pos += take;
    return noErr;
}

static int test_aac_error_validation_and_non_default_asc(void) {
    CHECK(hyd_audio_is_ffmpeg_loaded() == 0);

    /* 1. Direct contract checks on AudioConverterFillComplexBuffer validation:
     *    unexpected OSStatus MUST fail even if out_packets still holds pre-filled dst_cap,
     *    and mDataByteSize MUST match out_packets * 4. */
    size_t got = 999u;
    CHECK(hyd_audio_validate_ca_fill_result(
              (OSStatus)0x666D743F, 2048u, 2048u * HYD_AUDIO_FRAME_BYTES, 2048u, &got) ==
          HYD_AUDIO_ERR_FAILED);
    CHECK(got == 0u);
    CHECK(hyd_audio_validate_ca_fill_result(
              -50, 1024u, 1024u * HYD_AUDIO_FRAME_BYTES, 2048u, &got) ==
          HYD_AUDIO_ERR_FAILED);
    CHECK(got == 0u);
    /* Pre-filled out_packets=2048 with mDataByteSize=0 or mismatched byte size fails. */
    CHECK(hyd_audio_validate_ca_fill_result(noErr, 2048u, 0u, 2048u, &got) ==
          HYD_AUDIO_ERR_FAILED);
    CHECK(hyd_audio_validate_ca_fill_result(
              noErr, 2048u, 1024u * HYD_AUDIO_FRAME_BYTES, 2048u, &got) ==
          HYD_AUDIO_ERR_FAILED);
    /* Unaligned mDataByteSize or out_packets > dst_cap fails. */
    CHECK(hyd_audio_validate_ca_fill_result(noErr, 10u, 39u, 2048u, &got) ==
          HYD_AUDIO_ERR_FAILED);
    CHECK(hyd_audio_validate_ca_fill_result(
              noErr, 2049u, 2049u * HYD_AUDIO_FRAME_BYTES, 2048u, &got) ==
          HYD_AUDIO_ERR_FAILED);
    /* Valid noErr and explicit user EOF sentinel succeed with exact frame counts. */
    CHECK(hyd_audio_validate_ca_fill_result(
              noErr, 1024u, 1024u * HYD_AUDIO_FRAME_BYTES, 2048u, &got) == 0);
    CHECK(got == 1024u);
    CHECK(hyd_audio_validate_ca_fill_result(
              HYD_CA_ERR_NO_MORE_DATA, 512u, 512u * HYD_AUDIO_FRAME_BYTES, 2048u, &got) == 0);
    CHECK(got == 512u);
    CHECK(hyd_audio_validate_ca_fill_result(
              HYD_CA_ERR_NO_MORE_DATA, 0u, 2048u * HYD_AUDIO_FRAME_BYTES, 2048u, &got) == 0);
    CHECK(got == 0u);

    /* 2. Non-default ASC: 44.1 kHz mono AAC-LC -> resampled & upmixed to 48 kHz stereo PCM. */
    const UInt32 in_rate = 44100u;
    const UInt32 total_frames = HYD_TEST_FRAME_COUNT * HYD_TEST_NUM_BLOCKS;
    int16_t *src_mono = (int16_t *)calloc((size_t)total_frames, sizeof(int16_t));
    CHECK(src_mono != NULL);
    for (UInt32 i = 0u; i < total_frames; i++) {
        double angle = (2.0 * 3.14159265358979323846 * 440.0 * (double)i) / (double)in_rate;
        src_mono[i] = (int16_t)lrint(sin(angle) * 14000.0);
    }

    AudioStreamBasicDescription pcm_mono;
    memset(&pcm_mono, 0, sizeof(pcm_mono));
    pcm_mono.mSampleRate = (Float64)in_rate;
    pcm_mono.mFormatID = kAudioFormatLinearPCM;
    pcm_mono.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked;
    pcm_mono.mBytesPerPacket = 2u;
    pcm_mono.mFramesPerPacket = 1u;
    pcm_mono.mBytesPerFrame = 2u;
    pcm_mono.mChannelsPerFrame = 1u;
    pcm_mono.mBitsPerChannel = 16u;

    AudioStreamBasicDescription aac_mono;
    memset(&aac_mono, 0, sizeof(aac_mono));
    aac_mono.mSampleRate = (Float64)in_rate;
    aac_mono.mFormatID = kAudioFormatMPEG4AAC;
    aac_mono.mFormatFlags = kMPEG4Object_AAC_LC;
    aac_mono.mFramesPerPacket = HYD_TEST_FRAME_COUNT;
    aac_mono.mChannelsPerFrame = 1u;

    AudioConverterRef enc = NULL;
    OSStatus st = AudioConverterNew(&pcm_mono, &aac_mono, &enc);
    if (st != noErr || enc == NULL) {
        free(src_mono);
        CHECK(st == noErr && enc != NULL);
    }

    uint8_t pkts[HYD_TEST_MAX_PKTS][HYD_TEST_PKT_CAP];
    UInt32 pkt_lens[HYD_TEST_MAX_PKTS];
    size_t pkt_count = 0u;
    MonoEncInputCtx in_ctx = { src_mono, total_frames, 0u };

    while (pkt_count < HYD_TEST_MAX_PKTS) {
        UInt32 out_pkts = 1u;
        AudioBufferList out_abl;
        out_abl.mNumberBuffers = 1u;
        out_abl.mBuffers[0].mNumberChannels = 1u;
        out_abl.mBuffers[0].mDataByteSize = HYD_TEST_PKT_CAP;
        out_abl.mBuffers[0].mData = pkts[pkt_count];
        AudioStreamPacketDescription pkt_desc;
        memset(&pkt_desc, 0, sizeof(pkt_desc));

        st = AudioConverterFillComplexBuffer(enc, mono_enc_input_cb, &in_ctx,
                                             &out_pkts, &out_abl, &pkt_desc);
        if (st != noErr && st != HYD_TEST_NO_MORE_DATA) {
            (void)AudioConverterDispose(enc);
            free(src_mono);
            CHECK(st == noErr || st == HYD_TEST_NO_MORE_DATA);
        }
        if (out_pkts == 0u || pkt_desc.mDataByteSize == 0u) {
            break;
        }
        pkt_lens[pkt_count] = pkt_desc.mDataByteSize;
        pkt_count += 1u;
        if (st == HYD_TEST_NO_MORE_DATA) {
            break;
        }
    }
    (void)AudioConverterDispose(enc);
    free(src_mono);
    CHECK(pkt_count >= 4u);

    /* 2-byte AudioSpecificConfig: AAC-LC (AOT=2), 44.1 kHz (idx=4), mono (ch=1). */
    const uint8_t asc_44k1_mono[2] = { 0x12u, 0x08u };
    uint64_t dec = hyd_adec_open(HYD_AUDIO_AAC, asc_44k1_mono, sizeof(asc_44k1_mono));
    CHECK(dec != 0u);
    CHECK(hyd_audio_is_ffmpeg_loaded() == 0);

    int16_t pcm_out[4096u * HYD_AUDIO_CHANNELS];
    size_t total_decoded = 0u;
    int peak_l = 0;
    int peak_r = 0;
    for (size_t i = 0u; i < pkt_count; i++) {
        int32_t frames = hyd_adec_decode(dec, pkts[i], pkt_lens[i], pcm_out, 4096u);
        if (frames < 0) {
            hyd_adec_close(dec);
            CHECK(frames >= 0);
        }
        total_decoded += (size_t)frames;
        for (int32_t f = 0; f < frames; f++) {
            int lv = abs((int)pcm_out[(size_t)f * 2u]);
            int rv = abs((int)pcm_out[(size_t)f * 2u + 1u]);
            if (lv > peak_l) {
                peak_l = lv;
            }
            if (rv > peak_r) {
                peak_r = rv;
            }
        }
    }
    CHECK(total_decoded >= 3000u);
    CHECK(peak_l > 1000);
    CHECK(peak_r > 1000);

    /* 3. Invalid ASC rejection via hyd_adec_set_extradata without triggering FFmpeg. */
    const uint8_t bad_asc_short[1] = { 0x11u };
    const uint8_t bad_asc_freq[2] = { 0x16u, 0x90u }; /* freq_idx = 13 (reserved) */
    const uint8_t bad_asc_aot0[2] = { 0x01u, 0x90u }; /* AOT = 0 (invalid) */
    CHECK(hyd_adec_set_extradata(dec, bad_asc_short, sizeof(bad_asc_short)) ==
          HYD_AUDIO_ERR_FAILED);
    CHECK(hyd_adec_set_extradata(dec, bad_asc_freq, sizeof(bad_asc_freq)) ==
          HYD_AUDIO_ERR_FAILED);
    CHECK(hyd_adec_set_extradata(dec, bad_asc_aot0, sizeof(bad_asc_aot0)) ==
          HYD_AUDIO_ERR_FAILED);

    /* 4. Malformed AAC packets on a live AudioToolbox decoder must NEVER return
     *    bogus pre-filled capacity frames and must report HYD_AUDIO_ERR_FAILED
     *    once AudioToolbox's internal error/priming window trips. */
    const uint8_t asc_48k_stereo[2] = { 0x11u, 0x90u };
    uint64_t err_dec = hyd_adec_open(HYD_AUDIO_AAC, asc_48k_stereo, sizeof(asc_48k_stereo));
    CHECK(err_dec != 0u);
    const uint8_t malformed_pkt[16] = {
        0x20u, 0xFFu, 0xFFu, 0xFFu, 0x00u, 0xAAu, 0x55u, 0xFFu,
        0x12u, 0x34u, 0x56u, 0x78u, 0x9Au, 0xBCu, 0xDEu, 0xF0u,
    };
    int seen_err = 0;
    for (int i = 0; i < 6; i++) {
        memset(pcm_out, 0x5A, sizeof(pcm_out));
        int32_t rc = hyd_adec_decode(err_dec, malformed_pkt, sizeof(malformed_pkt),
                                     pcm_out, 4096u);
        CHECK(rc == 0 || rc == HYD_AUDIO_ERR_FAILED);
        if (rc == HYD_AUDIO_ERR_FAILED) {
            seen_err++;
        }
    }
    CHECK(seen_err >= 1);
    hyd_adec_close(err_dec);

    hyd_adec_close(dec);
    CHECK(hyd_audio_is_ffmpeg_loaded() == 0);
    return 0;
}

int main(void) {
    if (test_aac_audiotoolbox_roundtrip() != 0) {
        return 1;
    }
    if (test_aac_error_validation_and_non_default_asc() != 0) {
        return 1;
    }
    if (test_coreaudio_output() != 0) {
        return 1;
    }
    if (test_raw_and_invalid_handles() != 0) {
        return 1;
    }
    printf("PASS: test_macos_audio (ffmpeg_loaded=0, sdl3_loaded=0)\n");
    return 0;
}

#else

int main(void) {
    return (hyd_aout_probe_coreaudio() == 0) ? 0 : 1;
}

#endif
