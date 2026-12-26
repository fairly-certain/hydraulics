// SPDX-License-Identifier: Apache-2.0
package com.hydraulics.server;

import java.nio.ByteBuffer;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.CharsetDecoder;
import java.nio.charset.CodingErrorAction;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/**
 * Pure zero-Android-dependency production helpers shared by {@code Server},
 * {@code DaemonMain}, {@code BinderCallbacks}, {@code VideoAudioBridge}, and JVM {@code ShimUnitTests}.
 */
public final class ShimLogic {

    public static final double BOUNDS_EPS_PX = 1e-3;
    public static final int DEFAULT_CODEC_ALIGNMENT_FALLBACK = 8;

    // Locked HYD1 wire constants (must match hyd_hyd1.h and pkg/proto/hyd1.blood byte-for-byte).
    public static final int HYD1_MAGIC = 0x48594431;
    public static final int HYD1_PROTO_VERSION = 1;
    public static final int HYD1_FRAME_HEADER_LEN = 8;
    public static final int HYD1_AUTH_TOKEN_LEN = 16;
    public static final int HYD1_MAX_PAYLOAD_LEN = 67108864;
    public static final int HYD1_MAX_RPC_BODY_LEN = HYD1_MAX_PAYLOAD_LEN - 4;
    public static final int HYD1_MAX_CTRL_LEN = 262144;
    public static final int HYD1_MAX_TLV_COUNT = 128;
    public static final int HYD1_CLIENT_HELLO_FIXED_LEN = 30;

    // Frame types
    public static final int HYD1_FRAME_CLIENT_HELLO = 0x01;
    public static final int HYD1_FRAME_SERVER_HELLO = 0x02;
    public static final int HYD1_FRAME_ERROR = 0x03;
    public static final int HYD1_FRAME_VIDEO = 0x10;
    public static final int HYD1_FRAME_AUDIO = 0x11;
    public static final int HYD1_FRAME_CONTROL = 0x20;
    public static final int HYD1_FRAME_DEVICE_MSG = 0x21;
    public static final int HYD1_FRAME_STREAM_CTRL = 0x30;
    public static final int HYD1_FRAME_PING = 0x40;
    public static final int HYD1_FRAME_PONG = 0x41;
    public static final int HYD1_FRAME_RPC_REQ = 0x50;
    public static final int HYD1_FRAME_RPC_RESP = 0x51;

    // Stream IDs
    public static final int HYD1_STREAM_CTRL = 0;
    public static final int HYD1_STREAM_VIDEO = 1;
    public static final int HYD1_STREAM_AUDIO = 2;
    public static final int HYD1_STREAM_RPC_MIN = 3;

    // Frame flags
    public static final int HYD1_FLAG_CONFIG = 0x01;
    public static final int HYD1_FLAG_KEY_FRAME = 0x02;
    public static final int HYD1_FLAG_SESSION_RESET = 0x04;

    // Error codes
    public static final int HYD1_ERR_AUTH_FAILED = 1;
    public static final int HYD1_ERR_UNSUP_VERSION = 2;
    public static final int HYD1_ERR_INVALID_CONFIG = 3;
    public static final int HYD1_ERR_ENCODER_FAILED = 4;
    public static final int HYD1_ERR_DISPLAY_GONE = 5;
    public static final int HYD1_ERR_BUSY = 6;
    public static final int HYD1_ERR_RPC_FAILED = 7;
    public static final int HYD1_ERR_INTERNAL = 8;

    // Stream ctrl actions
    public static final int HYD1_SCTRL_SET_BITRATE = 1;
    public static final int HYD1_SCTRL_SET_MAX_FPS = 2;
    public static final int HYD1_SCTRL_REQUEST_KEYFRAME = 3;
    public static final int HYD1_SCTRL_PAUSE_STREAM = 4;
    public static final int HYD1_SCTRL_RESUME_STREAM = 5;
    public static final int HYD1_SCTRL_SWITCH_DISPLAY = 6;

    // Client capability bits
    public static final int HYD1_CAP_VIDEO = 0x0001;
    public static final int HYD1_CAP_AUDIO = 0x0002;
    public static final int HYD1_CAP_CONTROL = 0x0004;
    public static final int HYD1_CAP_RPC_ONLY = 0x0008;
    public static final int HYD1_CAP_ABR = 0x0010;
    public static final int HYD1_CAP_PAUSE_RESUME = 0x0020;

    // RPC opcodes
    public static final int HYD1_RPC_PING = 1;
    public static final int HYD1_RPC_STATUS = 2;
    public static final int HYD1_RPC_SHUTDOWN = 3;
    public static final int HYD1_RPC_SNAPSHOT = 10;
    public static final int HYD1_RPC_UI_TREE = 11;
    public static final int HYD1_RPC_INPUT = 12;
    public static final int HYD1_RPC_OPEN_URL = 13;
    public static final int HYD1_RPC_LAUNCH_APP = 14;
    public static final int HYD1_RPC_DEVICE_INFO = 15;

    // Snapshot RPC response header constants
    public static final int HYD1_SNAP_HEADER_LEN = 12;
    public static final int HYD1_SNAP_FMT_PNG = 1;
    public static final int HYD1_SNAP_FMT_JPEG = 2;
    public static final int HYD1_SNAP_FMT_RGBA = 3;
    public static final int HYD1_SNAP_FMT_WEBP = 4;

    // Agent RPC JSON validation limits
    public static final int MAX_RPC_JSON_BYTES = 65536;
    public static final int MAX_RPC_JSON_DEPTH = 16;
    public static final int MAX_RPC_TEXT_CHARS = 4096;
    public static final int MAX_RPC_URL_BYTES = 4096;
    public static final int MAX_RPC_PACKAGE_BYTES = 256;

    // TLV config tags (u16 tag + u16 len + value)
    public static final int HYD1_TLV_VIDEO = 0x0001;
    public static final int HYD1_TLV_AUDIO = 0x0002;
    public static final int HYD1_TLV_CONTROL = 0x0003;
    public static final int HYD1_TLV_VIDEO_CODEC = 0x0004;
    public static final int HYD1_TLV_AUDIO_CODEC = 0x0005;
    public static final int HYD1_TLV_MAX_SIZE = 0x0006;
    public static final int HYD1_TLV_VIDEO_BIT_RATE = 0x0007;
    public static final int HYD1_TLV_AUDIO_BIT_RATE = 0x0008;
    public static final int HYD1_TLV_MAX_FPS_MILLI = 0x0009;
    public static final int HYD1_TLV_DISPLAY_ID = 0x000A;
    public static final int HYD1_TLV_VIDEO_SOURCE = 0x000B;
    public static final int HYD1_TLV_AUDIO_SOURCE = 0x000C;
    public static final int HYD1_TLV_AUDIO_DUP = 0x000D;
    public static final int HYD1_TLV_CROP = 0x000E;
    public static final int HYD1_TLV_NEW_DISPLAY = 0x000F;
    public static final int HYD1_TLV_VIDEO_ENCODER = 0x0010;
    public static final int HYD1_TLV_AUDIO_ENCODER = 0x0011;
    public static final int HYD1_TLV_VIDEO_CODEC_OPTS = 0x0012;
    public static final int HYD1_TLV_AUDIO_CODEC_OPTS = 0x0013;
    public static final int HYD1_TLV_CAPTURE_ORIENT = 0x0014;
    public static final int HYD1_TLV_CAPTURE_ANGLE_MDEG = 0x0015;
    public static final int HYD1_TLV_STAY_AWAKE = 0x0016;
    public static final int HYD1_TLV_SHOW_TOUCHES = 0x0017;
    public static final int HYD1_TLV_POWER_OFF_CLOSE = 0x0018;
    public static final int HYD1_TLV_POWER_ON = 0x0019;
    public static final int HYD1_TLV_CLIPBOARD_AUTO = 0x001A;
    public static final int HYD1_TLV_DOWNSIZE_ERR = 0x001B;
    public static final int HYD1_TLV_CLEANUP = 0x001C;
    public static final int HYD1_TLV_DISPLAY_IME = 0x001D;
    public static final int HYD1_TLV_SCREEN_OFF_MS = 0x001E;
    public static final int HYD1_TLV_CAMERA_ID = 0x001F;
    public static final int HYD1_TLV_CAMERA_FACING = 0x0020;
    public static final int HYD1_TLV_CAMERA_SIZE = 0x0021;
    public static final int HYD1_TLV_CAMERA_FPS = 0x0022;
    public static final int HYD1_TLV_CAMERA_HIGH_SPD = 0x0023;
    public static final int HYD1_TLV_MIN_ALIGN = 0x0024;
    public static final int HYD1_TLV_IGNORE_ENC_CON = 0x0025;
    public static final int HYD1_TLV_FLEX_DISPLAY = 0x0026;
    public static final int HYD1_TLV_VD_DESTROY = 0x0027;
    public static final int HYD1_TLV_VD_SYSTEM_DEC = 0x0028;
    public static final int HYD1_TLV_LOG_LEVEL = 0x0029;

    public static final int MAX_TLV_STR_LEN = 4096;

    private ShimLogic() {}

    /**
     * Parses a trimmed decimal integer, returning {@code null} for {@code null}, empty,
     * non-numeric, or out-of-range strings.
     */
    public static Integer parseIntOrNull(String raw) {
        if (raw == null || raw.isEmpty()) { return null; }
        try { return Integer.parseInt(raw.trim()); } catch (NumberFormatException e) { return null; }
    }

    private static Integer parseStrictNonNegIntOrNull(String raw) {
        if (raw == null || raw.isEmpty()) { return null; }
        for (int i = 0; i < raw.length(); i++) {
            char c = raw.charAt(i);
            if (c < '0' || c > '9') { return null; }
        }
        try { return Integer.parseInt(raw); } catch (NumberFormatException e) { return null; }
    }

    /**
     * Validates {@code ImeCleanup} CLI arguments: exactly two unsigned decimal integers
     * {@code [displayId, policy]} where {@code displayId > 0} and {@code 0 <= policy <= 2}.
     * Returns {@code new int[]{displayId, policy}}, or {@code null} when invalid.
     */
    public static int[] parseImeCleanupArgs(String[] args) {
        if (args == null || args.length != 2) { return null; }
        Integer displayId = parseStrictNonNegIntOrNull(args[0]);
        Integer policy = parseStrictNonNegIntOrNull(args[1]);
        if (displayId == null || policy == null) { return null; }
        if (displayId <= 0 || policy < 0 || policy > 2) { return null; }
        return new int[]{displayId, policy};
    }

    /**
     * Returns {@code true} only when an in-process {@code setDisplayImePolicy} restore returned
     * {@code true} and a read-back query confirmed the exact expected {@code origPolicy}.
     */
    public static boolean isImeRestoreConfirmed(boolean setOk, int readBack, int origPolicy) {
        return setOk && origPolicy >= 0 && readBack == origPolicy;
    }

    /**
     * Decides whether the native cleanup watchdog must be armed for crash-path IME recovery.
     */
    public static boolean shouldArmImeWatchdog(boolean cleanupEnabled, boolean isCamera, int displayId,
                                                 boolean planImeChange, int plannedImePolicy, String serverPath) {
        return cleanupEnabled && !isCamera && displayId > 0 && planImeChange
                && plannedImePolicy >= 0 && plannedImePolicy <= 2
                && serverPath != null && !serverPath.isEmpty();
    }

    /**
     * Decides whether device setting mutations are permitted to proceed.
     * When {@code cleanupEnabled} is true, mutations require a running watchdog ({@code wdHandle != 0}).
     */
    public static boolean shouldApplyDeviceMutations(boolean cleanupEnabled, long wdHandle) {
        return !cleanupEnabled || wdHandle != 0;
    }

    /**
     * Decides whether a planned {@code display_ime_policy} mutation is permitted to proceed.
     * When {@code cleanupEnabled} is true, IME mutation requires both a running watchdog and
     * armed IME crash recovery ({@code needsImeWatchdog == true}).
     */
    public static boolean shouldApplyImeMutation(boolean cleanupEnabled, long wdHandle, boolean needsImeWatchdog) {
        return !cleanupEnabled || (wdHandle != 0 && needsImeWatchdog);
    }

    /**
     * Decides whether to pass {@code skipImeRestore = true} (watchdog stop code 2) on clean exit.
     */
    public static boolean shouldSkipWatchdogImeRestore(boolean appliedIme, boolean imeRestoredInProcess) {
        return !appliedIme || imeRestoredInProcess;
    }

    /**
     * Maps video pixel {@code (x, y)} in top-left origin {@code [0, screenW] x [0, screenH]} to
     * target display pixel coordinates in {@code [0, dstW] x [0, dstH]} using the exact inverse
     * column-major affine matrix from {@code nativeComputeAffineMatrix}.
     */
    public static boolean mapPoint(int x, int y, int screenW, int screenH, int dstW, int dstH,
                                   float[] m, float[] out) {
        if (screenW <= 0 || screenH <= 0) { return false; }
        if (m == null) {
            out[0] = (dstW > 0 && screenW != dstW) ? ((float) x * dstW / screenW) : x;
            out[1] = (dstH > 0 && screenH != dstH) ? ((float) y * dstH / screenH) : y;
            return true;
        }
        if (dstW <= 0 || dstH <= 0) { return false; }
        // gl_filter.blood uses OpenGL bottom-left normalized coordinates: u = x / videoW, v = 1 - y / videoH.
        double u = (double) x / screenW;
        double v = 1.0 - ((double) y / screenH);
        double u2 = m[0] * u + m[4] * v + m[12];
        double v2 = m[1] * u + m[5] * v + m[13];
        if (!Double.isFinite(u2) || !Double.isFinite(v2)) { return false; }
        double tx = u2 * dstW;
        double ty = (1.0 - v2) * dstH;
        if (tx < -BOUNDS_EPS_PX || ty < -BOUNDS_EPS_PX || tx > dstW + BOUNDS_EPS_PX || ty > dstH + BOUNDS_EPS_PX) {
            return false;
        }
        out[0] = (float) Math.max(0.0, Math.min(dstW, tx));
        out[1] = (float) Math.max(0.0, Math.min(dstH, ty));
        return true;
    }

    @FunctionalInterface
    public interface AlignmentProbe {
        Integer query();
    }

    /**
     * Thread-safe encoder alignment cache that returns an uncached 8 px fallback on transient
     * probe failures ({@code null} or thrown error) so a temporary failure never poisons later
     * lookups (M9).
     */
    public static final class AlignmentCache {
        private final int minSizeAlignment;
        private final boolean ignoreVideoEncoderConstraints;
        private volatile int cachedVideoAlignment;

        public AlignmentCache(int minSizeAlignment, boolean ignoreVideoEncoderConstraints) {
            this.minSizeAlignment = minSizeAlignment;
            this.ignoreVideoEncoderConstraints = ignoreVideoEncoderConstraints;
        }

        public int cachedAlignment() {
            return cachedVideoAlignment;
        }

        public int resolve(AlignmentProbe probe) {
            int cached = cachedVideoAlignment;
            if (cached > 0) {
                return cached;
            }
            synchronized (this) {
                cached = cachedVideoAlignment;
                if (cached > 0) {
                    return cached;
                }
                int minAlign = Math.max(1, minSizeAlignment);
                if (ignoreVideoEncoderConstraints) {
                    cachedVideoAlignment = minAlign;
                    return minAlign;
                }
                Integer codecAlign = null;
                try {
                    codecAlign = probe.query();
                } catch (Throwable ignored) {
                    codecAlign = null;
                }
                if (codecAlign == null) {
                    return Math.max(DEFAULT_CODEC_ALIGNMENT_FALLBACK, minAlign);
                }
                int effAlign = Math.max(codecAlign, minAlign);
                cachedVideoAlignment = effAlign;
                return effAlign;
            }
        }
    }

    // ---------- Big-endian binary helpers ----------

    public static int getU16Be(byte[] buf, int off) {
        return ((buf[off] & 0xFF) << 8) | (buf[off + 1] & 0xFF);
    }

    public static int getI32Be(byte[] buf, int off) {
        return ((buf[off] & 0xFF) << 24)
                | ((buf[off + 1] & 0xFF) << 16)
                | ((buf[off + 2] & 0xFF) << 8)
                | (buf[off + 3] & 0xFF);
    }

    public static long getI64Be(byte[] buf, int off) {
        return ((getI32Be(buf, off) & 0xFFFFFFFFL) << 32)
                | (getI32Be(buf, off + 4) & 0xFFFFFFFFL);
    }

    public static void putU16Be(byte[] buf, int off, int val) {
        buf[off] = (byte) ((val >>> 8) & 0xFF);
        buf[off + 1] = (byte) (val & 0xFF);
    }

    public static void putU32Be(byte[] buf, int off, int val) {
        buf[off] = (byte) ((val >>> 24) & 0xFF);
        buf[off + 1] = (byte) ((val >>> 16) & 0xFF);
        buf[off + 2] = (byte) ((val >>> 8) & 0xFF);
        buf[off + 3] = (byte) (val & 0xFF);
    }

    public static void putU64Be(byte[] buf, int off, long val) {
        putU32Be(buf, off, (int) (val >>> 32));
        putU32Be(buf, off + 4, (int) val);
    }

    // ---------- HYD1 TLV config ----------

    public static final class TlvConfig {
        public boolean video = true;
        public boolean audio = false;
        public boolean control = true;
        public int videoCodec = 0x68323634; // h264
        public int audioCodec = 0x6f707573; // opus
        public int maxSize = 0;
        public int videoBitRate = 8_000_000;
        public int audioBitRate = 128_000;
        public int maxFpsMilli = 0;
        public int displayId = 0;
        public int videoSource = 0;
        public String audioSource = "";
        public boolean audioDup = false;
        public String crop = "";
        public boolean hasNewDisplay = false;
        public String newDisplay = "";
        public String videoEncoder = "";
        public String audioEncoder = "";
        public String videoCodecOpts = "";
        public String audioCodecOpts = "";
        public int captureOrientOrd = 0;
        public boolean captureOrientLocked = false;
        public boolean captureOrientInitial = false;
        public int captureAngleMdeg = 0;
        public boolean stayAwake = false;
        public boolean showTouches = false;
        public boolean powerOffClose = false;
        public boolean powerOn = true;
        public boolean clipboardAuto = true;
        public boolean downsizeErr = true;
        public boolean cleanup = true;
        public int displayIme = -1;
        public long screenOffMs = -1L;
        public String cameraId = "";
        public int cameraFacing = -1;
        public String cameraSize = "";
        public int cameraFps = 0;
        public boolean cameraHighSpd = false;
        public int minAlign = 1;
        public boolean ignoreEncCon = false;
        public boolean flexDisplay = false;
        public boolean vdDestroy = true;
        public boolean vdSystemDec = true;
        public int logLevel = 2;
        public int unknownTagCount = 0;

        public long[] toIntParams() {
            long[] p = new long[45];
            p[0] = -1; // P_SCID unused in HYD1
            p[1] = 1;  // P_TUNNEL_FORWARD
            p[2] = video ? 1 : 0;
            p[3] = audio ? 1 : 0;
            p[4] = control ? 1 : 0;
            p[5] = videoCodec;
            p[6] = audioCodec;
            p[7] = maxSize;
            p[8] = videoBitRate;
            p[9] = audioBitRate;
            p[10] = maxFpsMilli;
            p[11] = displayId;
            p[16] = cleanup ? 1 : 0;
            p[17] = powerOffClose ? 1 : 0;
            p[18] = stayAwake ? 1 : 0;
            p[19] = showTouches ? 1 : 0;
            p[20] = clipboardAuto ? 1 : 0;
            p[21] = powerOn ? 1 : 0;
            p[23] = videoSource;
            p[24] = audioDup ? 1 : 0;
            p[25] = minAlign;
            p[26] = captureAngleMdeg;
            p[27] = captureOrientOrd;
            p[28] = captureOrientLocked ? 1 : 0;
            p[29] = captureOrientInitial ? 1 : 0;
            p[30] = downsizeErr ? 1 : 0;
            p[31] = screenOffMs;
            p[32] = vdDestroy ? 1 : 0;
            p[33] = vdSystemDec ? 1 : 0;
            p[35] = displayIme;
            p[36] = cameraFacing;
            p[37] = cameraFps;
            p[38] = cameraHighSpd ? 1 : 0;
            p[40] = 1000; // P_CAMERA_ZOOM_MILLI default 1.0x
            p[42] = ignoreEncCon ? 1 : 0;
            p[43] = flexDisplay ? 1 : 0;
            p[44] = logLevel;
            return p;
        }

        public String[] toStrParams() {
            String[] s = new String[11];
            s[0] = videoEncoder;
            s[1] = audioEncoder;
            s[2] = videoCodecOpts;
            s[3] = audioCodecOpts;
            s[4] = crop;
            s[5] = newDisplay;
            s[6] = ""; // S_VD_NAME
            s[7] = audioSource;
            s[8] = cameraId;
            s[9] = cameraSize;
            s[10] = ""; // S_CAMERA_AR
            return s;
        }
    }

    private static boolean readTlvBool(byte[] buf, int off, int vlen, int tag) {
        if (vlen != 1) {
            throw new IllegalArgumentException("TLV tag 0x" + Integer.toHexString(tag) + " expects len=1, got " + vlen);
        }
        int b = buf[off] & 0xFF;
        if (b == 0) {
            return false;
        }
        if (b == 1) {
            return true;
        }
        throw new IllegalArgumentException("TLV bool tag 0x" + Integer.toHexString(tag) + " expects 0 or 1, got " + b);
    }

    private static int readTlvI32(byte[] buf, int off, int vlen, int tag) {
        if (vlen != 4) {
            throw new IllegalArgumentException("TLV tag 0x" + Integer.toHexString(tag) + " expects len=4, got " + vlen);
        }
        return getI32Be(buf, off);
    }

    private static int readTlvU8OrI32(byte[] buf, int off, int vlen, int tag) {
        if (vlen == 1) {
            return buf[off] & 0xFF;
        }
        if (vlen == 4) {
            return getI32Be(buf, off);
        }
        throw new IllegalArgumentException("TLV tag 0x" + Integer.toHexString(tag) + " expects len=1 or 4, got " + vlen);
    }

    private static String audioSourceNameFromOrd(int ord) {
        switch (ord) {
            case 0: return "output";
            case 1: return "playback";
            case 2: return "mic";
            case 3: return "mic-unprocessed";
            case 4: return "mic-camcorder";
            case 5: return "mic-voice-recognition";
            case 6: return "mic-voice-communication";
            case 7: return "voice-call";
            case 8: return "voice-call-uplink";
            case 9: return "voice-call-downlink";
            case 10: return "voice-performance";
            default: return "output";
        }
    }

    private static long readTlvI64OrI32(byte[] buf, int off, int vlen, int tag) {
        if (vlen == 4) {
            return getI32Be(buf, off);
        }
        if (vlen == 8) {
            return getI64Be(buf, off);
        }
        throw new IllegalArgumentException("TLV tag 0x" + Integer.toHexString(tag) + " expects len=4 or 8, got " + vlen);
    }

    private static String readTlvString(byte[] buf, int off, int vlen, int tag) {
        if (vlen > MAX_TLV_STR_LEN) {
            throw new IllegalArgumentException("TLV string tag 0x" + Integer.toHexString(tag) + " too long: " + vlen);
        }
        return new String(buf, off, vlen, StandardCharsets.UTF_8);
    }

    /**
     * Parses exactly {@code expectedCount} big-endian TLV entries ({@code u16 tag + u16 len + value})
     * filling {@code buf[offset .. offset + len)}. Unknown tags are safely skipped after bounds checking.
     */
    public static TlvConfig parseTlvConfig(byte[] buf, int offset, int len, int expectedCount) {
        if (buf == null || offset < 0 || len < 0 || offset > buf.length || len > buf.length - offset) {
            throw new IllegalArgumentException("TLV buffer bounds out of range");
        }
        if (expectedCount < 0 || expectedCount > HYD1_MAX_TLV_COUNT) {
            throw new IllegalArgumentException("Invalid TLV count: " + expectedCount + " (max " + HYD1_MAX_TLV_COUNT + ")");
        }
        TlvConfig cfg = new TlvConfig();
        int end = offset + len;
        int pos = offset;
        int seen = 0;
        while (pos < end) {
            if (seen >= HYD1_MAX_TLV_COUNT) {
                throw new IllegalArgumentException("TLV count exceeds maximum " + HYD1_MAX_TLV_COUNT);
            }
            if (end - pos < 4) {
                throw new IllegalArgumentException("Truncated TLV header at offset " + pos);
            }
            int tag = getU16Be(buf, pos);
            int vlen = getU16Be(buf, pos + 2);
            pos += 4;
            if (vlen > end - pos) {
                throw new IllegalArgumentException("Truncated TLV value for tag 0x" + Integer.toHexString(tag));
            }
            switch (tag) {
                case HYD1_TLV_VIDEO:              cfg.video = readTlvBool(buf, pos, vlen, tag); break;
                case HYD1_TLV_AUDIO:              cfg.audio = readTlvBool(buf, pos, vlen, tag); break;
                case HYD1_TLV_CONTROL:            cfg.control = readTlvBool(buf, pos, vlen, tag); break;
                case HYD1_TLV_VIDEO_CODEC:        cfg.videoCodec = readTlvI32(buf, pos, vlen, tag); break;
                case HYD1_TLV_AUDIO_CODEC:        cfg.audioCodec = readTlvI32(buf, pos, vlen, tag); break;
                case HYD1_TLV_MAX_SIZE:           cfg.maxSize = readTlvI32(buf, pos, vlen, tag); break;
                case HYD1_TLV_VIDEO_BIT_RATE:     cfg.videoBitRate = readTlvI32(buf, pos, vlen, tag); break;
                case HYD1_TLV_AUDIO_BIT_RATE:     cfg.audioBitRate = readTlvI32(buf, pos, vlen, tag); break;
                case HYD1_TLV_MAX_FPS_MILLI:      cfg.maxFpsMilli = readTlvI32(buf, pos, vlen, tag); break;
                case HYD1_TLV_DISPLAY_ID:         cfg.displayId = readTlvI32(buf, pos, vlen, tag); break;
                case HYD1_TLV_VIDEO_SOURCE:       cfg.videoSource = readTlvU8OrI32(buf, pos, vlen, tag); break;
                case HYD1_TLV_AUDIO_SOURCE:
                    cfg.audioSource = vlen == 1
                            ? audioSourceNameFromOrd(buf[pos] & 0xFF)
                            : readTlvString(buf, pos, vlen, tag);
                    break;
                case HYD1_TLV_AUDIO_DUP:          cfg.audioDup = readTlvBool(buf, pos, vlen, tag); break;
                case HYD1_TLV_CROP:               cfg.crop = readTlvString(buf, pos, vlen, tag); break;
                case HYD1_TLV_NEW_DISPLAY:
                    cfg.hasNewDisplay = true;
                    cfg.newDisplay = readTlvString(buf, pos, vlen, tag);
                    break;
                case HYD1_TLV_VIDEO_ENCODER:      cfg.videoEncoder = readTlvString(buf, pos, vlen, tag); break;
                case HYD1_TLV_AUDIO_ENCODER:      cfg.audioEncoder = readTlvString(buf, pos, vlen, tag); break;
                case HYD1_TLV_VIDEO_CODEC_OPTS:   cfg.videoCodecOpts = readTlvString(buf, pos, vlen, tag); break;
                case HYD1_TLV_AUDIO_CODEC_OPTS:   cfg.audioCodecOpts = readTlvString(buf, pos, vlen, tag); break;
                case HYD1_TLV_CAPTURE_ORIENT: {
                    int packed;
                    if (vlen == 1) {
                        packed = buf[pos] & 0xFF;
                    } else if (vlen == 4) {
                        packed = getI32Be(buf, pos);
                    } else {
                        throw new IllegalArgumentException("TLV tag CAPTURE_ORIENT expects len=1 or 4, got " + vlen);
                    }
                    cfg.captureOrientOrd = packed & 0x07;
                    cfg.captureOrientLocked = (packed & 0x08) != 0;
                    cfg.captureOrientInitial = (packed & 0x10) != 0;
                    break;
                }
                case HYD1_TLV_CAPTURE_ANGLE_MDEG: cfg.captureAngleMdeg = readTlvI32(buf, pos, vlen, tag); break;
                case HYD1_TLV_STAY_AWAKE:         cfg.stayAwake = readTlvBool(buf, pos, vlen, tag); break;
                case HYD1_TLV_SHOW_TOUCHES:       cfg.showTouches = readTlvBool(buf, pos, vlen, tag); break;
                case HYD1_TLV_POWER_OFF_CLOSE:    cfg.powerOffClose = readTlvBool(buf, pos, vlen, tag); break;
                case HYD1_TLV_POWER_ON:           cfg.powerOn = readTlvBool(buf, pos, vlen, tag); break;
                case HYD1_TLV_CLIPBOARD_AUTO:     cfg.clipboardAuto = readTlvBool(buf, pos, vlen, tag); break;
                case HYD1_TLV_DOWNSIZE_ERR:       cfg.downsizeErr = readTlvBool(buf, pos, vlen, tag); break;
                case HYD1_TLV_CLEANUP:            cfg.cleanup = readTlvBool(buf, pos, vlen, tag); break;
                case HYD1_TLV_DISPLAY_IME:        cfg.displayIme = readTlvU8OrI32(buf, pos, vlen, tag); break;
                case HYD1_TLV_SCREEN_OFF_MS:      cfg.screenOffMs = readTlvI64OrI32(buf, pos, vlen, tag); break;
                case HYD1_TLV_CAMERA_ID:          cfg.cameraId = readTlvString(buf, pos, vlen, tag); break;
                case HYD1_TLV_CAMERA_FACING:      cfg.cameraFacing = readTlvU8OrI32(buf, pos, vlen, tag); break;
                case HYD1_TLV_CAMERA_SIZE:        cfg.cameraSize = readTlvString(buf, pos, vlen, tag); break;
                case HYD1_TLV_CAMERA_FPS:         cfg.cameraFps = readTlvI32(buf, pos, vlen, tag); break;
                case HYD1_TLV_CAMERA_HIGH_SPD:    cfg.cameraHighSpd = readTlvBool(buf, pos, vlen, tag); break;
                case HYD1_TLV_MIN_ALIGN:          cfg.minAlign = readTlvU8OrI32(buf, pos, vlen, tag); break;
                case HYD1_TLV_IGNORE_ENC_CON:     cfg.ignoreEncCon = readTlvBool(buf, pos, vlen, tag); break;
                case HYD1_TLV_FLEX_DISPLAY:       cfg.flexDisplay = readTlvBool(buf, pos, vlen, tag); break;
                case HYD1_TLV_VD_DESTROY:         cfg.vdDestroy = readTlvBool(buf, pos, vlen, tag); break;
                case HYD1_TLV_VD_SYSTEM_DEC:      cfg.vdSystemDec = readTlvBool(buf, pos, vlen, tag); break;
                case HYD1_TLV_LOG_LEVEL:          cfg.logLevel = readTlvU8OrI32(buf, pos, vlen, tag); break;
                default:
                    cfg.unknownTagCount++;
                    break;
            }
            pos += vlen;
            seen++;
        }
        if (seen != expectedCount) {
            throw new IllegalArgumentException("TLV count mismatch: expected=" + expectedCount + " actual=" + seen);
        }
        if (cfg.hasNewDisplay || cfg.flexDisplay) {
            if (cfg.displayId != 0 && cfg.displayId != -1) {
                throw new IllegalArgumentException("must not set both display_id and new_display");
            }
            cfg.displayId = -1; // BinderShim.DISPLAY_ID_NONE
        }
        return cfg;
    }

    // ---------- HYD1 handshake / control / RPC codecs ----------

    public static final class ClientHello {
        public final int magic;
        public final int protoVersion;
        public final int tokenLen;
        public final byte[] token;
        public final int clientCaps;
        public final int tlvCount;
        public final int tlvOffset;
        public final int tlvLen;

        ClientHello(int magic, int protoVersion, int tokenLen, byte[] token,
                    int clientCaps, int tlvCount, int tlvOffset, int tlvLen) {
            this.magic = magic;
            this.protoVersion = protoVersion;
            this.tokenLen = tokenLen;
            this.token = token;
            this.clientCaps = clientCaps;
            this.tlvCount = tlvCount;
            this.tlvOffset = tlvOffset;
            this.tlvLen = tlvLen;
        }
    }

    /**
     * Parses HYD1 ClientHello matching {@code pkg/proto/hyd1.blood}:
     * {@code [magic:4B, proto_ver:u16, token_len:u8 (=16), reserved:u8 (=0), token:16B, client_caps:u32, tlv_count:u16, tlvs...]}.
     */
    public static ClientHello parseClientHello(byte[] buf, int offset, int len) {
        if (buf == null || offset < 0 || len < HYD1_CLIENT_HELLO_FIXED_LEN
                || offset > buf.length || len > buf.length - offset) {
            throw new IllegalArgumentException("Truncated CLIENT_HELLO: len=" + len);
        }
        int magic = getI32Be(buf, offset);
        int protoVer = getU16Be(buf, offset + 4);
        int tokenLen = buf[offset + 6] & 0xFF;
        int reserved = buf[offset + 7] & 0xFF;
        if (tokenLen != HYD1_AUTH_TOKEN_LEN || reserved != 0) {
            throw new IllegalArgumentException("Invalid CLIENT_HELLO token header: tokenLen=" + tokenLen + " reserved=" + reserved);
        }
        byte[] token = Arrays.copyOfRange(buf, offset + 8, offset + 8 + HYD1_AUTH_TOKEN_LEN);
        int caps = getI32Be(buf, offset + 24);
        int tlvCount = getU16Be(buf, offset + 28);
        if (tlvCount > HYD1_MAX_TLV_COUNT) {
            throw new IllegalArgumentException("CLIENT_HELLO TLV count exceeds max (" + HYD1_MAX_TLV_COUNT + "): " + tlvCount);
        }
        return new ClientHello(magic, protoVer, tokenLen, token, caps, tlvCount,
                offset + HYD1_CLIENT_HELLO_FIXED_LEN, len - HYD1_CLIENT_HELLO_FIXED_LEN);
    }

    /**
     * Encodes HYD1 ServerHello matching {@code pkg/proto/hyd1.blood}:
     * {@code [magic:4B, proto_ver:u16, status:u16, server_caps:u32, device_sdk:u16, display_w:u32,
     * display_h:u32, video_codec:u32, audio_codec:u32, model_len:u16, model_utf8,
     * abi_len:u8, abi_utf8, jar_hash_len:u8, jar_hash_utf8]}.
     */
    public static byte[] encodeServerHello(int status, int serverCaps, int videoCodec, int audioCodec,
                                           int width, int height, int sdkInt, String model, String abi,
                                           String jarHash) {
        byte[] modelB = (model != null ? model : "").getBytes(StandardCharsets.UTF_8);
        byte[] abiB = (abi != null ? abi : "").getBytes(StandardCharsets.UTF_8);
        byte[] hashB = (jarHash != null ? jarHash : "").getBytes(StandardCharsets.UTF_8);
        if (modelB.length > 65535 || abiB.length > 255 || hashB.length > 255) {
            throw new IllegalArgumentException("SERVER_HELLO string too long");
        }
        byte[] out = new byte[32 + modelB.length + 1 + abiB.length + 1 + hashB.length];
        putU32Be(out, 0, HYD1_MAGIC);
        putU16Be(out, 4, HYD1_PROTO_VERSION);
        putU16Be(out, 6, status);
        putU32Be(out, 8, serverCaps);
        putU16Be(out, 12, sdkInt);
        putU32Be(out, 14, width);
        putU32Be(out, 18, height);
        putU32Be(out, 22, videoCodec);
        putU32Be(out, 26, audioCodec);
        putU16Be(out, 30, modelB.length);
        System.arraycopy(modelB, 0, out, 32, modelB.length);
        int abiOff = 32 + modelB.length;
        out[abiOff] = (byte) (abiB.length & 0xFF);
        System.arraycopy(abiB, 0, out, abiOff + 1, abiB.length);
        int hashOff = abiOff + 1 + abiB.length;
        out[hashOff] = (byte) (hashB.length & 0xFF);
        System.arraycopy(hashB, 0, out, hashOff + 1, hashB.length);
        return out;
    }

    public static final class StreamCtrl {
        public final int action;
        public final int arg0;
        public final int arg1;

        StreamCtrl(int action, int arg0, int arg1) {
            this.action = action;
            this.arg0 = arg0;
            this.arg1 = arg1;
        }
    }

    /**
     * Parses HYD1 StreamCtrl matching {@code pkg/proto/hyd1.blood}:
     * exact 9 bytes {@code [action: u8, arg0: u32 BE, arg1: u32 BE]}.
     */
    public static StreamCtrl parseStreamCtrl(byte[] buf, int offset, int len) {
        if (buf == null || offset < 0 || len != 9 || offset > buf.length || len > buf.length - offset) {
            throw new IllegalArgumentException("Invalid STREAM_CTRL frame len=" + len + " (expected 9)");
        }
        int action = buf[offset] & 0xFF;
        int arg0 = getI32Be(buf, offset + 1);
        int arg1 = getI32Be(buf, offset + 5);
        return new StreamCtrl(action, arg0, arg1);
    }

    public static byte[] encodePong(long clientMonoUs, long serverMonoUs) {
        byte[] out = new byte[16];
        putU64Be(out, 0, clientMonoUs);
        putU64Be(out, 8, serverMonoUs);
        return out;
    }

    public static final class RpcReq {
        public final int opcode;
        public final int status;
        public final byte[] body;

        RpcReq(int opcode, int status, byte[] body) {
            this.opcode = opcode;
            this.status = status;
            this.body = body;
        }
    }

    /**
     * Parses HYD1 RPC frame matching {@code pkg/proto/hyd1.blood}:
     * 4-byte header {@code [opcode: u16 BE, status: u16 BE]} followed by payload bytes.
     */
    public static RpcReq parseRpcReq(byte[] buf, int offset, int len) {
        if (buf == null || offset < 0 || len < 4 || offset > buf.length || len > buf.length - offset) {
            throw new IllegalArgumentException("Truncated RPC_REQ len=" + len);
        }
        int opcode = getU16Be(buf, offset);
        int status = getU16Be(buf, offset + 2);
        byte[] body = len > 4 ? Arrays.copyOfRange(buf, offset + 4, offset + len) : new byte[0];
        return new RpcReq(opcode, status, body);
    }

    /**
     * Encodes HYD1 RPC response matching {@code pkg/proto/hyd1.blood}:
     * {@code [opcode: u16 BE, status: u16 BE, body...]}.
     */
    public static byte[] encodeRpcResp(int opcode, int status, byte[] body) {
        int blen = body != null ? body.length : 0;
        byte[] out = new byte[4 + blen];
        putU16Be(out, 0, opcode);
        putU16Be(out, 2, status);
        if (blen > 0) {
            System.arraycopy(body, 0, out, 4, blen);
        }
        return out;
    }

    // ---------- Daemon state file parser/formatter ----------

    public static final class DaemonState {
        public final int version;
        public final long pid;
        public final String jarSha256;
        public final String tokenHex;
        public final String socketName;

        DaemonState(int version, long pid, String jarSha256, String tokenHex, String socketName) {
            this.version = version;
            this.pid = pid;
            this.jarSha256 = jarSha256;
            this.tokenHex = tokenHex;
            this.socketName = socketName;
        }
    }

    public static String formatDaemonState(int version, long pid, String jarSha256, String tokenHex, String socketName) {
        if (version != HYD1_PROTO_VERSION || pid <= 0 || !isLowerHexOfLen(tokenHex, HYD1_AUTH_TOKEN_LEN * 2)
                || socketName == null || socketName.isEmpty() || jarSha256 == null) {
            throw new IllegalArgumentException("Invalid daemon state fields");
        }
        if (hasControlChar(jarSha256) || hasControlChar(socketName)) {
            throw new IllegalArgumentException("Control character in daemon state field");
        }
        return "version=" + version
                + "\npid=" + pid
                + "\njar_sha256=" + jarSha256
                + "\ntoken=" + tokenHex
                + "\nsocket=" + socketName
                + "\n";
    }

    public static DaemonState parseDaemonState(String text) {
        if (text == null || text.isEmpty()) {
            throw new IllegalArgumentException("Empty daemon state");
        }
        int version = -1;
        long pid = -1L;
        String jarSha256 = null;
        String token = null;
        String socket = null;
        String[] lines = text.split("\n");
        for (String line : lines) {
            if (line.isEmpty()) { continue; }
            int eq = line.indexOf('=');
            if (eq <= 0) {
                throw new IllegalArgumentException("Malformed daemon state line: " + line);
            }
            String k = line.substring(0, eq);
            String v = line.substring(eq + 1);
            switch (k) {
                case "version": {
                    Integer parsed = parseIntOrNull(v);
                    if (parsed == null) { throw new IllegalArgumentException("Invalid version: " + v); }
                    version = parsed;
                    break;
                }
                case "pid": {
                    try { pid = Long.parseLong(v.trim()); } catch (NumberFormatException e) {
                        throw new IllegalArgumentException("Invalid pid: " + v);
                    }
                    break;
                }
                case "jar_sha256": jarSha256 = v; break;
                case "token": token = v; break;
                case "socket": socket = v; break;
                default: break;
            }
        }
        if (version != HYD1_PROTO_VERSION || pid <= 0 || jarSha256 == null
                || !isLowerHexOfLen(token, HYD1_AUTH_TOKEN_LEN * 2)
                || socket == null || socket.isEmpty()) {
            throw new IllegalArgumentException("Incomplete or invalid daemon state");
        }
        return new DaemonState(version, pid, jarSha256, token, socket);
    }

    public static boolean isLowerHexOfLen(String s, int expectedLen) {
        if (s == null || s.length() != expectedLen) { return false; }
        for (int i = 0; i < expectedLen; i++) {
            char c = s.charAt(i);
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) { return false; }
        }
        return true;
    }

    private static boolean hasControlChar(String s) {
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c < 0x20 || c == 0x7F) { return true; }
        }
        return false;
    }

    public static String escapeJsonString(String s) {
        if (s == null) { return ""; }
        StringBuilder sb = new StringBuilder(s.length() + 4);
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c == '\\' || c == '"') { sb.append('\\').append(c); }
            else if (c < 0x20) { sb.append(String.format("\\u%04x", (int) c)); }
            else { sb.append(c); }
        }
        return sb.toString();
    }

    // ---------- Daemon CLI argument parser ----------

    public static final class DaemonArgs {
        public final String jarSha256;
        public final String socketName;
        public final String statePath;
        public final int idleTimeoutMs;

        DaemonArgs(String jarSha256, String socketName, String statePath, int idleTimeoutMs) {
            this.jarSha256 = jarSha256;
            this.socketName = socketName;
            this.statePath = statePath;
            this.idleTimeoutMs = idleTimeoutMs;
        }
    }

    public static DaemonArgs parseDaemonArgs(String[] args) {
        String jarSha256 = "";
        String socketName = "hydraulicsd";
        String statePath = "/data/local/tmp/hydraulicsd.state";
        int idleTimeoutMs = 300_000;
        if (args != null) {
            for (String arg : args) {
                if (arg == null) { continue; }
                int eq = arg.indexOf('=');
                if (eq <= 0) { continue; }
                String k = arg.substring(0, eq);
                String v = arg.substring(eq + 1);
                switch (k) {
                    case "jar_sha256":
                        if (!v.isEmpty() && !isLowerHexOfLen(v, 64)) {
                            throw new IllegalArgumentException("jar_sha256 must be 64 lowercase hex chars");
                        }
                        jarSha256 = v;
                        break;
                    case "socket":
                        if (v.isEmpty() || hasControlChar(v)) {
                            throw new IllegalArgumentException("Invalid socket name");
                        }
                        socketName = v;
                        break;
                    case "state_path":
                        if (v.isEmpty() || hasControlChar(v)) {
                            throw new IllegalArgumentException("Invalid state_path");
                        }
                        statePath = v;
                        break;
                    case "idle_timeout_ms":
                        Integer parsed = parseIntOrNull(v);
                        if (parsed == null || parsed < 1000) {
                            throw new IllegalArgumentException("idle_timeout_ms must be >= 1000");
                        }
                        idleTimeoutMs = parsed;
                        break;
                    default:
                        break;
                }
            }
        }
        return new DaemonArgs(jarSha256, socketName, statePath, idleTimeoutMs);
    }

    // ---------- Agent RPC codecs & strict JSON parsers ----------

    public static final class SnapshotCrop {
        public final int x;
        public final int y;
        public final int w;
        public final int h;

        SnapshotCrop(int x, int y, int w, int h) {
            this.x = x;
            this.y = y;
            this.w = w;
            this.h = h;
        }
    }

    public static final class SnapshotReq {
        public final int displayId;
        public final int formatCode;
        public final int quality;
        public final int maxSize;
        public final SnapshotCrop crop;

        SnapshotReq(int displayId, int formatCode, int quality, int maxSize, SnapshotCrop crop) {
            this.displayId = displayId;
            this.formatCode = formatCode;
            this.quality = quality;
            this.maxSize = maxSize;
            this.crop = crop;
        }
    }

    public static final class UiTreeReq {
        public final int displayId;
        public final int maxDepth;
        public final int maxNodes;
        public final boolean includeInvisible;

        UiTreeReq(int displayId, int maxDepth, int maxNodes, boolean includeInvisible) {
            this.displayId = displayId;
            this.maxDepth = maxDepth;
            this.maxNodes = maxNodes;
            this.includeInvisible = includeInvisible;
        }
    }

    public static final class InputReq {
        public final String kind;
        public final int displayId;
        public final int x;
        public final int y;
        public final int x1;
        public final int y1;
        public final int x2;
        public final int y2;
        public final int durationMs;
        public final int keycode;
        public final String text;

        InputReq(String kind, int displayId, int x, int y, int x1, int y1, int x2, int y2,
                 int durationMs, int keycode, String text) {
            this.kind = kind;
            this.displayId = displayId;
            this.x = x;
            this.y = y;
            this.x1 = x1;
            this.y1 = y1;
            this.x2 = x2;
            this.y2 = y2;
            this.durationMs = durationMs;
            this.keycode = keycode;
            this.text = text;
        }
    }

    public static final class OpenUrlReq {
        public final String url;
        public final int displayId;

        OpenUrlReq(String url, int displayId) {
            this.url = url;
            this.displayId = displayId;
        }
    }

    public static final class LaunchAppReq {
        public final String pkg;
        public final boolean forceStop;
        public final int displayId;

        LaunchAppReq(String pkg, boolean forceStop, int displayId) {
            this.pkg = pkg;
            this.forceStop = forceStop;
            this.displayId = displayId;
        }
    }

    public static SnapshotReq parseSnapshotReq(byte[] body) {
        Map<String, Object> obj = parseJsonObject(body, true);
        int displayId = getOptionalInt(obj, "display_id", 0);
        if (displayId < 0) {
            throw new IllegalArgumentException("display_id must be >= 0");
        }
        String fmt = getOptionalString(obj, "format", "png").toLowerCase(Locale.ROOT);
        int formatCode;
        if ("png".equals(fmt)) {
            formatCode = HYD1_SNAP_FMT_PNG;
        } else if ("jpeg".equals(fmt) || "jpg".equals(fmt)) {
            formatCode = HYD1_SNAP_FMT_JPEG;
        } else if ("rgba".equals(fmt)) {
            formatCode = HYD1_SNAP_FMT_RGBA;
        } else if ("webp".equals(fmt)) {
            formatCode = HYD1_SNAP_FMT_WEBP;
        } else {
            throw new IllegalArgumentException("unsupported snapshot format: " + fmt);
        }
        int quality = getOptionalInt(obj, "quality", 90);
        if (quality < 1 || quality > 100) {
            throw new IllegalArgumentException("quality must be in 1..100");
        }
        int maxSize = getOptionalInt(obj, "max_size", 0);
        if (maxSize < 0) {
            throw new IllegalArgumentException("max_size must be >= 0");
        }
        SnapshotCrop crop = parseOptionalCrop(obj);
        return new SnapshotReq(displayId, formatCode, quality, maxSize, crop);
    }

    private static SnapshotCrop parseOptionalCrop(Map<String, Object> obj) {
        if (!obj.containsKey("crop") || obj.get("crop") == null) {
            return null;
        }
        Object rawCrop = obj.get("crop");
        if (!(rawCrop instanceof Map<?, ?>)) {
            throw new IllegalArgumentException("field crop must be a JSON object");
        }
        Map<?, ?> rawMap = (Map<?, ?>) rawCrop;
        for (Object k : rawMap.keySet()) {
            if (!"x".equals(k) && !"y".equals(k) && !"w".equals(k) && !"h".equals(k)) {
                throw new IllegalArgumentException("unknown crop field: " + k);
            }
        }
        int x = getRequiredIntFromRawMap(rawMap, "x", "crop.x");
        int y = getRequiredIntFromRawMap(rawMap, "y", "crop.y");
        int w = getRequiredIntFromRawMap(rawMap, "w", "crop.w");
        int h = getRequiredIntFromRawMap(rawMap, "h", "crop.h");
        if (x < 0 || y < 0 || w <= 0 || h <= 0) {
            throw new IllegalArgumentException("crop requires x >= 0, y >= 0, w > 0, h > 0");
        }
        if ((long) x + (long) w > Integer.MAX_VALUE || (long) y + (long) h > Integer.MAX_VALUE) {
            throw new IllegalArgumentException("crop rectangle overflows 32-bit int bounds");
        }
        return new SnapshotCrop(x, y, w, h);
    }

    public static void validateCropBounds(SnapshotCrop crop, int displayW, int displayH) {
        if (crop == null) {
            return;
        }
        if (displayW <= 0 || displayH <= 0) {
            throw new IllegalArgumentException("display bounds unavailable for crop");
        }
        if (crop.x < 0 || crop.y < 0 || crop.w <= 0 || crop.h <= 0
                || (long) crop.x + (long) crop.w > displayW
                || (long) crop.y + (long) crop.h > displayH) {
            throw new IllegalArgumentException(
                    "crop rectangle exceeds display bounds ("
                            + crop.x + "," + crop.y + "+" + crop.w + "x" + crop.h
                            + " vs " + displayW + "x" + displayH + ")");
        }
    }

    public static final class SnapshotCapturePlan {
        public final int srcW;
        public final int srcH;
        public final int targetW;
        public final int targetH;
        public final float frameScale;
        public final boolean cropped;
        public final boolean scaled;

        SnapshotCapturePlan(int srcW, int srcH, int targetW, int targetH,
                            float frameScale, boolean cropped, boolean scaled) {
            this.srcW = srcW;
            this.srcH = srcH;
            this.targetW = targetW;
            this.targetH = targetH;
            this.frameScale = frameScale;
            this.cropped = cropped;
            this.scaled = scaled;
        }
    }

    /**
     * Plans snapshot capture dimensions and scaling, validating {@code req.crop} against logical
     * display dimensions first whenever {@code displayW > 0 && displayH > 0}.
     */
    public static SnapshotCapturePlan planSnapshotCapture(int displayW, int displayH, SnapshotReq req) {
        if (req == null) {
            throw new IllegalArgumentException("snapshot request must not be null");
        }
        if (displayW > 0 && displayH > 0) {
            validateCropBounds(req.crop, displayW, displayH);
        }
        boolean cropped = req.crop != null;
        int srcW = cropped ? req.crop.w : Math.max(0, displayW);
        int srcH = cropped ? req.crop.h : Math.max(0, displayH);
        int targetW = 0;
        int targetH = 0;
        float frameScale = 1.0f;
        if (srcW > 0 && srcH > 0) {
            int[] scaledSize = computeScaledSize(srcW, srcH, req.maxSize);
            targetW = scaledSize[0];
            targetH = scaledSize[1];
            frameScale = computeFrameScale(srcW, srcH, req.maxSize);
        }
        return new SnapshotCapturePlan(srcW, srcH, targetW, targetH, frameScale, cropped, frameScale < 1.0f);
    }

    /**
     * Validates a captured snapshot buffer's pixel dimensions against the expected target size.
     * Unscaled captures require an exact match; scaled captures allow at most 2 px rounding per
     * axis plus matching orientation (when not both &lt;= 4) and aspect ratio within 0.05 (when min dim &gt;= 16).
     */
    public static boolean isSnapshotBufferDimsValid(int actualW, int actualH,
                                                    int expectedW, int expectedH,
                                                    boolean scaled) {
        if (actualW <= 0 || actualH <= 0 || expectedW <= 0 || expectedH <= 0) {
            return false;
        }
        if (!scaled) {
            return actualW == expectedW && actualH == expectedH;
        }
        if (Math.abs((long) actualW - (long) expectedW) > 2L
                || Math.abs((long) actualH - (long) expectedH) > 2L) {
            return false;
        }
        if (expectedW != expectedH && Math.max(expectedW, expectedH) > 4) {
            boolean expectedWide = expectedW > expectedH;
            if (actualW == actualH || (actualW > actualH) != expectedWide) {
                return false;
            }
        }
        if (Math.min(expectedW, expectedH) >= 16) {
            double actualAspect = (double) actualW / (double) actualH;
            double expectedAspect = (double) expectedW / (double) expectedH;
            if (Math.abs(actualAspect - expectedAspect) > 0.05) {
                return false;
            }
        }
        return true;
    }

    public static float computeFrameScale(int srcW, int srcH, int maxSize) {
        if (srcW <= 0 || srcH <= 0) {
            throw new IllegalArgumentException("source dimensions must be > 0");
        }
        if (maxSize <= 0) {
            return 1.0f;
        }
        int maxDim = Math.max(srcW, srcH);
        if (maxDim <= maxSize) {
            return 1.0f;
        }
        return Math.min(1.0f, (float) maxSize / (float) maxDim);
    }

    public static byte[] encodeSnapshotResponse(int width, int height, int formatCode, byte[] imgBytes) {
        if (width < 0 || height < 0) {
            throw new IllegalArgumentException("snapshot dimensions must be >= 0");
        }
        if (formatCode != HYD1_SNAP_FMT_PNG
                && formatCode != HYD1_SNAP_FMT_JPEG
                && formatCode != HYD1_SNAP_FMT_RGBA
                && formatCode != HYD1_SNAP_FMT_WEBP) {
            throw new IllegalArgumentException("invalid snapshot format code: " + formatCode);
        }
        if (imgBytes == null) {
            throw new IllegalArgumentException("snapshot image bytes must not be null");
        }
        if ((long) HYD1_SNAP_HEADER_LEN + imgBytes.length > HYD1_MAX_RPC_BODY_LEN) {
            throw new IllegalArgumentException("snapshot payload exceeds HYD1_MAX_RPC_BODY_LEN");
        }
        byte[] out = new byte[HYD1_SNAP_HEADER_LEN + imgBytes.length];
        putU32Be(out, 0, width);
        putU32Be(out, 4, height);
        out[8] = (byte) (formatCode & 0xFF);
        out[9] = 0;
        putU16Be(out, 10, 0);
        if (imgBytes.length > 0) {
            System.arraycopy(imgBytes, 0, out, HYD1_SNAP_HEADER_LEN, imgBytes.length);
        }
        return out;
    }

    public static int[] computeScaledSize(int srcW, int srcH, int maxSize) {
        if (srcW <= 0 || srcH <= 0) {
            throw new IllegalArgumentException("source dimensions must be > 0");
        }
        if (maxSize <= 0) {
            return new int[]{srcW, srcH};
        }
        int maxDim = Math.max(srcW, srcH);
        if (maxDim <= maxSize) {
            return new int[]{srcW, srcH};
        }
        double scale = (double) maxSize / (double) maxDim;
        int outW = Math.max(1, Math.min(maxSize, (int) Math.round(srcW * scale)));
        int outH = Math.max(1, Math.min(maxSize, (int) Math.round(srcH * scale)));
        return new int[]{outW, outH};
    }

    public static UiTreeReq parseUiTreeReq(byte[] body) {
        Map<String, Object> obj = parseJsonObject(body, true);
        int displayId = getOptionalInt(obj, "display_id", 0);
        if (displayId < 0) {
            throw new IllegalArgumentException("display_id must be >= 0");
        }
        int maxDepth = getOptionalInt(obj, "max_depth", 48);
        if (maxDepth < 1 || maxDepth > 60) {
            throw new IllegalArgumentException("max_depth must be in 1..60");
        }
        int maxNodes = getOptionalInt(obj, "max_nodes", 2000);
        if (maxNodes < 1 || maxNodes > 10000) {
            throw new IllegalArgumentException("max_nodes must be in 1..10000");
        }
        boolean includeInvisible = getOptionalBool(obj, "include_invisible", false);
        return new UiTreeReq(displayId, maxDepth, maxNodes, includeInvisible);
    }

    public static InputReq parseInputReq(byte[] body) {
        Map<String, Object> obj = parseJsonObject(body, false);
        String kind = getRequiredString(obj, "kind");
        int displayId = getOptionalInt(obj, "display_id", 0);
        if (displayId < 0) {
            throw new IllegalArgumentException("display_id must be >= 0");
        }
        switch (kind) {
            case "tap": {
                int x = getRequiredInt(obj, "x");
                int y = getRequiredInt(obj, "y");
                if (x < 0 || y < 0) {
                    throw new IllegalArgumentException("tap coordinates must be >= 0");
                }
                return new InputReq("tap", displayId, x, y, 0, 0, 0, 0, 0, 0, "");
            }
            case "swipe": {
                int x1 = getRequiredInt(obj, "x1");
                int y1 = getRequiredInt(obj, "y1");
                int x2 = getRequiredInt(obj, "x2");
                int y2 = getRequiredInt(obj, "y2");
                if (x1 < 0 || y1 < 0 || x2 < 0 || y2 < 0) {
                    throw new IllegalArgumentException("swipe coordinates must be >= 0");
                }
                int durationMs = getOptionalInt(obj, "duration_ms", 250);
                if (durationMs < 1 || durationMs > 5000) {
                    throw new IllegalArgumentException("duration_ms must be in 1..5000");
                }
                return new InputReq("swipe", displayId, 0, 0, x1, y1, x2, y2, durationMs, 0, "");
            }
            case "key": {
                int keycode = getRequiredInt(obj, "keycode");
                if (keycode < 0) {
                    throw new IllegalArgumentException("keycode must be >= 0");
                }
                return new InputReq("key", displayId, 0, 0, 0, 0, 0, 0, 0, keycode, "");
            }
            case "text": {
                String text = getRequiredString(obj, "text");
                if (text.isEmpty() || text.length() > MAX_RPC_TEXT_CHARS) {
                    throw new IllegalArgumentException("text length must be in 1.." + MAX_RPC_TEXT_CHARS);
                }
                if (text.indexOf('\0') >= 0) {
                    throw new IllegalArgumentException("text must not contain NUL bytes");
                }
                return new InputReq("text", displayId, 0, 0, 0, 0, 0, 0, 0, 0, text);
            }
            default:
                throw new IllegalArgumentException("unsupported input kind: " + kind);
        }
    }

    public static OpenUrlReq parseOpenUrlReq(byte[] body) {
        Map<String, Object> obj = parseJsonObject(body, false);
        String url = getRequiredString(obj, "url");
        if (url.isEmpty()) {
            throw new IllegalArgumentException("url must not be empty");
        }
        int utf8Len = url.getBytes(StandardCharsets.UTF_8).length;
        if (utf8Len > MAX_RPC_URL_BYTES) {
            throw new IllegalArgumentException("url exceeds " + MAX_RPC_URL_BYTES + " bytes");
        }
        if (hasControlChar(url)) {
            throw new IllegalArgumentException("url must not contain control characters");
        }
        int displayId = getOptionalInt(obj, "display_id", 0);
        if (displayId < 0) {
            throw new IllegalArgumentException("display_id must be >= 0");
        }
        return new OpenUrlReq(url, displayId);
    }

    public static String redactUrl(String url) {
        if (url == null || url.isEmpty()) {
            return "";
        }
        int q = url.indexOf('?');
        int h = url.indexOf('#');
        int cut = url.length();
        if (q >= 0 && q < cut) { cut = q; }
        if (h >= 0 && h < cut) { cut = h; }
        String base = url.substring(0, cut);
        StringBuilder sb = new StringBuilder(base.length());
        for (int i = 0; i < base.length(); i++) {
            char c = base.charAt(i);
            if (c >= 0x20 && c != 0x7F) {
                sb.append(c);
            }
        }
        return sb.toString();
    }

    public static LaunchAppReq parseLaunchAppReq(byte[] body) {
        Map<String, Object> obj = parseJsonObject(body, false);
        String pkg = getRequiredString(obj, "package");
        if (pkg.isEmpty()) {
            throw new IllegalArgumentException("package must not be empty");
        }
        if (pkg.getBytes(StandardCharsets.UTF_8).length > MAX_RPC_PACKAGE_BYTES) {
            throw new IllegalArgumentException("package exceeds " + MAX_RPC_PACKAGE_BYTES + " bytes");
        }
        for (int i = 0; i < pkg.length(); i++) {
            char c = pkg.charAt(i);
            boolean ok = (c >= 'A' && c <= 'Z')
                    || (c >= 'a' && c <= 'z')
                    || (c >= '0' && c <= '9')
                    || c == '.'
                    || c == '_';
            if (!ok) {
                throw new IllegalArgumentException("invalid character in package name");
            }
        }
        boolean forceStop = getOptionalBool(obj, "force_stop", false);
        int displayId = getOptionalInt(obj, "display_id", 0);
        if (displayId < 0) {
            throw new IllegalArgumentException("display_id must be >= 0");
        }
        return new LaunchAppReq(pkg, forceStop, displayId);
    }

    public static void parseDeviceInfoReq(byte[] body) {
        parseJsonObject(body, true);
    }

    public static Map<String, Object> parseJsonObject(byte[] body, boolean allowEmpty) {
        if (body == null || body.length == 0) {
            if (allowEmpty) {
                return new LinkedHashMap<>();
            }
            throw new IllegalArgumentException("JSON object body required");
        }
        if (body.length > MAX_RPC_JSON_BYTES) {
            throw new IllegalArgumentException("JSON body exceeds " + MAX_RPC_JSON_BYTES + " bytes");
        }
        String text = decodeStrictUtf8(body);
        JsonParser p = new JsonParser(text);
        p.skipWs();
        if (p.eof()) {
            if (allowEmpty) {
                return new LinkedHashMap<>();
            }
            throw new IllegalArgumentException("JSON object body required");
        }
        Map<String, Object> obj = p.readObject(0);
        p.skipWs();
        if (!p.eof()) {
            throw new IllegalArgumentException("unexpected trailing JSON content at offset " + p.pos);
        }
        return obj;
    }

    private static String decodeStrictUtf8(byte[] body) {
        CharsetDecoder decoder = StandardCharsets.UTF_8.newDecoder()
                .onMalformedInput(CodingErrorAction.REPORT)
                .onUnmappableCharacter(CodingErrorAction.REPORT);
        try {
            return decoder.decode(ByteBuffer.wrap(body)).toString();
        } catch (CharacterCodingException e) {
            throw new IllegalArgumentException("invalid UTF-8 JSON payload");
        }
    }

    private static int getRequiredIntFromRawMap(Map<?, ?> obj, String key, String label) {
        if (!obj.containsKey(key)) {
            throw new IllegalArgumentException("missing required integer field: " + label);
        }
        Object v = obj.get(key);
        if (!(v instanceof Long)) {
            throw new IllegalArgumentException("field " + label + " must be an integer");
        }
        long lv = (Long) v;
        if (lv < Integer.MIN_VALUE || lv > Integer.MAX_VALUE) {
            throw new IllegalArgumentException("field " + label + " out of 32-bit int range");
        }
        return (int) lv;
    }

    private static int getRequiredInt(Map<String, Object> obj, String key) {
        return getRequiredIntFromRawMap(obj, key, key);
    }

    private static int getOptionalInt(Map<String, Object> obj, String key, int defaultVal) {
        if (!obj.containsKey(key) || obj.get(key) == null) {
            return defaultVal;
        }
        return getRequiredInt(obj, key);
    }

    private static boolean getOptionalBool(Map<String, Object> obj, String key, boolean defaultVal) {
        if (!obj.containsKey(key) || obj.get(key) == null) {
            return defaultVal;
        }
        Object v = obj.get(key);
        if (!(v instanceof Boolean)) {
            throw new IllegalArgumentException("field " + key + " must be a boolean");
        }
        return (Boolean) v;
    }

    private static String getRequiredString(Map<String, Object> obj, String key) {
        if (!obj.containsKey(key)) {
            throw new IllegalArgumentException("missing required string field: " + key);
        }
        Object v = obj.get(key);
        if (!(v instanceof String)) {
            throw new IllegalArgumentException("field " + key + " must be a string");
        }
        return (String) v;
    }

    private static String getOptionalString(Map<String, Object> obj, String key, String defaultVal) {
        if (!obj.containsKey(key) || obj.get(key) == null) {
            return defaultVal;
        }
        return getRequiredString(obj, key);
    }

    private static final class JsonParser {
        private final String s;
        private int pos;

        JsonParser(String s) {
            this.s = s;
        }

        boolean eof() {
            return pos >= s.length();
        }

        void skipWs() {
            while (pos < s.length()) {
                char c = s.charAt(pos);
                if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                    pos++;
                } else {
                    break;
                }
            }
        }

        Map<String, Object> readObject(int depth) {
            if (depth > MAX_RPC_JSON_DEPTH) {
                throw new IllegalArgumentException("JSON nesting exceeds " + MAX_RPC_JSON_DEPTH);
            }
            expect('{');
            Map<String, Object> map = new LinkedHashMap<>();
            skipWs();
            if (!eof() && s.charAt(pos) == '}') {
                pos++;
                return map;
            }
            while (true) {
                skipWs();
                if (eof() || s.charAt(pos) != '"') {
                    throw new IllegalArgumentException("expected JSON string key at offset " + pos);
                }
                String key = readString();
                if (map.containsKey(key)) {
                    throw new IllegalArgumentException("duplicate JSON key: " + key);
                }
                skipWs();
                expect(':');
                skipWs();
                Object val = readValue(depth + 1);
                map.put(key, val);
                skipWs();
                if (eof()) {
                    throw new IllegalArgumentException("unterminated JSON object");
                }
                char c = s.charAt(pos++);
                if (c == '}') {
                    return map;
                }
                if (c != ',') {
                    throw new IllegalArgumentException("expected ',' or '}' at offset " + (pos - 1));
                }
            }
        }

        private List<Object> readArray(int depth) {
            if (depth > MAX_RPC_JSON_DEPTH) {
                throw new IllegalArgumentException("JSON nesting exceeds " + MAX_RPC_JSON_DEPTH);
            }
            expect('[');
            List<Object> list = new ArrayList<>();
            skipWs();
            if (!eof() && s.charAt(pos) == ']') {
                pos++;
                return list;
            }
            while (true) {
                skipWs();
                list.add(readValue(depth + 1));
                skipWs();
                if (eof()) {
                    throw new IllegalArgumentException("unterminated JSON array");
                }
                char c = s.charAt(pos++);
                if (c == ']') {
                    return list;
                }
                if (c != ',') {
                    throw new IllegalArgumentException("expected ',' or ']' at offset " + (pos - 1));
                }
            }
        }

        private Object readValue(int depth) {
            if (eof()) {
                throw new IllegalArgumentException("unexpected end of JSON value");
            }
            char c = s.charAt(pos);
            if (c == '"') { return readString(); }
            if (c == '{') { return readObject(depth); }
            if (c == '[') { return readArray(depth); }
            if (c == 't') { expectLiteral("true"); return Boolean.TRUE; }
            if (c == 'f') { expectLiteral("false"); return Boolean.FALSE; }
            if (c == 'n') { expectLiteral("null"); return null; }
            if (c == '-' || (c >= '0' && c <= '9')) { return readNumber(); }
            throw new IllegalArgumentException("unexpected JSON token at offset " + pos);
        }

        private String readString() {
            expect('"');
            StringBuilder sb = new StringBuilder();
            while (!eof()) {
                char c = s.charAt(pos++);
                if (c == '"') {
                    return sb.toString();
                }
                if (c < 0x20) {
                    throw new IllegalArgumentException("unescaped control character in JSON string");
                }
                if (c == '\\') {
                    if (eof()) {
                        throw new IllegalArgumentException("unterminated escape sequence in JSON string");
                    }
                    char e = s.charAt(pos++);
                    switch (e) {
                        case '"': sb.append('"'); break;
                        case '\\': sb.append('\\'); break;
                        case '/': sb.append('/'); break;
                        case 'b': sb.append('\b'); break;
                        case 'f': sb.append('\f'); break;
                        case 'n': sb.append('\n'); break;
                        case 'r': sb.append('\r'); break;
                        case 't': sb.append('\t'); break;
                        case 'u':
                            if (pos + 4 > s.length()) {
                                throw new IllegalArgumentException("truncated \\u escape in JSON string");
                            }
                            int cp = parseHex4(s, pos);
                            pos += 4;
                            sb.append((char) cp);
                            break;
                        default:
                            throw new IllegalArgumentException("invalid escape sequence \\" + e);
                    }
                } else {
                    sb.append(c);
                }
            }
            throw new IllegalArgumentException("unterminated JSON string");
        }

        private static int parseHex4(String s, int off) {
            int val = 0;
            for (int i = 0; i < 4; i++) {
                char c = s.charAt(off + i);
                int d;
                if (c >= '0' && c <= '9') { d = c - '0'; }
                else if (c >= 'a' && c <= 'f') { d = 10 + (c - 'a'); }
                else if (c >= 'A' && c <= 'F') { d = 10 + (c - 'A'); }
                else { throw new IllegalArgumentException("invalid hex digit in \\u escape"); }
                val = (val << 4) | d;
            }
            return val;
        }

        private Number readNumber() {
            int start = pos;
            if (s.charAt(pos) == '-') {
                pos++;
                if (eof()) {
                    throw new IllegalArgumentException("invalid JSON number");
                }
            }
            char first = s.charAt(pos);
            if (first == '0') {
                pos++;
            } else if (first >= '1' && first <= '9') {
                pos++;
                while (!eof() && isDigit(s.charAt(pos))) { pos++; }
            } else {
                throw new IllegalArgumentException("invalid JSON number at offset " + start);
            }
            boolean isFloat = false;
            if (!eof() && s.charAt(pos) == '.') {
                isFloat = true;
                pos++;
                if (eof() || !isDigit(s.charAt(pos))) {
                    throw new IllegalArgumentException("invalid JSON fractional number");
                }
                while (!eof() && isDigit(s.charAt(pos))) { pos++; }
            }
            if (!eof() && (s.charAt(pos) == 'e' || s.charAt(pos) == 'E')) {
                isFloat = true;
                pos++;
                if (!eof() && (s.charAt(pos) == '+' || s.charAt(pos) == '-')) { pos++; }
                if (eof() || !isDigit(s.charAt(pos))) {
                    throw new IllegalArgumentException("invalid JSON exponent");
                }
                while (!eof() && isDigit(s.charAt(pos))) { pos++; }
            }
            String token = s.substring(start, pos);
            if (isFloat) {
                double d;
                try {
                    d = Double.parseDouble(token);
                } catch (NumberFormatException e) {
                    throw new IllegalArgumentException("invalid JSON number: " + token);
                }
                if (!Double.isFinite(d)) {
                    throw new IllegalArgumentException("non-finite JSON number");
                }
                return d;
            }
            try {
                return Long.parseLong(token);
            } catch (NumberFormatException e) {
                throw new IllegalArgumentException("JSON integer out of range: " + token);
            }
        }

        private static boolean isDigit(char c) {
            return c >= '0' && c <= '9';
        }

        private void expect(char expected) {
            if (eof() || s.charAt(pos) != expected) {
                throw new IllegalArgumentException("expected '" + expected + "' at offset " + pos);
            }
            pos++;
        }

        private void expectLiteral(String lit) {
            if (!s.startsWith(lit, pos)) {
                throw new IllegalArgumentException("expected '" + lit + "' at offset " + pos);
            }
            pos += lit.length();
        }
    }
}
