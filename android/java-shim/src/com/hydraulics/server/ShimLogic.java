// SPDX-License-Identifier: Apache-2.0
package com.hydraulics.server;

import java.nio.ByteBuffer;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.CharsetDecoder;
import java.nio.charset.CodingErrorAction;
import java.nio.charset.StandardCharsets;
import java.security.SecureRandom;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashSet;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.locks.ReentrantLock;
import java.util.function.BooleanSupplier;
import java.util.function.Consumer;
import java.util.function.LongSupplier;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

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
    public static final int HYD1_FRAME_EVENT = 0x22;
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
    public static final int HYD1_RPC_WAIT = 16;
    public static final int HYD1_RPC_SEMANTIC_ACTION = 17;
    public static final int HYD1_RPC_BATCH = 18;
    public static final int HYD1_RPC_LOGCAT = 19;
    public static final int HYD1_RPC_APP_STATE = 20;
    public static final int HYD1_RPC_STREAM_EVENTS = 21;
    public static final int HYD1_RPC_DISPLAY = 22;
    public static final int HYD1_RPC_CLIPBOARD = 23;

    // VirtualDisplay & clipboard RPC bounds (must match pkg/core/vdisplay.blood & control.blood).
    public static final int MAX_MANAGED_VDISPLAYS = 4;
    public static final long DEFAULT_VDISPLAY_TTL_MS = 300_000L;
    public static final long MAX_VDISPLAY_TTL_MS = 3_600_000L;
    public static final int MIN_VDISPLAY_DIM = 320;
    public static final int MAX_VDISPLAY_DIM = 2560;
    public static final int MIN_VDISPLAY_DPI = 120;
    public static final int MAX_VDISPLAY_DPI = 640;
    public static final int MAX_CLIPBOARD_UTF8_BYTES = 16_384;

    // Snapshot RPC response header constants
    public static final int HYD1_SNAP_HEADER_LEN = 12;
    public static final int HYD1_SNAP_FMT_PNG = 1;
    public static final int HYD1_SNAP_FMT_JPEG = 2;
    public static final int HYD1_SNAP_FMT_RGBA = 3;
    public static final int HYD1_SNAP_FMT_WEBP = 4;

    // Agent RPC JSON validation limits
    public static final int MAX_RPC_JSON_BYTES = 65536;
    public static final int MAX_BATCH_JSON_BYTES = 131072;
    public static final int MAX_RPC_JSON_DEPTH = 16;
    public static final int MAX_RPC_TEXT_CHARS = 4096;
    public static final int MAX_RPC_URL_BYTES = 4096;
    public static final int MAX_RPC_PACKAGE_BYTES = 256;
    public static final int MAX_SNAPSHOT_CACHE = 16;
    public static final int MAX_SELECTOR_INDEX = 10000;
    public static final int MAX_ACTIVITY_CHARS = 256;
    public static final int DEFAULT_WAIT_TIMEOUT_MS = 5000;
    public static final int MAX_WAIT_TIMEOUT_MS = 30000;
    public static final int DEFAULT_WAIT_QUIET_MS = 150;
    public static final int MIN_WAIT_QUIET_MS = 10;
    public static final int MAX_WAIT_QUIET_MS = 10000;
    public static final int DEFAULT_SEMANTIC_SCROLLS = 5;
    public static final int MAX_SEMANTIC_SCROLLS = 20;
    public static final int DEFAULT_LONG_PRESS_MS = 600;
    public static final int MIN_LONG_PRESS_MS = 100;
    public static final int MAX_LONG_PRESS_MS = 5000;
    public static final int MAX_BATCH_STEPS = 32;
    public static final int DEFAULT_BATCH_TIMEOUT_MS = 30000;
    public static final int MAX_BATCH_TIMEOUT_MS = 60000;
    public static final int MAX_BATCH_RESPONSE_BYTES = 16 * 1024 * 1024;
    public static final int BATCH_ENVELOPE_RESERVE_BYTES = 1 * 1024 * 1024;
    public static final int BATCH_STEPS_BYTE_BUDGET = MAX_BATCH_RESPONSE_BYTES - BATCH_ENVELOPE_RESERVE_BYTES;
    public static final long LOCK_WAIT_SLICE_MS = 50L;
    public static final long WAIT_CANCEL_POLL_SLICE_MS = 50L;
    public static final long DEFAULT_MUTATION_LOCK_TIMEOUT_MS = 30_000L;

    // Wave 3 observability RPC limits
    public static final int DEFAULT_LOGCAT_LINES = 200;
    public static final int MAX_LOGCAT_LINES = 2000;
    public static final int LOGCAT_CRASH_SLICE_LINES = 50;
    public static final int LOGCAT_CRASH_SLICE_MAX_BYTES = 16384;
    public static final int DEFAULT_LOGCAT_MAX_BYTES = 65536;
    public static final int MIN_LOGCAT_MAX_BYTES = 1024;
    public static final int MAX_LOGCAT_MAX_BYTES = 524288;
    public static final int MAX_LOGCAT_TAG_BYTES = 128;
    public static final long MAX_LOGCAT_SINCE_MS = 4102444800000L;
    public static final int DEFAULT_OBS_TIMEOUT_MS = 3000;
    public static final int MIN_OBS_TIMEOUT_MS = 500;
    public static final int MAX_OBS_TIMEOUT_MS = 5000;
    public static final int MAX_GFXINFO_BYTES = 131072;
    public static final int MAX_NOTIFICATIONS_BYTES = 131072;
    public static final int MAX_NOTIFICATIONS_SUMMARY = 16;
    public static final int MAX_NOTIFICATION_TAG_CHARS = 64;
    public static final int MIN_OBS_COLLECTOR_BUDGET_MS = 250;

    // Phase 4 pre-warm, snapshot pool, and live event stream limits
    public static final long UI_AUTO_IDLE_DISCONNECT_MS = 60_000L;
    public static final int UI_AUTO_PREWARM_MAX_ATTEMPTS = 2;
    public static final long UI_AUTO_PREWARM_BACKOFF_MS = 100L;
    public static final long UI_AUTO_PREWARM_JOIN_MS = 150L;
    public static final long SNAP_POOL_IDLE_TTL_MS = 10_000L;
    public static final long SNAP_POOL_COLD_TIMEOUT_MS = 600L;
    public static final long SNAP_POOL_MUTATION_WAIT_MS = 80L;
    public static final int CRASH_LOGCAT_MAX_RESTARTS = 5;
    public static final long CRASH_LOGCAT_BASE_BACKOFF_MS = 250L;
    public static final long CRASH_LOGCAT_MAX_BACKOFF_MS = 4_000L;
    public static final long CRASH_LOGCAT_HEALTHY_RUN_MS = 30_000L;
    public static final int DEFAULT_EVENT_MAX_QUEUE = 64;
    public static final int MAX_EVENT_QUEUE = 256;
    public static final int MAX_EVENT_SUMMARY_CHARS = 512;
    public static final int MAX_EVENT_FIELD_CHARS = 256;
    public static final int MAX_EVENT_JSON_BYTES = 65536;
    public static final List<String> ALL_EVENT_KINDS = Collections.unmodifiableList(
            Arrays.asList("activity", "toast", "focus", "crash", "display"));
    private static final Set<String> VALID_SUBSCRIBED_EVENT_KINDS = Collections.unmodifiableSet(
            new HashSet<>(ALL_EVENT_KINDS));
    private static final Set<String> VALID_WIRE_EVENT_KINDS = Collections.unmodifiableSet(
            new HashSet<>(Arrays.asList("activity", "toast", "focus", "crash", "display", "heartbeat")));
    private static final Pattern CRASH_PROCESS_PATTERN =
            Pattern.compile("\\bProcess:\\s*([A-Za-z0-9._]+)");
    private static final Pattern CRASH_ANR_PATTERN =
            Pattern.compile("\\bANR in\\s+([A-Za-z0-9._]+)");
    private static final Pattern CRASH_CMDLINE_PATTERN =
            Pattern.compile("\\bCmdline:\\s*([A-Za-z0-9._]+)");
    private static final Pattern CRASH_MORE_PATTERN =
            Pattern.compile("^\\.\\.\\.\\s+\\d+\\s+more$");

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
    public static final int HYD1_TLV_WARM_ENCODER = 0x002A;
    public static final int HYD1_TLV_WARM_ENCODER_TTL_MS = 0x002B;

    public static final int DEFAULT_WARM_ENCODER_TTL_MS = 15_000;
    public static final int MIN_WARM_ENCODER_TTL_MS = 1_000;
    public static final int MAX_WARM_ENCODER_TTL_MS = 60_000;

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

    /**
     * Normalized cache key for encoder capability alignment lookups.
     */
    public static final class CodecAlignmentKey {
        public final String mime;
        public final String encoderName;

        public CodecAlignmentKey(String mime, String encoderName) {
            this.mime = mime != null ? mime : "";
            this.encoderName = encoderName != null ? encoderName : "";
        }

        @Override
        public boolean equals(Object o) {
            if (this == o) { return true; }
            if (!(o instanceof CodecAlignmentKey)) { return false; }
            CodecAlignmentKey other = (CodecAlignmentKey) o;
            return mime.equals(other.mime) && encoderName.equals(other.encoderName);
        }

        @Override
        public int hashCode() {
            return Objects.hash(mime, encoderName);
        }
    }

    /**
     * Process-lifetime thread-safe encoder alignment cache keyed by {@code (mime, encoderName)}.
     * Transient probe failures ({@code null}, non-positive, or thrown error) return an uncached
     * fallback so later sessions retry cleanly. Per-session {@code minSizeAlignment} and
     * {@code ignoreVideoEncoderConstraints} are applied on top of the cached codec alignment.
     */
    public static final class CodecAlignmentRegistry {
        private final ConcurrentHashMap<CodecAlignmentKey, Integer> cache = new ConcurrentHashMap<>();

        public int cachedCount() {
            return cache.size();
        }

        public Integer getCachedCodecAlignment(String mime, String encoderName) {
            return cache.get(new CodecAlignmentKey(mime, encoderName));
        }

        public int resolve(String mime, String encoderName, int minSizeAlignment,
                           boolean ignoreVideoEncoderConstraints, AlignmentProbe probe) {
            int minAlign = Math.max(1, minSizeAlignment);
            if (ignoreVideoEncoderConstraints) {
                return minAlign;
            }
            CodecAlignmentKey key = new CodecAlignmentKey(mime, encoderName);
            Integer cached = cache.get(key);
            if (cached != null && cached > 0) {
                return Math.max(cached, minAlign);
            }
            synchronized (this) {
                cached = cache.get(key);
                if (cached != null && cached > 0) {
                    return Math.max(cached, minAlign);
                }
                Integer codecAlign;
                try {
                    codecAlign = probe.query();
                } catch (Throwable ignored) {
                    codecAlign = null;
                }
                if (codecAlign == null || codecAlign <= 0) {
                    return Math.max(DEFAULT_CODEC_ALIGNMENT_FALLBACK, minAlign);
                }
                cache.put(key, codecAlign);
                return Math.max(codecAlign, minAlign);
            }
        }
    }

    /**
     * Immutable compatibility key for a parked warm display encoder.
     */
    public static final class WarmEncoderKey {
        public final int displayId;
        public final int codecId;
        public final int encW;
        public final int encH;
        public final int bitRate;
        public final int maxFpsMilli;
        public final String encoderName;
        public final String codecOptions;
        public final int displayWidth;
        public final int displayHeight;
        public final int displayRotation;

        public WarmEncoderKey(int displayId, int codecId, int encW, int encH, int bitRate, int maxFpsMilli,
                              String encoderName, String codecOptions,
                              int displayWidth, int displayHeight, int displayRotation) {
            this.displayId = displayId;
            this.codecId = codecId;
            this.encW = encW;
            this.encH = encH;
            this.bitRate = bitRate;
            this.maxFpsMilli = maxFpsMilli;
            this.encoderName = encoderName != null ? encoderName : "";
            this.codecOptions = codecOptions != null ? codecOptions : "";
            this.displayWidth = displayWidth;
            this.displayHeight = displayHeight;
            this.displayRotation = displayRotation;
        }

        @Override
        public boolean equals(Object o) {
            if (this == o) { return true; }
            if (!(o instanceof WarmEncoderKey)) { return false; }
            WarmEncoderKey other = (WarmEncoderKey) o;
            return displayId == other.displayId
                    && codecId == other.codecId
                    && encW == other.encW
                    && encH == other.encH
                    && bitRate == other.bitRate
                    && maxFpsMilli == other.maxFpsMilli
                    && displayWidth == other.displayWidth
                    && displayHeight == other.displayHeight
                    && displayRotation == other.displayRotation
                    && encoderName.equals(other.encoderName)
                    && codecOptions.equals(other.codecOptions);
        }

        @Override
        public int hashCode() {
            return Objects.hash(displayId, codecId, encW, encH, bitRate, maxFpsMilli,
                    encoderName, codecOptions, displayWidth, displayHeight, displayRotation);
        }
    }

    /**
     * Pure eligibility, TTL clamping, monotonic expiry, bitrate restoration, reuse, and parking
     * policy helpers for daemon warm encoders.
     */
    public static final class WarmEncoderPolicy {
        public static final long NS_PER_MS = 1_000_000L;
        public static final int REATTACH_KEYFRAME_TIMEOUT_MS = 500;

        private WarmEncoderPolicy() {}

        @FunctionalInterface
        public interface IntOperation {
            boolean apply(int value);
        }

        public static int clampWarmEncoderTtlMs(int ttlMs) {
            if (ttlMs < MIN_WARM_ENCODER_TTL_MS) { return MIN_WARM_ENCODER_TTL_MS; }
            if (ttlMs > MAX_WARM_ENCODER_TTL_MS) { return MAX_WARM_ENCODER_TTL_MS; }
            return ttlMs;
        }

        public static long computeExpiresAtNs(long nowNs, int ttlMs) {
            return nowNs + clampWarmEncoderTtlMs(ttlMs) * NS_PER_MS;
        }

        public static boolean isExpiredNs(long nowNs, long expiresAtNs) {
            return (nowNs - expiresAtNs) >= 0L;
        }

        public static boolean isEligibleForWarmEncoder(boolean warmRequested, boolean isCamera,
                                                       boolean isNewDisplay, boolean needsGl, int displayId) {
            return warmRequested && !isCamera && !isNewDisplay && !needsGl && displayId >= 0;
        }

        public static boolean shouldReuseWarmSlot(WarmEncoderKey parkedKey, WarmEncoderKey requestedKey,
                                                  boolean warmEligible, boolean screenOn) {
            return warmEligible && screenOn && parkedKey != null && parkedKey.equals(requestedKey);
        }

        public static boolean shouldReuseWarmSlot(WarmEncoderKey parkedKey, WarmEncoderKey requestedKey,
                                                  boolean warmEligible, boolean screenOn,
                                                  long nowNs, long expiresAtNs) {
            return !isExpiredNs(nowNs, expiresAtNs)
                    && shouldReuseWarmSlot(parkedKey, requestedKey, warmEligible, screenOn);
        }

        public static boolean shouldParkWarmSlot(boolean warmEligible, boolean detachedCleanly,
                                                 boolean encoderErrored, boolean resetRequested,
                                                 boolean daemonShuttingDown, boolean screenOn) {
            return warmEligible && detachedCleanly && !encoderErrored
                    && !resetRequested && !daemonShuttingDown && screenOn;
        }

        public static boolean canParkAfterSurfaceDetach(boolean hasVirtualDisplay, boolean detachSucceeded) {
            return hasVirtualDisplay && detachSucceeded;
        }

        /**
         * Ensures a parked warm encoder's active bitrate matches {@code expectedBitRate}.
         * Skips redundant updates when {@code slotAppliedBitRate == expectedBitRate}.
         * Returns {@code false} when bitrate restoration fails so the caller can evict and cold-open.
         */
        public static boolean ensureWarmBitRate(int slotAppliedBitRate, int expectedBitRate,
                                                IntOperation applyBitRate) {
            if (expectedBitRate <= 0) {
                return false;
            }
            if (slotAppliedBitRate == expectedBitRate) {
                return true;
            }
            if (applyBitRate == null) {
                return false;
            }
            return applyBitRate.apply(expectedBitRate);
        }

        public static boolean shouldRecoverReattachToColdOpen(boolean isReattach, boolean firstFrameSent,
                                                              boolean resetRequested, boolean stopped,
                                                              boolean warmDetachRequested) {
            return isReattach && !firstFrameSent && !resetRequested && !stopped && !warmDetachRequested;
        }

        /**
         * Returns {@code true} when an encoder EOS arrives during warm reattachment before the
         * first reattached keyframe has been emitted and no intentional stop/reset/detach is active.
         */
        public static boolean isUnexpectedEarlyReattachEos(boolean awaitingFirstWarmKeyframe,
                                                           boolean stopped,
                                                           boolean resetRequested,
                                                           boolean warmDetachRequested) {
            return awaitingFirstWarmKeyframe && !stopped && !resetRequested && !warmDetachRequested;
        }
    }

    /**
     * Monotonic deadline tracker for a single parked warm encoder slot.
     * Enforces TTL expiry on read/take even when a main-looper timer callback lags.
     */
    public static final class WarmSlotExpiry<T> {
        private final LongSupplier clockNs;
        private T slot;
        private long expiresAtNs;

        public WarmSlotExpiry() {
            this(System::nanoTime);
        }

        public WarmSlotExpiry(LongSupplier clockNs) {
            this.clockNs = Objects.requireNonNull(clockNs, "clockNs");
        }

        public long nowNs() {
            return clockNs.getAsLong();
        }

        public long expiresAtNs() {
            return expiresAtNs;
        }

        public T peekRaw() {
            return slot;
        }

        public void installAt(T candidate, long parkedAtNs, int ttlMs) {
            this.slot = candidate;
            this.expiresAtNs = WarmEncoderPolicy.computeExpiresAtNs(parkedAtNs, ttlMs);
        }

        public T clear() {
            T old = slot;
            slot = null;
            expiresAtNs = 0L;
            return old;
        }

        public T takeIfSame(T target) {
            if (slot == target) {
                slot = null;
                expiresAtNs = 0L;
                return target;
            }
            return null;
        }

        public T evictIfExpired() {
            if (slot != null && WarmEncoderPolicy.isExpiredNs(nowNs(), expiresAtNs)) {
                return clear();
            }
            return null;
        }
    }

    /**
     * Thread-safe two-phase warm slot parking coordinator shared between
     * {@code VideoAudioBridge.WarmEncoderPool} and JVM regression tests.
     *
     * <p>Phase 1 ({@link #beginPark()}) increments {@code pendingParks} before the disconnecting
     * session detaches its workers, causing arriving {@link #takeOrEvict} calls to wait
     * unconditionally while {@code pendingParks > 0} (even if a slot is already present).
     * Phase 2 ({@link #commitPark} or {@link #abortPark}) runs only after both video and audio
     * workers have terminated, atomically publishing or discarding the staged slot, decrementing
     * {@code pendingParks}, and waking all waiting clients.
     */
    public static final class WarmSlotCoordinator<T> {
        public static final long DEFAULT_PARK_WAIT_MS = 40L;

        private final Object lock;
        private final WarmSlotExpiry<T> slotExpiry;
        private final long parkWaitMs;
        private int pendingParks;
        private boolean closed;

        public WarmSlotCoordinator() {
            this(new Object(), System::nanoTime, DEFAULT_PARK_WAIT_MS);
        }

        public WarmSlotCoordinator(LongSupplier clockNs, long parkWaitMs) {
            this(new Object(), clockNs, parkWaitMs);
        }

        public WarmSlotCoordinator(Object lock, LongSupplier clockNs, long parkWaitMs) {
            this.lock = Objects.requireNonNull(lock, "lock");
            this.slotExpiry = new WarmSlotExpiry<>(clockNs);
            this.parkWaitMs = Math.max(0L, parkWaitMs);
        }

        public Object lock() {
            return lock;
        }

        public long nowNs() {
            return slotExpiry.nowNs();
        }

        public int pendingParks() {
            synchronized (lock) {
                return pendingParks;
            }
        }

        public T peekRawLocked() {
            return slotExpiry.peekRaw();
        }

        public T evictIfExpiredLocked() {
            return slotExpiry.evictIfExpired();
        }

        public boolean isClosedLocked() {
            return closed;
        }

        public boolean isClosed() {
            synchronized (lock) {
                return closed;
            }
        }

        public void beginPark() {
            synchronized (lock) {
                pendingParks++;
            }
        }

        public boolean commitPark(T candidate, long parkedAtNs, int ttlMs,
                                  Consumer<T> onDisplacedLocked,
                                  Consumer<T> onInstalledLocked,
                                  Consumer<T> onRelease) {
            T displaced = null;
            boolean published = false;
            try {
                synchronized (lock) {
                    try {
                        if (!closed && candidate != null) {
                            displaced = slotExpiry.clear();
                            if (displaced != null && onDisplacedLocked != null) {
                                onDisplacedLocked.accept(displaced);
                            }
                            slotExpiry.installAt(candidate, parkedAtNs, ttlMs);
                            if (onInstalledLocked != null) {
                                onInstalledLocked.accept(candidate);
                            }
                            published = true;
                        }
                    } finally {
                        if (pendingParks > 0) {
                            pendingParks--;
                        }
                        lock.notifyAll();
                    }
                }
            } finally {
                if (displaced != null && onRelease != null) {
                    onRelease.accept(displaced);
                }
                if (!published && candidate != null && onRelease != null) {
                    onRelease.accept(candidate);
                }
            }
            return published;
        }

        public void abortPark(T candidate, Consumer<T> onRelease) {
            synchronized (lock) {
                if (pendingParks > 0) {
                    pendingParks--;
                }
                lock.notifyAll();
            }
            if (candidate != null && onRelease != null) {
                onRelease.accept(candidate);
            }
        }

        public T takeOrEvict(Consumer<T> onTakenLocked) {
            synchronized (lock) {
                if (!closed && pendingParks > 0 && parkWaitMs > 0L) {
                    long deadlineNs = System.nanoTime() + parkWaitMs * WarmEncoderPolicy.NS_PER_MS;
                    while (!closed && pendingParks > 0) {
                        long remNs = deadlineNs - System.nanoTime();
                        if (remNs <= 0L) {
                            break;
                        }
                        long waitMs = Math.max(1L,
                                (remNs + WarmEncoderPolicy.NS_PER_MS - 1L) / WarmEncoderPolicy.NS_PER_MS);
                        try {
                            lock.wait(waitMs);
                        } catch (InterruptedException ignored) {
                            Thread.currentThread().interrupt();
                            break;
                        }
                    }
                }
                if (closed || pendingParks > 0) {
                    return null;
                }
                T taken = slotExpiry.clear();
                if (taken != null && onTakenLocked != null) {
                    onTakenLocked.accept(taken);
                }
                return taken;
            }
        }

        public T clear(Consumer<T> onClearedLocked) {
            synchronized (lock) {
                T old = slotExpiry.clear();
                if (old != null && onClearedLocked != null) {
                    onClearedLocked.accept(old);
                }
                return old;
            }
        }

        public T takeIfSame(T target, Consumer<T> onClearedLocked) {
            synchronized (lock) {
                T old = slotExpiry.takeIfSame(target);
                if (old != null && onClearedLocked != null) {
                    onClearedLocked.accept(old);
                }
                return old;
            }
        }

        public T close(Consumer<T> onClearedLocked) {
            synchronized (lock) {
                closed = true;
                T old = slotExpiry.clear();
                if (old != null && onClearedLocked != null) {
                    onClearedLocked.accept(old);
                }
                lock.notifyAll();
                return old;
            }
        }
    }

    /**
     * Thread-safe atomic staging cell for a single session's pending warm-park candidate.
     * Once {@link #takeAndFinalize()} runs (e.g. after DaemonMain joins or times out waiting
     * for workers), the cell enters a terminal finalized state and any late {@link #stage}
     * from a delayed video worker immediately releases the candidate so it can never be stranded.
     */
    public static final class WarmSlotStaging<T> {
        private final Object lock = new Object();
        private boolean finalized;
        private T staged;

        public boolean stage(T candidate, Consumer<T> releaser) {
            if (candidate == null) {
                return false;
            }
            T toRelease = null;
            boolean accepted;
            synchronized (lock) {
                if (finalized) {
                    toRelease = candidate;
                    accepted = false;
                } else {
                    if (staged != candidate) {
                        toRelease = staged;
                        staged = candidate;
                    }
                    accepted = true;
                }
            }
            if (toRelease != null && releaser != null) {
                releaser.accept(toRelease);
            }
            return accepted;
        }

        public T takeAndFinalize() {
            synchronized (lock) {
                finalized = true;
                T out = staged;
                staged = null;
                return out;
            }
        }

        public boolean isFinalized() {
            synchronized (lock) {
                return finalized;
            }
        }
    }

    /**
     * Thread-safe audio capture stop/registration coordinator shared between {@code VideoAudioBridge}
     * and JVM regression tests. Guarantees that a warm disconnect stops audio immediately without
     * setting video {@code stopped}, and that an audio recorder registered after stop is immediately
     * stopped/released exactly once.
     */
    public static final class AudioCaptureGuard<R> {
        private final Object lock;
        private volatile boolean audioStopped;
        private R active;

        public AudioCaptureGuard() {
            this(new Object());
        }

        public AudioCaptureGuard(Object lock) {
            this.lock = Objects.requireNonNull(lock, "lock");
        }

        public boolean isAudioStopped() {
            return audioStopped;
        }

        public boolean shouldContinue(boolean sessionStopped) {
            return !sessionStopped && !audioStopped;
        }

        public boolean register(R resource, Consumer<R> stopAndRelease) {
            synchronized (lock) {
                if (audioStopped) {
                    if (resource != null && stopAndRelease != null) {
                        stopAndRelease.accept(resource);
                    }
                    return false;
                }
                active = resource;
                return true;
            }
        }

        public void stopActive(Consumer<R> stopAndRelease) {
            audioStopped = true;
            synchronized (lock) {
                R rec = active;
                active = null;
                if (rec != null && stopAndRelease != null) {
                    stopAndRelease.accept(rec);
                }
            }
        }

        public void releaseIfActive(R resource, Consumer<R> release) {
            synchronized (lock) {
                if (active == resource) {
                    active = null;
                    if (release != null) {
                        release.accept(resource);
                    }
                }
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
        public boolean warmEncoder = false;
        public int warmEncoderTtlMs = DEFAULT_WARM_ENCODER_TTL_MS;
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
                case HYD1_TLV_WARM_ENCODER:       cfg.warmEncoder = readTlvBool(buf, pos, vlen, tag); break;
                case HYD1_TLV_WARM_ENCODER_TTL_MS: {
                    int ttl = readTlvI32(buf, pos, vlen, tag);
                    if (ttl < MIN_WARM_ENCODER_TTL_MS || ttl > MAX_WARM_ENCODER_TTL_MS) {
                        throw new IllegalArgumentException(
                                "TLV WARM_ENCODER_TTL_MS out of range [" + MIN_WARM_ENCODER_TTL_MS
                                + ", " + MAX_WARM_ENCODER_TTL_MS + "]: " + ttl);
                    }
                    cfg.warmEncoderTtlMs = ttl;
                    break;
                }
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
        public final boolean compact;
        public final boolean peek;

        UiTreeReq(int displayId, int maxDepth, int maxNodes, boolean includeInvisible, boolean compact) {
            this(displayId, maxDepth, maxNodes, includeInvisible, compact, false);
        }

        UiTreeReq(int displayId, int maxDepth, int maxNodes, boolean includeInvisible, boolean compact, boolean peek) {
            this.displayId = displayId;
            this.maxDepth = maxDepth;
            this.maxNodes = maxNodes;
            this.includeInvisible = includeInvisible;
            this.compact = compact;
            this.peek = peek;
        }
    }

    public static final class DisplayRpcReq {
        public final String action;
        public final String name;
        public final int width;
        public final int height;
        public final int dpi;
        public final int displayId;
        public final long ttlMs;

        DisplayRpcReq(String action, String name, int width, int height, int dpi, int displayId, long ttlMs) {
            this.action = action;
            this.name = name;
            this.width = width;
            this.height = height;
            this.dpi = dpi;
            this.displayId = displayId;
            this.ttlMs = ttlMs;
        }
    }

    public static final class ClipboardRpcReq {
        public final String op;
        public final String text;

        ClipboardRpcReq(String op, String text) {
            this.op = op;
            this.text = text;
        }
    }

    public static ClipboardRpcReq parseClipboardRpcReq(byte[] body) {
        Map<String, Object> obj = parseJsonObject(body, false);
        String op = getRequiredString(obj, "op");
        if ("get".equals(op)) {
            if (obj.size() != 1) {
                throw new IllegalArgumentException("clipboard get accepts only 'op'");
            }
            return new ClipboardRpcReq("get", "");
        }
        if ("set".equals(op)) {
            for (String key : obj.keySet()) {
                if (!"op".equals(key) && !"text".equals(key)) {
                    throw new IllegalArgumentException("unknown clipboard field: " + key);
                }
            }
            String text = getRequiredString(obj, "text");
            if (text.indexOf('\0') >= 0) {
                throw new IllegalArgumentException("clipboard text must not contain NUL");
            }
            if (text.getBytes(StandardCharsets.UTF_8).length > MAX_CLIPBOARD_UTF8_BYTES) {
                throw new IllegalArgumentException("clipboard text exceeds " + MAX_CLIPBOARD_UTF8_BYTES + " bytes");
            }
            return new ClipboardRpcReq("set", text);
        }
        throw new IllegalArgumentException("unsupported clipboard op: " + op);
    }

    public static boolean isSafeVirtualDisplayName(String name) {
        if (name == null || name.isEmpty() || name.length() > 64) {
            return false;
        }
        for (int i = 0; i < name.length(); i++) {
            char c = name.charAt(i);
            boolean ok = (c >= 'a' && c <= 'z')
                    || (c >= 'A' && c <= 'Z')
                    || (c >= '0' && c <= '9')
                    || c == '.'
                    || c == '_'
                    || c == '-';
            if (!ok) {
                return false;
            }
        }
        return true;
    }

    public static DisplayRpcReq parseDisplayRpcReq(byte[] body) {
        Map<String, Object> obj = parseJsonObject(body, false);
        for (String key : obj.keySet()) {
            switch (key) {
                case "action":
                case "name":
                case "width":
                case "height":
                case "dpi":
                case "display_id":
                case "ttl_ms":
                    break;
                default:
                    throw new IllegalArgumentException("unknown display RPC field: " + key);
            }
        }
        String action = getRequiredString(obj, "action");
        switch (action) {
            case "list":
                if (obj.size() != 1) {
                    throw new IllegalArgumentException("display list accepts only 'action'");
                }
                return new DisplayRpcReq("list", "", 0, 0, 0, 0, 0L);
            case "create": {
                if (obj.containsKey("display_id")) {
                    throw new IllegalArgumentException("display create does not accept 'display_id'");
                }
                String name = getOptionalString(obj, "name", "hyd-vd");
                if (!isSafeVirtualDisplayName(name)) {
                    throw new IllegalArgumentException("invalid virtual display name");
                }
                int width = getOptionalInt(obj, "width", 1080);
                int height = getOptionalInt(obj, "height", 1920);
                int dpi = getOptionalInt(obj, "dpi", 420);
                long ttlMs = DEFAULT_VDISPLAY_TTL_MS;
                if (obj.containsKey("ttl_ms")) {
                    Object rawTtl = obj.get("ttl_ms");
                    if (!(rawTtl instanceof Long)) {
                        throw new IllegalArgumentException("ttl_ms must be an integer");
                    }
                    ttlMs = ((Long) rawTtl).longValue();
                    if (ttlMs <= 0L || ttlMs > MAX_VDISPLAY_TTL_MS) {
                        throw new IllegalArgumentException("ttl_ms out of range 1.." + MAX_VDISPLAY_TTL_MS);
                    }
                }
                if (width < MIN_VDISPLAY_DIM || width > MAX_VDISPLAY_DIM) {
                    throw new IllegalArgumentException("width out of range " + MIN_VDISPLAY_DIM + ".." + MAX_VDISPLAY_DIM);
                }
                if (height < MIN_VDISPLAY_DIM || height > MAX_VDISPLAY_DIM) {
                    throw new IllegalArgumentException("height out of range " + MIN_VDISPLAY_DIM + ".." + MAX_VDISPLAY_DIM);
                }
                if (dpi < MIN_VDISPLAY_DPI || dpi > MAX_VDISPLAY_DPI) {
                    throw new IllegalArgumentException("dpi out of range " + MIN_VDISPLAY_DPI + ".." + MAX_VDISPLAY_DPI);
                }
                return new DisplayRpcReq("create", name, width, height, dpi, 0, ttlMs);
            }
            case "destroy": {
                for (String key : obj.keySet()) {
                    if (!"action".equals(key) && !"display_id".equals(key)) {
                        throw new IllegalArgumentException("display destroy does not accept '" + key + "'");
                    }
                }
                int displayId = getOptionalInt(obj, "display_id", 0);
                if (displayId <= 0) {
                    throw new IllegalArgumentException("display_id must be > 0");
                }
                return new DisplayRpcReq("destroy", "", 0, 0, 0, displayId, 0L);
            }
            default:
                throw new IllegalArgumentException("unknown display action: " + action);
        }
    }

    public static String fnv1a64Hex(byte[] raw) {
        long h = 0xcbf29ce484222325L;
        long prime = 0x100000001b3L;
        for (int i = 0; i < raw.length; i++) {
            h ^= (raw[i] & 0xffL);
            h *= prime;
        }
        StringBuilder sb = new StringBuilder(16);
        for (int k = 0; k < 16; k++) {
            int shift = (15 - k) * 4;
            int nib = (int) ((h >>> shift) & 0x0fL);
            sb.append((char) (nib < 10 ? ('0' + nib) : ('a' + (nib - 10))));
        }
        return sb.toString();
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
        return parseSnapshotMap(parseJsonObject(body, true), 0);
    }

    private static SnapshotReq parseSnapshotMap(Map<String, Object> obj, int defaultDisplayId) {
        int displayId = getOptionalInt(obj, "display_id", defaultDisplayId);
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

    public static String snapshotFormatName(int formatCode) {
        switch (formatCode) {
            case HYD1_SNAP_FMT_PNG: return "png";
            case HYD1_SNAP_FMT_JPEG: return "jpeg";
            case HYD1_SNAP_FMT_RGBA: return "rgba";
            case HYD1_SNAP_FMT_WEBP: return "webp";
            default: throw new IllegalArgumentException("invalid snapshot format code: " + formatCode);
        }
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
        return parseUiTreeMap(parseJsonObject(body, true), 0);
    }

    private static UiTreeReq parseUiTreeMap(Map<String, Object> obj, int defaultDisplayId) {
        int displayId = getOptionalInt(obj, "display_id", defaultDisplayId);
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
        boolean compact = getOptionalBool(obj, "compact", false);
        boolean peek = getOptionalBool(obj, "peek", false);
        return new UiTreeReq(displayId, maxDepth, maxNodes, includeInvisible, compact, peek);
    }

    public static OpenUrlReq parseOpenUrlReq(byte[] body) {
        return parseOpenUrlMap(parseJsonObject(body, false), 0);
    }

    private static OpenUrlReq parseOpenUrlMap(Map<String, Object> obj, int defaultDisplayId) {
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
        int displayId = getOptionalInt(obj, "display_id", defaultDisplayId);
        if (displayId < 0) {
            throw new IllegalArgumentException("display_id must be >= 0");
        }
        return new OpenUrlReq(url, displayId);
    }

    public static InputReq parseInputReq(byte[] body) {
        Map<String, Object> obj = parseJsonObject(body, false);
        String kind = getRequiredString(obj, "kind");
        return parseInputMap(obj, kind, 0);
    }

    private static InputReq parseInputMap(Map<String, Object> obj, String kind, int defaultDisplayId) {
        int displayId = getOptionalInt(obj, "display_id", defaultDisplayId);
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
        return parseLaunchAppMap(parseJsonObject(body, false), 0);
    }

    private static LaunchAppReq parseLaunchAppMap(Map<String, Object> obj, int defaultDisplayId) {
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
        int displayId = getOptionalInt(obj, "display_id", defaultDisplayId);
        if (displayId < 0) {
            throw new IllegalArgumentException("display_id must be >= 0");
        }
        return new LaunchAppReq(pkg, forceStop, displayId);
    }

    public static void parseDeviceInfoReq(byte[] body) {
        parseJsonObject(body, true);
    }

    // ---------- Wave 2: Ref-indexed snapshots, selectors, wait, semantic action, batch ----------

    private static boolean isNonEmptyTrimmed(String s) {
        if (s == null || s.isEmpty()) {
            return false;
        }
        for (int i = 0; i < s.length(); i++) {
            if (!Character.isWhitespace(s.charAt(i))) {
                return true;
            }
        }
        return false;
    }

    private static String nullToEmpty(String s) {
        return s != null ? s : "";
    }

    /**
     * Pure deterministic rule for assigning short snapshot refs ({@code @e1}, {@code @e2}, ...).
     * Requires non-empty bounds and either an interactive/stateful flag or non-empty trimmed
     * {@code text}, {@code contentDesc}, or {@code resourceId}.
     */
    public static boolean isMeaningfulUiNode(int left, int top, int right, int bottom,
                                             String text, String contentDesc, String resourceId,
                                             boolean clickable, boolean scrollable, boolean focused,
                                             boolean selected, boolean checked, boolean editable) {
        if (right <= left || bottom <= top) {
            return false;
        }
        if (clickable || scrollable || focused || selected || checked || editable) {
            return true;
        }
        return isNonEmptyTrimmed(text) || isNonEmptyTrimmed(contentDesc) || isNonEmptyTrimmed(resourceId);
    }

    public static boolean isValidRef(String ref) {
        if (ref == null || ref.length() < 3 || ref.length() > 16) {
            return false;
        }
        if (ref.charAt(0) != '@' || ref.charAt(1) != 'e') {
            return false;
        }
        char firstDigit = ref.charAt(2);
        if (firstDigit < '1' || firstDigit > '9') {
            return false;
        }
        for (int i = 3; i < ref.length(); i++) {
            char c = ref.charAt(i);
            if (c < '0' || c > '9') {
                return false;
            }
        }
        return true;
    }

    public static final class UiNodeSnapshot {
        public final int left;
        public final int top;
        public final int right;
        public final int bottom;
        public final String className;
        public final String packageName;
        public final String text;
        public final String contentDesc;
        public final String resourceId;
        public final boolean clickable;
        public final boolean scrollable;
        public final boolean enabled;
        public final boolean focused;
        public final boolean selected;
        public final boolean checked;
        public final boolean editable;
        public final int siblingCount;
        public final int childIndex;

        public UiNodeSnapshot(int left, int top, int right, int bottom,
                              String className, String packageName, String text,
                              String contentDesc, String resourceId,
                              boolean clickable, boolean scrollable, boolean enabled,
                              boolean focused, boolean selected, boolean checked, boolean editable) {
            this(left, top, right, bottom, className, packageName, text, contentDesc, resourceId,
                    clickable, scrollable, enabled, focused, selected, checked, editable, -1, -1);
        }

        public UiNodeSnapshot(int left, int top, int right, int bottom,
                              String className, String packageName, String text,
                              String contentDesc, String resourceId,
                              boolean clickable, boolean scrollable, boolean enabled,
                              boolean focused, boolean selected, boolean checked, boolean editable,
                              int siblingCount, int childIndex) {
            this.left = left;
            this.top = top;
            this.right = right;
            this.bottom = bottom;
            this.className = nullToEmpty(className);
            this.packageName = nullToEmpty(packageName);
            this.text = nullToEmpty(text);
            this.contentDesc = nullToEmpty(contentDesc);
            this.resourceId = nullToEmpty(resourceId);
            this.clickable = clickable;
            this.scrollable = scrollable;
            this.enabled = enabled;
            this.focused = focused;
            this.selected = selected;
            this.checked = checked;
            this.editable = editable;
            this.siblingCount = siblingCount;
            this.childIndex = childIndex;
        }

        public int centerX() {
            return left + (right - left) / 2;
        }

        public int centerY() {
            return top + (bottom - top) / 2;
        }
    }

    public static final class CachedRefTarget {
        public final String ref;
        public final int displayId;
        public final int left;
        public final int top;
        public final int right;
        public final int bottom;
        public final String className;
        public final String packageName;
        public final String text;
        public final String contentDesc;
        public final String resourceId;
        public final boolean clickable;
        public final boolean scrollable;
        public final boolean editable;
        public final boolean enabled;
        public final int occurrenceIndex;
        public final int totalMatches;
        public final int siblingCount;
        public final int childIndex;

        public CachedRefTarget(String ref, int displayId, int left, int top, int right, int bottom,
                               String className, String packageName, String text,
                               String contentDesc, String resourceId,
                               boolean clickable, boolean scrollable, boolean editable,
                               int occurrenceIndex) {
            this(ref, displayId, left, top, right, bottom, className, packageName, text,
                    contentDesc, resourceId, clickable, scrollable, editable, true,
                    occurrenceIndex, -1, -1, -1);
        }

        public CachedRefTarget(String ref, int displayId, int left, int top, int right, int bottom,
                               String className, String packageName, String text,
                               String contentDesc, String resourceId,
                               boolean clickable, boolean scrollable, boolean editable,
                               boolean enabled, int occurrenceIndex, int totalMatches,
                               int siblingCount, int childIndex) {
            this.ref = ref;
            this.displayId = displayId;
            this.left = left;
            this.top = top;
            this.right = right;
            this.bottom = bottom;
            this.className = nullToEmpty(className);
            this.packageName = nullToEmpty(packageName);
            this.text = nullToEmpty(text);
            this.contentDesc = nullToEmpty(contentDesc);
            this.resourceId = nullToEmpty(resourceId);
            this.clickable = clickable;
            this.scrollable = scrollable;
            this.editable = editable;
            this.enabled = enabled;
            this.occurrenceIndex = occurrenceIndex;
            this.totalMatches = totalMatches;
            this.siblingCount = siblingCount;
            this.childIndex = childIndex;
        }

        public int centerX() {
            return left + (right - left) / 2;
        }

        public int centerY() {
            return top + (bottom - top) / 2;
        }
    }

    /**
     * Collision-free identity signature used for matching snapshot refs across tree dumps
     * and live accessibility lookups.
     */
    public static String refIdentitySignature(String className, String resourceId,
                                              String text, String contentDesc,
                                              boolean clickable, boolean enabled) {
        String c = nullToEmpty(className);
        String r = nullToEmpty(resourceId);
        String t = nullToEmpty(text);
        String d = nullToEmpty(contentDesc);
        return c.length() + ":" + c + "|"
                + r.length() + ":" + r + "|"
                + t.length() + ":" + t + "|"
                + d.length() + ":" + d + "|"
                + (clickable ? '1' : '0') + (enabled ? '1' : '0');
    }

    public static final class RefMatchResult {
        public final int index;
        public final String code;
        public final String error;

        private RefMatchResult(int index, String code, String error) {
            this.index = index;
            this.code = code;
            this.error = error;
        }

        public boolean ok() {
            return index >= 0;
        }

        static RefMatchResult matched(int index) {
            return new RefMatchResult(index, null, null);
        }

        static RefMatchResult vanished(String error) {
            return new RefMatchResult(-1, "ref_vanished", error);
        }

        static RefMatchResult stale(String error) {
            return new RefMatchResult(-1, "stale_ref", error);
        }
    }

    /**
     * Strictly resolves a cached ref target among live visible nodes sharing its identity signature.
     * Requires complete snapshot identity evidence ({@code totalMatches > 0}), exact occurrence index,
     * matching total count, compatible sibling count / child index, and bounded geometry drift so
     * shifted duplicate rows or truncated snapshots never resolve to the wrong node.
     */
    public static RefMatchResult selectCachedRefIndex(CachedRefTarget target,
                                                      List<UiNodeSnapshot> matchingLiveNodes,
                                                      UiSelector sel) {
        if (target == null) {
            return RefMatchResult.stale("missing cached ref target");
        }
        if (target.totalMatches <= 0) {
            return RefMatchResult.stale(
                    "ref '" + target.ref
                            + "' cached ref identity is incomplete (truncated snapshot); refresh ui snapshot or use an explicit selector");
        }
        int liveCount = matchingLiveNodes != null ? matchingLiveNodes.size() : 0;
        if (liveCount != target.totalMatches) {
            return RefMatchResult.vanished(
                    "ref '" + target.ref + "' identity match count changed ("
                            + target.totalMatches + " -> " + liveCount + ")");
        }
        if (target.occurrenceIndex < 0 || target.occurrenceIndex >= liveCount) {
            return RefMatchResult.vanished(
                    "ref '" + target.ref + "' occurrence " + target.occurrenceIndex
                            + " vanished (" + liveCount + " matching)");
        }
        UiNodeSnapshot candidate = matchingLiveNodes.get(target.occurrenceIndex);
        if (!matchesCachedRefTarget(target, candidate)) {
            return RefMatchResult.vanished(
                    "ref '" + target.ref + "' at occurrence " + target.occurrenceIndex
                            + " no longer matches cached identity");
        }
        if (sel != null && !matchesSelector(sel, candidate.className, candidate.text,
                candidate.contentDesc, candidate.resourceId, candidate.clickable, candidate.enabled)) {
            return RefMatchResult.vanished(
                    "ref '" + target.ref + "' at occurrence " + target.occurrenceIndex
                            + " no longer satisfies selector predicates");
        }
        if (target.siblingCount >= 0 && candidate.siblingCount >= 0
                && candidate.siblingCount != target.siblingCount) {
            return RefMatchResult.vanished(
                    "ref '" + target.ref + "' sibling count changed ("
                            + target.siblingCount + " -> " + candidate.siblingCount + ")");
        }
        if (target.childIndex >= 0 && candidate.childIndex >= 0
                && candidate.childIndex != target.childIndex) {
            return RefMatchResult.vanished(
                    "ref '" + target.ref + "' child index changed ("
                            + target.childIndex + " -> " + candidate.childIndex + ")");
        }
        int targetW = target.right - target.left;
        int targetH = target.bottom - target.top;
        int liveW = candidate.right - candidate.left;
        int liveH = candidate.bottom - candidate.top;
        if (targetW > 0 && targetH > 0) {
            int maxDw = Math.max(8, targetW / 2);
            int maxDh = Math.max(8, targetH / 2);
            if (Math.abs((long) liveW - (long) targetW) > maxDw
                    || Math.abs((long) liveH - (long) targetH) > maxDh) {
                return RefMatchResult.vanished(
                        "ref '" + target.ref + "' bounds size shifted incompatibly");
            }
            long dx = Math.abs((long) candidate.centerX() - (long) target.centerX());
            long dy = Math.abs((long) candidate.centerY() - (long) target.centerY());
            long maxDx = (target.totalMatches == 1) ? Math.max(24L, targetW) : Math.max(8L, targetW / 2);
            long maxDy = (target.totalMatches == 1) ? Math.max(24L, targetH) : Math.max(8L, targetH / 2);
            if (dx > maxDx || dy > maxDy) {
                return RefMatchResult.vanished(
                        "ref '" + target.ref + "' bounds position shifted incompatibly");
            }
        }
        return RefMatchResult.matched(target.occurrenceIndex);
    }

    public static final class RefLookupResult {
        public final boolean ok;
        public final String code;
        public final String error;
        public final String snapshotId;
        public final CachedRefTarget target;

        private RefLookupResult(boolean ok, String code, String error, String snapshotId, CachedRefTarget target) {
            this.ok = ok;
            this.code = code;
            this.error = error;
            this.snapshotId = snapshotId;
            this.target = target;
        }

        static RefLookupResult found(String snapshotId, CachedRefTarget target) {
            return new RefLookupResult(true, null, null, snapshotId, target);
        }

        static RefLookupResult missing(String code, String error) {
            return new RefLookupResult(false, code, error, null, null);
        }
    }

    /**
     * Thread-safe bounded snapshot cache mapping per-boot generation snapshot IDs
     * ({@code "g<8-hex>-s1"}, {@code "g<8-hex>-s2"}, ...) and bounded per-display latest
     * snapshot IDs to their {@code @eN} ref targets.
     */
    public static final class SnapshotCache {
        private static final SecureRandom BOOT_RNG = new SecureRandom();

        private static final class Entry {
            final int displayId;
            final Map<String, CachedRefTarget> refs;

            Entry(int displayId, Map<String, CachedRefTarget> refs) {
                this.displayId = displayId;
                this.refs = refs;
            }
        }

        private final int maxEntries;
        private final String bootPrefix;
        private long seq;
        private final LinkedHashMap<String, Entry> entries = new LinkedHashMap<>();
        private final Map<Integer, String> latestByDisplay = new LinkedHashMap<>();

        private static String generateBootPrefix() {
            int r = BOOT_RNG.nextInt();
            return String.format(Locale.ROOT, "g%08x-", r);
        }

        public SnapshotCache(int maxEntries) {
            this(maxEntries, generateBootPrefix());
        }

        public SnapshotCache(int maxEntries, String bootPrefix) {
            if (maxEntries < 1) {
                throw new IllegalArgumentException("maxEntries must be >= 1");
            }
            if (bootPrefix == null || bootPrefix.isEmpty() || bootPrefix.length() > 32
                    || hasControlChar(bootPrefix)) {
                throw new IllegalArgumentException("invalid bootPrefix");
            }
            this.maxEntries = maxEntries;
            this.bootPrefix = bootPrefix;
        }

        public synchronized String record(int displayId, Map<String, CachedRefTarget> refs) {
            seq++;
            String snapshotId = bootPrefix + "s" + seq;
            Map<String, CachedRefTarget> copy = new LinkedHashMap<>();
            if (refs != null) {
                copy.putAll(refs);
            }
            entries.put(snapshotId, new Entry(displayId, copy));
            latestByDisplay.put(Integer.valueOf(displayId), snapshotId);
            while (entries.size() > maxEntries) {
                Iterator<Map.Entry<String, Entry>> it = entries.entrySet().iterator();
                Map.Entry<String, Entry> oldest = it.next();
                String oldestKey = oldest.getKey();
                Integer evictedDisplay = Integer.valueOf(oldest.getValue().displayId);
                it.remove();
                if (oldestKey.equals(latestByDisplay.get(evictedDisplay))) {
                    latestByDisplay.remove(evictedDisplay);
                }
            }
            return snapshotId;
        }

        public synchronized String latestSnapshotId(int displayId) {
            return latestByDisplay.get(Integer.valueOf(displayId));
        }

        public synchronized String recordOrPeek(int displayId, Map<String, CachedRefTarget> refs, boolean peek) {
            if (peek) {
                String existing = latestByDisplay.get(Integer.valueOf(displayId));
                return existing != null ? existing : "";
            }
            return record(displayId, refs);
        }

        public synchronized boolean isLatest(int displayId, String snapshotId) {
            if (snapshotId == null || snapshotId.isEmpty()) {
                return false;
            }
            return snapshotId.equals(latestByDisplay.get(Integer.valueOf(displayId)))
                    && entries.containsKey(snapshotId);
        }

        public synchronized int size() {
            return entries.size();
        }

        public synchronized int latestDisplayCount() {
            return latestByDisplay.size();
        }

        public synchronized RefLookupResult resolve(int displayId, String requestedSnapshotId, String ref) {
            if (!isValidRef(ref)) {
                return RefLookupResult.missing("not_found", "invalid ref syntax: " + ref);
            }
            String latestId = latestByDisplay.get(Integer.valueOf(displayId));
            String targetId;
            if (requestedSnapshotId != null && !requestedSnapshotId.isEmpty()) {
                Entry requested = entries.get(requestedSnapshotId);
                if (requested == null) {
                    return RefLookupResult.missing("stale_ref",
                            "snapshot_id '" + requestedSnapshotId + "' is unknown or evicted");
                }
                if (requested.displayId != displayId) {
                    return RefLookupResult.missing("stale_ref",
                            "snapshot_id '" + requestedSnapshotId + "' belongs to display "
                                    + requested.displayId + ", not " + displayId);
                }
                if (!requestedSnapshotId.equals(latestId)) {
                    return RefLookupResult.missing("stale_ref",
                            "snapshot_id '" + requestedSnapshotId + "' is stale (latest is '"
                                    + latestId + "')");
                }
                targetId = requestedSnapshotId;
            } else {
                if (latestId == null) {
                    return RefLookupResult.missing("stale_ref",
                            "no ui snapshot cached for display " + displayId);
                }
                if (!entries.containsKey(latestId)) {
                    return RefLookupResult.missing("stale_ref",
                            "latest snapshot '" + latestId + "' for display " + displayId + " was evicted");
                }
                targetId = latestId;
            }
            Entry entry = entries.get(targetId);
            CachedRefTarget target = entry.refs.get(ref);
            if (target == null) {
                return RefLookupResult.missing("not_found",
                        "ref '" + ref + "' not found in snapshot '" + targetId + "'");
            }
            return RefLookupResult.found(targetId, target);
        }
    }

    public static final class UiSelector {
        public final String ref;
        public final String snapshotId;
        public final String text;
        public final String textContains;
        public final String resourceId;
        public final String contentDesc;
        public final String className;
        public final String role;
        public final int index;
        public final Boolean clickable;
        public final Boolean enabled;

        UiSelector(String ref, String snapshotId, String text, String textContains,
                   String resourceId, String contentDesc, String className, String role,
                   int index, Boolean clickable, Boolean enabled) {
            this.ref = ref;
            this.snapshotId = snapshotId;
            this.text = text;
            this.textContains = textContains;
            this.resourceId = resourceId;
            this.contentDesc = contentDesc;
            this.className = className;
            this.role = role;
            this.index = index;
            this.clickable = clickable;
            this.enabled = enabled;
        }
    }

    public static UiSelector parseUiSelector(byte[] body) {
        return parseUiSelectorMap(parseJsonObject(body, false), true);
    }

    private static UiSelector parseUiSelectorMap(Map<String, Object> obj, boolean requirePredicate) {
        for (String key : obj.keySet()) {
            switch (key) {
                case "ref":
                case "snapshot_id":
                case "text":
                case "text_contains":
                case "resource_id":
                case "content_desc":
                case "class_name":
                case "role":
                case "index":
                case "clickable":
                case "enabled":
                    break;
                default:
                    throw new IllegalArgumentException("unknown selector field: " + key);
            }
        }
        String ref = getOptionalNullableString(obj, "ref", "selector.ref");
        if (ref != null && !isValidRef(ref)) {
            throw new IllegalArgumentException("invalid selector ref (expected @e1, @e2, ...): " + ref);
        }
        String snapshotId = getOptionalNullableString(obj, "snapshot_id", "selector.snapshot_id");
        if (snapshotId != null) {
            if (snapshotId.isEmpty() || snapshotId.length() > 64 || hasControlChar(snapshotId)) {
                throw new IllegalArgumentException("invalid selector snapshot_id");
            }
            if (ref == null) {
                throw new IllegalArgumentException("selector snapshot_id requires ref");
            }
        }
        String text = validateOptionalPredicateString(obj, "text");
        String textContains = validateOptionalPredicateString(obj, "text_contains");
        String resourceId = validateOptionalPredicateString(obj, "resource_id");
        String contentDesc = validateOptionalPredicateString(obj, "content_desc");
        String className = validateOptionalPredicateString(obj, "class_name");
        String role = validateOptionalPredicateString(obj, "role");
        if (role != null && role.trim().isEmpty()) {
            throw new IllegalArgumentException("selector.role must not be empty");
        }
        int index = getOptionalInt(obj, "index", 0);
        if (index < 0 || index > MAX_SELECTOR_INDEX) {
            throw new IllegalArgumentException("selector index must be in 0.." + MAX_SELECTOR_INDEX);
        }
        if (ref != null && index > 0) {
            throw new IllegalArgumentException("selector ref cannot be combined with index > 0");
        }
        Boolean clickable = getOptionalNullableBool(obj, "clickable", "selector.clickable");
        Boolean enabled = getOptionalNullableBool(obj, "enabled", "selector.enabled");

        boolean hasPredicate = ref != null
                || text != null
                || textContains != null
                || resourceId != null
                || contentDesc != null
                || className != null
                || role != null
                || clickable != null
                || enabled != null;
        if (requirePredicate && !hasPredicate) {
            throw new IllegalArgumentException("selector must specify at least one predicate");
        }
        return new UiSelector(ref, snapshotId, text, textContains, resourceId, contentDesc,
                className, role, index, clickable, enabled);
    }

    private static String validateOptionalPredicateString(Map<String, Object> obj, String key) {
        String v = getOptionalNullableString(obj, key, "selector." + key);
        if (v != null) {
            if (v.getBytes(StandardCharsets.UTF_8).length > MAX_RPC_TEXT_CHARS) {
                throw new IllegalArgumentException("selector." + key + " exceeds " + MAX_RPC_TEXT_CHARS + " bytes");
            }
            if (v.indexOf('\0') >= 0) {
                throw new IllegalArgumentException("selector." + key + " must not contain NUL bytes");
            }
        }
        return v;
    }

    /**
     * Matches an Android node {@code className} against a canonical semantic {@code role}
     * ({@code button}, {@code checkbox}, {@code edit_text}/{@code edittext}/{@code input}/{@code textbox},
     * {@code text}/{@code textview}, {@code image}/{@code imageview}, {@code switch}, {@code toggle},
     * {@code list}, {@code scroll}, {@code tab}, {@code radio}/{@code radiobutton},
     * {@code seekbar}/{@code slider}, {@code webview}, {@code dialog}) using exact simple class-name
     * matching (or exact case-insensitive class-name match when {@code role} contains {@code '.'}).
     */
    public static boolean matchesRole(String className, String role) {
        if (className == null || role == null) {
            return false;
        }
        String normRole = role.trim().toLowerCase(Locale.ROOT);
        if (normRole.isEmpty()) {
            return false;
        }
        String cls = className.trim();
        if (cls.isEmpty()) {
            return false;
        }
        int lastDot = cls.lastIndexOf('.');
        String simple = lastDot >= 0 ? cls.substring(lastDot + 1) : cls;
        String simpleLower = simple.toLowerCase(Locale.ROOT);
        if (simpleLower.isEmpty()) {
            return false;
        }
        switch (normRole) {
            case "button":
                return simpleLower.equals("button")
                        || simpleLower.equals("imagebutton")
                        || simpleLower.equals("materialbutton")
                        || simpleLower.equals("appcompatbutton")
                        || simpleLower.equals("appcompatimagebutton")
                        || simpleLower.equals("floatingactionbutton")
                        || simpleLower.equals("extendedfloatingactionbutton")
                        || simpleLower.equals("compoundbutton");
            case "checkbox":
                return simpleLower.equals("checkbox")
                        || simpleLower.equals("appcompatcheckbox")
                        || simpleLower.equals("materialcheckbox");
            case "edit_text":
            case "edittext":
            case "input":
            case "textbox":
                return simpleLower.equals("edittext")
                        || simpleLower.equals("appcompatedittext")
                        || simpleLower.equals("textinputedittext")
                        || simpleLower.equals("autocompletetextview")
                        || simpleLower.equals("appcompatautocompletetextview")
                        || simpleLower.equals("multiautocompletetextview")
                        || simpleLower.equals("appcompatmultiautocompletetextview")
                        || simpleLower.equals("materialautocompletetextview");
            case "text":
            case "textview":
                return simpleLower.equals("textview")
                        || simpleLower.equals("appcompattextview")
                        || simpleLower.equals("materialtextview")
                        || simpleLower.equals("checkedtextview")
                        || simpleLower.equals("appcompatcheckedtextview");
            case "image":
            case "imageview":
                return simpleLower.equals("imageview")
                        || simpleLower.equals("appcompatimageview")
                        || simpleLower.equals("shapeableimageview");
            case "switch":
                return simpleLower.equals("switch")
                        || simpleLower.equals("switchcompat")
                        || simpleLower.equals("materialswitch")
                        || simpleLower.equals("switchmaterial");
            case "toggle":
                return simpleLower.equals("togglebutton")
                        || simpleLower.equals("appcompattogglebutton")
                        || simpleLower.equals("switch")
                        || simpleLower.equals("switchcompat")
                        || simpleLower.equals("materialswitch")
                        || simpleLower.equals("switchmaterial")
                        || simpleLower.equals("compoundbutton");
            case "list":
                return simpleLower.equals("listview")
                        || simpleLower.equals("recyclerview")
                        || simpleLower.equals("expandablelistview")
                        || simpleLower.equals("abslistview")
                        || simpleLower.equals("gridview");
            case "scroll":
                return simpleLower.equals("scrollview")
                        || simpleLower.equals("horizontalscrollview")
                        || simpleLower.equals("nestedscrollview")
                        || simpleLower.equals("viewpager")
                        || simpleLower.equals("viewpager2");
            case "tab":
                return simpleLower.equals("tabwidget")
                        || simpleLower.equals("tabview")
                        || simpleLower.equals("tablayout$tabview")
                        || simpleLower.equals("tabhost");
            case "radio":
            case "radiobutton":
                return simpleLower.equals("radiobutton")
                        || simpleLower.equals("appcompatradiobutton")
                        || simpleLower.equals("materialradiobutton");
            case "seekbar":
            case "slider":
                return simpleLower.equals("seekbar")
                        || simpleLower.equals("appcompatseekbar")
                        || simpleLower.equals("slider")
                        || simpleLower.equals("rangeslider");
            case "webview":
                return simpleLower.equals("webview");
            case "dialog":
                return simpleLower.equals("dialog")
                        || simpleLower.equals("alertdialog")
                        || simpleLower.equals("appcompatdialog")
                        || simpleLower.equals("materialalertdialog");
            default:
                return normRole.contains(".")
                        ? cls.toLowerCase(Locale.ROOT).equals(normRole)
                        : simpleLower.equals(normRole);
        }
    }

    public static boolean matchesSelector(UiSelector sel, String className, String text,
                                          String contentDesc, String resourceId,
                                          boolean clickable, boolean enabled) {
        if (sel == null) {
            return false;
        }
        String nCls = nullToEmpty(className);
        String nText = nullToEmpty(text);
        String nDesc = nullToEmpty(contentDesc);
        String nResId = nullToEmpty(resourceId);

        if (sel.text != null && !sel.text.equals(nText)) {
            return false;
        }
        if (sel.textContains != null && !nText.contains(sel.textContains)) {
            return false;
        }
        if (sel.resourceId != null) {
            boolean exact = sel.resourceId.equals(nResId);
            boolean shortMatch = !sel.resourceId.contains(":") && nResId.endsWith(":id/" + sel.resourceId);
            if (!exact && !shortMatch) {
                return false;
            }
        }
        if (sel.contentDesc != null && !sel.contentDesc.equals(nDesc)) {
            return false;
        }
        if (sel.className != null) {
            boolean exact = sel.className.equals(nCls);
            boolean shortMatch = !sel.className.contains(".") && nCls.endsWith("." + sel.className);
            if (!exact && !shortMatch) {
                return false;
            }
        }
        if (sel.role != null && !matchesRole(nCls, sel.role)) {
            return false;
        }
        if (sel.clickable != null && sel.clickable.booleanValue() != clickable) {
            return false;
        }
        if (sel.enabled != null && sel.enabled.booleanValue() != enabled) {
            return false;
        }
        return true;
    }

    /**
     * Re-verifies a cached {@code @eN} ref target against a live accessibility node snapshot.
     * Rejects nodes with empty bounds or drifted identity fields.
     */
    public static boolean matchesCachedRefTarget(CachedRefTarget target, UiNodeSnapshot live) {
        if (target == null || live == null) {
            return false;
        }
        if (live.right <= live.left || live.bottom <= live.top) {
            return false;
        }
        boolean hasIdentity = false;
        if (!target.resourceId.isEmpty()) {
            hasIdentity = true;
            if (!target.resourceId.equals(live.resourceId)) {
                return false;
            }
        }
        if (!target.className.isEmpty()) {
            if (!target.className.equals(live.className)) {
                return false;
            }
        }
        if (!target.packageName.isEmpty()) {
            if (!target.packageName.equals(live.packageName)) {
                return false;
            }
        }
        if (!target.text.isEmpty()) {
            hasIdentity = true;
            if (!target.text.equals(live.text)) {
                return false;
            }
        }
        if (!target.contentDesc.isEmpty()) {
            hasIdentity = true;
            if (!target.contentDesc.equals(live.contentDesc)) {
                return false;
            }
        }
        if (!hasIdentity) {
            return live.clickable == target.clickable
                    && live.scrollable == target.scrollable
                    && live.editable == target.editable;
        }
        return true;
    }

    public static long cachedRefDistanceSq(CachedRefTarget target, UiNodeSnapshot live) {
        long dx = (long) live.centerX() - (long) target.centerX();
        long dy = (long) live.centerY() - (long) target.centerY();
        return dx * dx + dy * dy;
    }

    // ---------- Wave 2 execution helpers (shared with AgentRpcBridge & ShimUnitTests) ----------

    public static boolean isMutatingBatchOp(String op) {
        if (op == null) {
            return false;
        }
        switch (op) {
            case "tap":
            case "swipe":
            case "key":
            case "text":
            case "semantic":
            case "open":
            case "launch":
                return true;
            default:
                return false;
        }
    }

    public static boolean batchContainsMutation(BatchReq req) {
        if (req == null || req.steps == null) {
            return false;
        }
        for (BatchStep step : req.steps) {
            if (step != null && isMutatingBatchOp(step.op)) {
                return true;
            }
        }
        return false;
    }

    /**
     * Acquires {@code lock} using bounded cancellation-aware wait slices.
     * Returns {@code null} when acquired (caller must unlock in {@code finally}),
     * or {@code "timeout"} / {@code "cancelled"} without holding the lock.
     */
    public static String acquireLockWithDeadline(ReentrantLock lock, long deadlineMs,
                                                 LongSupplier nowMs, BooleanSupplier cancelled) {
        if (isCancelledNow(cancelled)) {
            return "cancelled";
        }
        while (true) {
            if (isCancelledNow(cancelled)) {
                return "cancelled";
            }
            long now = nowMs.getAsLong();
            if (deadlineMs > 0L && now >= deadlineMs) {
                return "timeout";
            }
            long sliceMs = (deadlineMs > 0L)
                    ? Math.min(LOCK_WAIT_SLICE_MS, deadlineMs - now)
                    : LOCK_WAIT_SLICE_MS;
            if (sliceMs < 1L) {
                sliceMs = 1L;
            }
            boolean locked;
            try {
                locked = lock.tryLock(sliceMs, TimeUnit.MILLISECONDS);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                return "cancelled";
            }
            if (locked) {
                if (isCancelledNow(cancelled)) {
                    lock.unlock();
                    return "cancelled";
                }
                if (deadlineMs > 0L && nowMs.getAsLong() >= deadlineMs) {
                    lock.unlock();
                    return "timeout";
                }
                return null;
            }
        }
    }

    /**
     * Rejects gestures before dispatch if the caller is cancelled or lacks the full requested duration.
     */
    public static String checkGestureBudget(long remainingMs, int requestedDurationMs,
                                            boolean hasDeadline, boolean cancelled) {
        if (cancelled) {
            return "cancelled";
        }
        if (hasDeadline && (remainingMs <= 0L || remainingMs < requestedDurationMs)) {
            return "timeout";
        }
        return null;
    }

    public static final class FillOutcome {
        public final boolean ok;
        public final boolean dispatched;
        public final String code;
        public final String error;

        public FillOutcome(boolean ok, boolean dispatched, String code, String error) {
            this.ok = ok;
            this.dispatched = dispatched;
            this.code = code;
            this.error = error;
        }
    }

    public interface FillOps {
        void focus() throws Throwable;
        boolean setText(String targetText) throws Throwable;
        String checkFallbackTextMappable(String value);
        String tap();
        String selectAllAndDelete();
        String injectText(String value);
    }

    private static boolean isCancelledNow(BooleanSupplier cancelled) {
        return Thread.currentThread().isInterrupted() || (cancelled != null && cancelled.getAsBoolean());
    }

    /**
     * Executes semantic {@code fill} with strict no-replay semantics:
     * <ul>
     *   <li>Checks {@code supportsSetText} before calling {@code ACTION_SET_TEXT}.</li>
     *   <li>If {@code ACTION_SET_TEXT} throws, returns {@code dispatched=true} without falling back.</li>
     *   <li>Only falls back to tap + key injection when {@code ACTION_SET_TEXT} was unsupported or
     *       returned {@code false} cleanly without throwing.</li>
     * </ul>
     */
    public static FillOutcome executeFill(boolean supportsSetText, boolean focused,
                                          boolean clear, boolean showingHint,
                                          String existingText, String value,
                                          long deadlineMs, LongSupplier nowMs,
                                          BooleanSupplier cancelled,
                                          BooleanSupplier refStillValid,
                                          FillOps ops) {
        String safeExisting = showingHint ? "" : nullToEmpty(existingText);
        String safeValue = nullToEmpty(value);
        String targetText = clear ? safeValue : (safeExisting + safeValue);

        if (isCancelledNow(cancelled)) {
            return new FillOutcome(false, false, "cancelled", "fill cancelled");
        }
        if (deadlineMs > 0L && nowMs.getAsLong() >= deadlineMs) {
            return new FillOutcome(false, false, "timeout", "deadline exceeded before fill");
        }
        if (refStillValid != null && !refStillValid.getAsBoolean()) {
            return new FillOutcome(false, false, "stale_ref", "ref became stale before fill");
        }

        boolean dispatched = false;
        if (supportsSetText) {
            if (!focused) {
                if (isCancelledNow(cancelled)) {
                    return new FillOutcome(false, false, "cancelled", "fill cancelled");
                }
                if (deadlineMs > 0L && nowMs.getAsLong() >= deadlineMs) {
                    return new FillOutcome(false, false, "timeout", "deadline exceeded before focus");
                }
                dispatched = true;
                try {
                    ops.focus();
                } catch (Throwable t) {
                    String msg = t.getMessage();
                    return new FillOutcome(false, true, "rpc_failed",
                            "focus failed before ACTION_SET_TEXT: "
                                    + (msg != null && !msg.isEmpty() ? msg : t.getClass().getSimpleName()));
                }
            }
            if (isCancelledNow(cancelled)) {
                return new FillOutcome(false, dispatched, "cancelled", "fill cancelled");
            }
            if (deadlineMs > 0L && nowMs.getAsLong() >= deadlineMs) {
                return new FillOutcome(false, dispatched, "timeout", "deadline exceeded before ACTION_SET_TEXT");
            }
            if (refStillValid != null && !refStillValid.getAsBoolean()) {
                return new FillOutcome(false, dispatched, "stale_ref", "ref became stale before ACTION_SET_TEXT");
            }
            boolean setOk;
            try {
                setOk = ops.setText(targetText);
            } catch (Throwable t) {
                String msg = t.getMessage();
                return new FillOutcome(false, true, "rpc_failed",
                        "ACTION_SET_TEXT failed ambiguously: "
                                + (msg != null && !msg.isEmpty() ? msg : t.getClass().getSimpleName()));
            }
            if (setOk) {
                return new FillOutcome(true, true, null, null);
            }
            // Clean false return from ACTION_SET_TEXT: no text mutation occurred, safe to fall back.
        }

        if (!clear && safeValue.isEmpty()) {
            return new FillOutcome(true, dispatched, null, null);
        }
        if (!safeValue.isEmpty()) {
            String mapErr = ops.checkFallbackTextMappable(safeValue);
            if (mapErr != null) {
                return new FillOutcome(false, dispatched, "rpc_failed", mapErr);
            }
        }
        if (isCancelledNow(cancelled)) {
            return new FillOutcome(false, dispatched, "cancelled", "fill cancelled");
        }
        if (deadlineMs > 0L && nowMs.getAsLong() >= deadlineMs) {
            return new FillOutcome(false, dispatched, "timeout", "deadline exceeded before fill fallback");
        }
        if (refStillValid != null && !refStillValid.getAsBoolean()) {
            return new FillOutcome(false, dispatched, "stale_ref", "ref became stale before fill fallback");
        }
        dispatched = true;
        String tapErr = ops.tap();
        if (tapErr != null) {
            return new FillOutcome(false, true, "rpc_failed", tapErr);
        }
        if (clear) {
            if (isCancelledNow(cancelled)) {
                return new FillOutcome(false, true, "cancelled", "fill cancelled after tap");
            }
            if (deadlineMs > 0L && nowMs.getAsLong() >= deadlineMs) {
                return new FillOutcome(false, true, "timeout", "deadline exceeded after tap before clear");
            }
            String clearErr = ops.selectAllAndDelete();
            if (clearErr != null) {
                return new FillOutcome(false, true, "rpc_failed", clearErr);
            }
        }
        if (!safeValue.isEmpty()) {
            if (isCancelledNow(cancelled)) {
                return new FillOutcome(false, true, "cancelled", "fill cancelled before text injection");
            }
            if (deadlineMs > 0L && nowMs.getAsLong() >= deadlineMs) {
                return new FillOutcome(false, true, "timeout", "deadline exceeded before text injection");
            }
            String txtErr = ops.injectText(safeValue);
            if (txtErr != null) {
                return new FillOutcome(false, true, "rpc_failed", txtErr);
            }
        }
        return new FillOutcome(true, true, null, null);
    }

    public static final int WAIT_FLAG_EVENT = 1;
    public static final int WAIT_FLAG_WINDOW_STATE = 2;
    public static final int WAIT_FLAG_VISUAL_EVENT = 4;

    public static final class WaitLoopResult {
        public final boolean ok;
        public final String code;
        public final String error;
        public final String reason;
        public final long elapsedMs;

        public WaitLoopResult(boolean ok, String code, String error, String reason, long elapsedMs) {
            this.ok = ok;
            this.code = code;
            this.error = error;
            this.reason = reason;
            this.elapsedMs = elapsedMs;
        }
    }

    public static final class WaitCheckResult {
        public final boolean matched;
        public final String errorCode;
        public final String error;

        public WaitCheckResult(boolean matched, String errorCode, String error) {
            this.matched = matched;
            this.errorCode = errorCode;
            this.error = error;
        }

        public static WaitCheckResult ok(boolean matched) {
            return new WaitCheckResult(matched, null, null);
        }

        public static WaitCheckResult fail(String code, String error) {
            return new WaitCheckResult(false, code, error);
        }
    }

    public interface WaitForDriver {
        WaitCheckResult checkSelector();
        WaitCheckResult checkActivity();
        int awaitSlice(long sliceMs) throws InterruptedException;
        void cleanup();
    }

    /**
     * Event-driven {@code wait for} loop that caps idle sleeps to {@link #WAIT_CANCEL_POLL_SLICE_MS}
     * solely to poll {@code cancelled} without re-traversing UI trees or polling activities on idle wakeups.
     * Never reports {@code ok=true} once {@code now >= deadlineMs}.
     */
    public static WaitLoopResult runWaitForLoop(boolean hasSelector, boolean hasActivity,
                                                long startMs, long deadlineMs,
                                                LongSupplier nowMs, BooleanSupplier cancelled,
                                                WaitForDriver driver) {
        try {
            boolean selectorOk = !hasSelector;
            boolean activityOk = !hasActivity;
            boolean needSelectorCheck = hasSelector;
            boolean needActivityCheck = hasActivity;
            while (true) {
                if (isCancelledNow(cancelled)) {
                    return new WaitLoopResult(false, "cancelled", "wait cancelled", null,
                            Math.max(0L, nowMs.getAsLong() - startMs));
                }
                if (nowMs.getAsLong() >= deadlineMs) {
                    String detail = hasActivity
                            ? "timed out waiting for activity/selector condition"
                            : "timed out waiting for selector condition";
                    return new WaitLoopResult(false, "timeout", detail, null,
                            Math.max(0L, nowMs.getAsLong() - startMs));
                }
                if (needSelectorCheck) {
                    WaitCheckResult sr = driver.checkSelector();
                    if (sr.errorCode != null) {
                        return new WaitLoopResult(false, sr.errorCode, sr.error, null,
                                Math.max(0L, nowMs.getAsLong() - startMs));
                    }
                    selectorOk = sr.matched;
                    needSelectorCheck = false;
                }
                if (isCancelledNow(cancelled)) {
                    return new WaitLoopResult(false, "cancelled", "wait cancelled", null,
                            Math.max(0L, nowMs.getAsLong() - startMs));
                }
                if (nowMs.getAsLong() >= deadlineMs) {
                    return new WaitLoopResult(false, "timeout", "wait deadline expired", null,
                            Math.max(0L, nowMs.getAsLong() - startMs));
                }
                if (needActivityCheck) {
                    WaitCheckResult ar = driver.checkActivity();
                    if (ar.errorCode != null) {
                        return new WaitLoopResult(false, ar.errorCode, ar.error, null,
                                Math.max(0L, nowMs.getAsLong() - startMs));
                    }
                    activityOk = ar.matched;
                    needActivityCheck = false;
                }
                long now = nowMs.getAsLong();
                if (isCancelledNow(cancelled)) {
                    return new WaitLoopResult(false, "cancelled", "wait cancelled", null,
                            Math.max(0L, now - startMs));
                }
                if (now >= deadlineMs) {
                    String detail = hasActivity
                            ? "timed out waiting for activity/selector condition"
                            : "timed out waiting for selector condition";
                    return new WaitLoopResult(false, "timeout", detail, null,
                            Math.max(0L, now - startMs));
                }
                if (selectorOk && activityOk) {
                    return new WaitLoopResult(true, null, null, null,
                            Math.max(0L, now - startMs));
                }
                long remMs = deadlineMs - now;
                long sliceMs = Math.min(remMs, WAIT_CANCEL_POLL_SLICE_MS);
                int flags;
                try {
                    flags = driver.awaitSlice(sliceMs);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    return new WaitLoopResult(false, "cancelled", "wait cancelled", null,
                            Math.max(0L, nowMs.getAsLong() - startMs));
                }
                if ((flags & WAIT_FLAG_EVENT) != 0 && hasSelector) {
                    needSelectorCheck = true;
                }
                if ((flags & WAIT_FLAG_WINDOW_STATE) != 0 && hasActivity) {
                    needActivityCheck = true;
                }
            }
        } finally {
            driver.cleanup();
        }
    }

    public interface WaitChangeDriver {
        boolean uiChanged();
        boolean hasVisualBaseline();
        boolean visualChanged();
        int awaitSlice(long sliceMs) throws InterruptedException;
        void cleanup();
    }

    /**
     * Event-driven {@code wait change} loop. Never runs UI tree hashing on idle cancel-poll wakeups,
     * checks visual changes on window/content events (or bounded fallback interval before deadline),
     * and never captures or reports success once {@code now >= deadlineMs}.
     */
    public static WaitLoopResult runWaitChangeLoop(long startMs, long deadlineMs,
                                                   long visualPollIntervalMs,
                                                   LongSupplier nowMs, BooleanSupplier cancelled,
                                                   WaitChangeDriver driver) {
        try {
            long lastVisualCheckMs = nowMs.getAsLong();
            while (true) {
                if (isCancelledNow(cancelled)) {
                    return new WaitLoopResult(false, "cancelled", "wait cancelled", null,
                            Math.max(0L, nowMs.getAsLong() - startMs));
                }
                long nowBefore = nowMs.getAsLong();
                if (nowBefore >= deadlineMs) {
                    return new WaitLoopResult(false, "timeout", "timed out waiting for UI or visual change", null,
                            Math.max(0L, nowBefore - startMs));
                }
                long remMs = deadlineMs - nowBefore;
                long sliceMs = Math.min(remMs, WAIT_CANCEL_POLL_SLICE_MS);
                if (driver.hasVisualBaseline()) {
                    long sinceVisual = Math.max(0L, nowBefore - lastVisualCheckMs);
                    long untilVisual = Math.max(1L, visualPollIntervalMs - sinceVisual);
                    sliceMs = Math.min(sliceMs, untilVisual);
                }
                int flags;
                try {
                    flags = driver.awaitSlice(sliceMs);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    return new WaitLoopResult(false, "cancelled", "wait cancelled", null,
                            Math.max(0L, nowMs.getAsLong() - startMs));
                }
                if (isCancelledNow(cancelled)) {
                    return new WaitLoopResult(false, "cancelled", "wait cancelled", null,
                            Math.max(0L, nowMs.getAsLong() - startMs));
                }
                if (nowMs.getAsLong() >= deadlineMs) {
                    return new WaitLoopResult(false, "timeout", "timed out waiting for UI or visual change", null,
                            Math.max(0L, nowMs.getAsLong() - startMs));
                }
                if ((flags & WAIT_FLAG_EVENT) != 0) {
                    boolean changed = driver.uiChanged();
                    long afterUi = nowMs.getAsLong();
                    if (isCancelledNow(cancelled)) {
                        return new WaitLoopResult(false, "cancelled", "wait cancelled", null,
                                Math.max(0L, afterUi - startMs));
                    }
                    if (afterUi >= deadlineMs) {
                        return new WaitLoopResult(false, "timeout", "timed out waiting for UI or visual change", null,
                                Math.max(0L, afterUi - startMs));
                    }
                    if (changed) {
                        return new WaitLoopResult(true, null, null, "ui_tree",
                                Math.max(0L, afterUi - startMs));
                    }
                }
                long nowVisual = nowMs.getAsLong();
                boolean visualEvent = (flags & WAIT_FLAG_VISUAL_EVENT) != 0;
                boolean fallbackDue = (nowVisual - lastVisualCheckMs) >= visualPollIntervalMs;
                if (driver.hasVisualBaseline() && nowVisual < deadlineMs && !isCancelledNow(cancelled)
                        && (visualEvent || fallbackDue)) {
                    boolean changed = driver.visualChanged();
                    long afterVisual = nowMs.getAsLong();
                    lastVisualCheckMs = afterVisual;
                    if (isCancelledNow(cancelled)) {
                        return new WaitLoopResult(false, "cancelled", "wait cancelled", null,
                                Math.max(0L, afterVisual - startMs));
                    }
                    if (afterVisual >= deadlineMs) {
                        return new WaitLoopResult(false, "timeout", "timed out waiting for UI or visual change", null,
                                Math.max(0L, afterVisual - startMs));
                    }
                    if (changed) {
                        return new WaitLoopResult(true, null, null, "visual",
                                Math.max(0L, afterVisual - startMs));
                    }
                }
            }
        } finally {
            driver.cleanup();
        }
    }

    public interface TextInputOps {
        boolean hasMappableEvents(String text);
        String injectPreparedEvents();
    }

    public static final class ActionOutcome {
        public final boolean ok;
        public final boolean dispatched;
        public final String code;
        public final String error;

        public ActionOutcome(boolean ok, boolean dispatched, String code, String error) {
            this.ok = ok;
            this.dispatched = dispatched;
            this.code = code;
            this.error = error;
        }
    }

    /**
     * Validates non-empty mappable key events before flipping {@code dispatched} to {@code true}.
     */
    public static ActionOutcome executeTextInput(String text, long deadlineMs, LongSupplier nowMs,
                                                 BooleanSupplier cancelled, TextInputOps ops) {
        if (text == null || text.isEmpty()) {
            return new ActionOutcome(false, false, "invalid_config", "text must not be empty");
        }
        if (isCancelledNow(cancelled)) {
            return new ActionOutcome(false, false, "cancelled", "text cancelled");
        }
        if (deadlineMs > 0L && nowMs.getAsLong() >= deadlineMs) {
            return new ActionOutcome(false, false, "timeout", "timeout");
        }
        if (!ops.hasMappableEvents(text)) {
            return new ActionOutcome(false, false, "rpc_failed", "unmappable character in text");
        }
        if (isCancelledNow(cancelled)) {
            return new ActionOutcome(false, false, "cancelled", "text cancelled");
        }
        if (deadlineMs > 0L && nowMs.getAsLong() >= deadlineMs) {
            return new ActionOutcome(false, false, "timeout", "timeout");
        }
        String err = ops.injectPreparedEvents();
        if (err != null) {
            return new ActionOutcome(false, true, "rpc_failed", err);
        }
        return new ActionOutcome(true, true, null, null);
    }

    public interface LaunchAppOps {
        boolean resolveLaunchIntent(String pkg);
        boolean forceStop(String pkg);
        String startActivity(String pkg);
    }

    /**
     * Resolves the launch intent before flipping {@code dispatched} to {@code true}, ensuring
     * nonexistent or non-launchable packages always report {@code dispatched=false}.
     */
    public static ActionOutcome executeLaunchApp(String pkg, boolean forceStop, long deadlineMs,
                                                 LongSupplier nowMs, BooleanSupplier cancelled,
                                                 LaunchAppOps ops) {
        if (isCancelledNow(cancelled)) {
            return new ActionOutcome(false, false, "cancelled", "launch cancelled");
        }
        if (deadlineMs > 0L && nowMs.getAsLong() >= deadlineMs) {
            return new ActionOutcome(false, false, "timeout", "batch deadline exceeded before launch");
        }
        if (!ops.resolveLaunchIntent(pkg)) {
            return new ActionOutcome(false, false, "not_found", "app not found or not launchable: " + pkg);
        }
        if (isCancelledNow(cancelled)) {
            return new ActionOutcome(false, false, "cancelled", "launch cancelled");
        }
        if (deadlineMs > 0L && nowMs.getAsLong() >= deadlineMs) {
            return new ActionOutcome(false, false, "timeout", "batch deadline exceeded before launch");
        }
        boolean dispatched = false;
        if (forceStop) {
            dispatched = true;
            if (!ops.forceStop(pkg)) {
                return new ActionOutcome(false, true, "rpc_failed", "force-stop failed for " + pkg);
            }
            if (isCancelledNow(cancelled)) {
                return new ActionOutcome(false, true, "cancelled", "launch cancelled after force-stop");
            }
            if (deadlineMs > 0L && nowMs.getAsLong() >= deadlineMs) {
                return new ActionOutcome(false, true, "timeout", "batch deadline exceeded after force-stop");
            }
        }
        dispatched = true;
        String err = ops.startActivity(pkg);
        if (err != null) {
            return new ActionOutcome(false, dispatched, "rpc_failed", err);
        }
        return new ActionOutcome(true, dispatched, null, null);
    }

    public interface ErrorDiagnosticOps {
        void captureUi();
        void captureShot();
    }

    /**
     * Returns {@code true} when post-error diagnostic capture is enabled and neither cancelled
     * nor at/past the batch deadline.
     */
    public static boolean shouldCaptureOnError(boolean captureOnError, long deadlineMs,
                                               LongSupplier nowMs, BooleanSupplier cancelled) {
        if (!captureOnError || isCancelledNow(cancelled)) {
            return false;
        }
        return !(deadlineMs > 0L && nowMs.getAsLong() >= deadlineMs);
    }

    /**
     * Runs best-effort post-error diagnostic captures (UI tree, then screenshot), skipping any
     * capture once cancelled or at/past the batch deadline.
     */
    public static void runCaptureOnError(boolean captureOnError, long deadlineMs,
                                         LongSupplier nowMs, BooleanSupplier cancelled,
                                         ErrorDiagnosticOps ops) {
        if (!shouldCaptureOnError(captureOnError, deadlineMs, nowMs, cancelled)) {
            return;
        }
        ops.captureUi();
        if (!shouldCaptureOnError(captureOnError, deadlineMs, nowMs, cancelled)) {
            return;
        }
        ops.captureShot();
    }

    /**
     * Tracks incremental UTF-8 byte budget while assembling batch responses so the HYD1 frame limit
     * is never exceeded after mutations have executed.
     */
    public static final class BatchResponseBudget {
        private final int maxBytes;
        private int usedBytes;

        public BatchResponseBudget(int maxBytes) {
            if (maxBytes < 1) {
                throw new IllegalArgumentException("maxBytes must be >= 1");
            }
            this.maxBytes = maxBytes;
        }

        public int remaining() {
            return Math.max(0, maxBytes - usedBytes);
        }

        public int used() {
            return usedBytes;
        }

        public boolean tryReserve(int bytes) {
            if (bytes < 0 || bytes > maxBytes - usedBytes) {
                return false;
            }
            usedBytes += bytes;
            return true;
        }

        public boolean tryAppendUtf8(StringBuilder sb, String fragment) {
            int len = fragment.getBytes(StandardCharsets.UTF_8).length;
            if (!tryReserve(len)) {
                return false;
            }
            sb.append(fragment);
            return true;
        }
    }

    /**
     * Streaming 64-bit FNV-1a hasher used for UI tree structural and visual change fingerprints.
     */
    public static final class Fnv1a64 {
        private static final long OFFSET_BASIS = 0xcbf29ce484222325L;
        private static final long PRIME = 0x100000001b3L;
        private long hash = OFFSET_BASIS;

        public void updateByte(int b) {
            hash ^= (b & 0xFFL);
            hash *= PRIME;
        }

        public void updateInt(int v) {
            updateByte(v);
            updateByte(v >>> 8);
            updateByte(v >>> 16);
            updateByte(v >>> 24);
        }

        public void updateBool(boolean b) {
            updateByte(b ? 1 : 0);
        }

        public void updateString(String s) {
            if (s == null) {
                updateInt(-1);
                return;
            }
            updateInt(s.length());
            for (int i = 0; i < s.length(); i++) {
                char c = s.charAt(i);
                updateByte(c & 0xFF);
                updateByte((c >>> 8) & 0xFF);
            }
        }

        public void updateBytes(byte[] bytes, int off, int len) {
            updateInt(len);
            for (int i = 0; i < len; i++) {
                updateByte(bytes[off + i]);
            }
        }

        public long digest() {
            return hash;
        }
    }

    public static final class WaitReq {
        public final String mode;
        public final int displayId;
        public final int timeoutMs;
        public final int quietMs;
        public final String condition;
        public final String activity;
        public final UiSelector selector;

        WaitReq(String mode, int displayId, int timeoutMs, int quietMs,
                String condition, String activity, UiSelector selector) {
            this.mode = mode;
            this.displayId = displayId;
            this.timeoutMs = timeoutMs;
            this.quietMs = quietMs;
            this.condition = condition;
            this.activity = activity;
            this.selector = selector;
        }
    }

    public static WaitReq parseWaitReq(byte[] body) {
        return parseWaitMap(parseJsonObject(body, false), 0);
    }

    private static WaitReq parseWaitMap(Map<String, Object> obj, int defaultDisplayId) {
        for (String key : obj.keySet()) {
            switch (key) {
                case "mode":
                case "display_id":
                case "timeout_ms":
                case "quiet_ms":
                case "condition":
                case "activity":
                case "selector":
                    break;
                default:
                    throw new IllegalArgumentException("unknown wait field: " + key);
            }
        }
        String mode = getRequiredString(obj, "mode");
        if (!"for".equals(mode) && !"idle".equals(mode) && !"change".equals(mode)) {
            throw new IllegalArgumentException("unsupported wait mode: " + mode);
        }
        int displayId = getOptionalInt(obj, "display_id", defaultDisplayId);
        if (displayId < 0) {
            throw new IllegalArgumentException("display_id must be >= 0");
        }
        int timeoutMs = getOptionalInt(obj, "timeout_ms", DEFAULT_WAIT_TIMEOUT_MS);
        if (timeoutMs < 1 || timeoutMs > MAX_WAIT_TIMEOUT_MS) {
            throw new IllegalArgumentException("timeout_ms must be in 1.." + MAX_WAIT_TIMEOUT_MS);
        }
        int quietMs = getOptionalInt(obj, "quiet_ms", DEFAULT_WAIT_QUIET_MS);
        if (quietMs < MIN_WAIT_QUIET_MS || quietMs > MAX_WAIT_QUIET_MS) {
            throw new IllegalArgumentException("quiet_ms must be in " + MIN_WAIT_QUIET_MS + ".." + MAX_WAIT_QUIET_MS);
        }
        String condition = getOptionalString(obj, "condition", "present");
        if (!"present".equals(condition) && !"gone".equals(condition)
                && !"enabled".equals(condition) && !"focused".equals(condition)) {
            throw new IllegalArgumentException("unsupported wait condition: " + condition);
        }
        String activity = getOptionalNullableString(obj, "activity", "activity");
        if (activity != null) {
            if (activity.getBytes(StandardCharsets.UTF_8).length > MAX_ACTIVITY_CHARS) {
                throw new IllegalArgumentException("activity exceeds " + MAX_ACTIVITY_CHARS + " bytes");
            }
            if (hasControlChar(activity)) {
                throw new IllegalArgumentException("activity must not contain control characters");
            }
            if (activity.isEmpty()) {
                activity = null;
            }
        }
        UiSelector selector = parseOptionalSelectorField(obj, "selector", true);
        if ("for".equals(mode) && selector == null && activity == null) {
            throw new IllegalArgumentException("wait mode 'for' requires selector or non-empty activity");
        }
        return new WaitReq(mode, displayId, timeoutMs, quietMs, condition, activity, selector);
    }

    public static final class SemanticActionReq {
        public final String action;
        public final int displayId;
        public final UiSelector selector;
        public final String value;
        public final boolean clear;
        public final int maxScrolls;
        public final String direction;
        public final int durationMs;

        SemanticActionReq(String action, int displayId, UiSelector selector, String value,
                          boolean clear, int maxScrolls, String direction, int durationMs) {
            this.action = action;
            this.displayId = displayId;
            this.selector = selector;
            this.value = value;
            this.clear = clear;
            this.maxScrolls = maxScrolls;
            this.direction = direction;
            this.durationMs = durationMs;
        }
    }

    public static SemanticActionReq parseSemanticActionReq(byte[] body) {
        return parseSemanticActionMap(parseJsonObject(body, false), 0);
    }

    private static SemanticActionReq parseSemanticActionMap(Map<String, Object> obj, int defaultDisplayId) {
        for (String key : obj.keySet()) {
            switch (key) {
                case "action":
                case "display_id":
                case "selector":
                case "value":
                case "clear":
                case "max_scrolls":
                case "direction":
                case "duration_ms":
                    break;
                default:
                    throw new IllegalArgumentException("unknown semantic action field: " + key);
            }
        }
        String action = getRequiredString(obj, "action");
        if (!"tap".equals(action) && !"long_press".equals(action)
                && !"fill".equals(action) && !"scroll_to".equals(action)) {
            throw new IllegalArgumentException("unsupported semantic action: " + action);
        }
        int displayId = getOptionalInt(obj, "display_id", defaultDisplayId);
        if (displayId < 0) {
            throw new IllegalArgumentException("display_id must be >= 0");
        }
        UiSelector selector = parseOptionalSelectorField(obj, "selector", true);
        if (selector == null) {
            throw new IllegalArgumentException("missing required object field: selector");
        }
        String value;
        if ("fill".equals(action)) {
            value = getRequiredString(obj, "value");
            if (value.length() > MAX_RPC_TEXT_CHARS) {
                throw new IllegalArgumentException("value length must be in 0.." + MAX_RPC_TEXT_CHARS);
            }
            if (value.indexOf('\0') >= 0) {
                throw new IllegalArgumentException("value must not contain NUL bytes");
            }
        } else {
            value = getOptionalNullableString(obj, "value", "value");
            if (value != null) {
                if (value.length() > MAX_RPC_TEXT_CHARS) {
                    throw new IllegalArgumentException("value length must be in 0.." + MAX_RPC_TEXT_CHARS);
                }
                if (value.indexOf('\0') >= 0) {
                    throw new IllegalArgumentException("value must not contain NUL bytes");
                }
            } else {
                value = "";
            }
        }
        boolean clear = getOptionalBool(obj, "clear", true);
        int maxScrolls = getOptionalInt(obj, "max_scrolls", DEFAULT_SEMANTIC_SCROLLS);
        if (maxScrolls < 1 || maxScrolls > MAX_SEMANTIC_SCROLLS) {
            throw new IllegalArgumentException("max_scrolls must be in 1.." + MAX_SEMANTIC_SCROLLS);
        }
        String direction = getOptionalString(obj, "direction", "down");
        if (!"down".equals(direction) && !"up".equals(direction)
                && !"left".equals(direction) && !"right".equals(direction)) {
            throw new IllegalArgumentException("unsupported scroll direction: " + direction);
        }
        int durationMs = getOptionalInt(obj, "duration_ms", DEFAULT_LONG_PRESS_MS);
        if (durationMs < MIN_LONG_PRESS_MS || durationMs > MAX_LONG_PRESS_MS) {
            throw new IllegalArgumentException("duration_ms must be in " + MIN_LONG_PRESS_MS + ".." + MAX_LONG_PRESS_MS);
        }
        return new SemanticActionReq(action, displayId, selector, value, clear, maxScrolls, direction, durationMs);
    }

    private static UiSelector parseOptionalSelectorField(Map<String, Object> obj, String key,
                                                         boolean requirePredicate) {
        if (!obj.containsKey(key) || obj.get(key) == null) {
            return null;
        }
        Object raw = obj.get(key);
        if (!(raw instanceof Map<?, ?>)) {
            throw new IllegalArgumentException("field " + key + " must be a JSON object");
        }
        return parseUiSelectorMap(asStringObjectMap((Map<?, ?>) raw, key), requirePredicate);
    }

    private static Map<String, Object> asStringObjectMap(Map<?, ?> raw, String label) {
        Map<String, Object> out = new LinkedHashMap<>();
        for (Map.Entry<?, ?> e : raw.entrySet()) {
            if (!(e.getKey() instanceof String)) {
                throw new IllegalArgumentException("non-string key in " + label);
            }
            out.put((String) e.getKey(), e.getValue());
        }
        return out;
    }

    /**
     * Resolves a human-readable Android key name (case-insensitive) to its {@code KeyEvent.KEYCODE_*} value.
     */
    public static int resolveKeyName(String keyName) {
        if (keyName == null || keyName.isEmpty()) {
            throw new IllegalArgumentException("key name must not be empty");
        }
        String norm = keyName.toLowerCase(Locale.ROOT);
        if (norm.startsWith("keycode_") && norm.length() > 8) {
            norm = norm.substring(8);
        }
        if (norm.length() == 1) {
            char c = norm.charAt(0);
            if (c >= '0' && c <= '9') {
                return 7 + (c - '0');
            }
            if (c >= 'a' && c <= 'z') {
                return 29 + (c - 'a');
            }
        }
        switch (norm) {
            case "home": return 3;
            case "back": return 4;
            case "call": return 5;
            case "endcall": return 6;
            case "up":
            case "dpad_up": return 19;
            case "down":
            case "dpad_down": return 20;
            case "left":
            case "dpad_left": return 21;
            case "right":
            case "dpad_right": return 22;
            case "center":
            case "dpad_center": return 23;
            case "volume_up":
            case "vol_up": return 24;
            case "volume_down":
            case "vol_down": return 25;
            case "power": return 26;
            case "camera": return 27;
            case "clear": return 28;
            case "tab": return 61;
            case "space": return 62;
            case "enter":
            case "return": return 66;
            case "del":
            case "delete":
            case "backspace": return 67;
            case "menu": return 82;
            case "search": return 84;
            case "play_pause":
            case "media_play_pause": return 85;
            case "media_next": return 87;
            case "media_prev":
            case "media_previous": return 88;
            case "page_up": return 92;
            case "page_down": return 93;
            case "escape":
            case "esc": return 111;
            case "forward_del": return 112;
            case "move_home": return 122;
            case "move_end": return 123;
            case "mute":
            case "volume_mute": return 164;
            case "app_switch":
            case "recent":
            case "recents":
            case "overview": return 187;
            case "sleep": return 223;
            case "wake":
            case "wakeup": return 224;
            case "cut": return 277;
            case "copy": return 278;
            case "paste": return 279;
            default:
                throw new IllegalArgumentException("unknown key name: " + keyName);
        }
    }

    /**
     * Pure activity matcher accepting full component ({@code pkg/pkg.Activity}), short component
     * ({@code pkg/.Activity}), short class suffix ({@code .Activity}), or package substring.
     */
    public static boolean matchesActivity(String fgFull, String fgShort,
                                          String lastWinPkg, String lastWinCls,
                                          String expected) {
        if (expected == null || expected.isEmpty()) {
            return true;
        }
        if (fgFull != null && !fgFull.isEmpty()) {
            if (fgFull.equals(expected) || fgFull.contains(expected)) {
                return true;
            }
            if (fgShort != null && !fgShort.isEmpty()
                    && (fgShort.equals(expected) || fgShort.contains(expected))) {
                return true;
            }
            return false;
        }
        String pkg = nullToEmpty(lastWinPkg);
        String cls = nullToEmpty(lastWinCls);
        if (pkg.isEmpty() && cls.isEmpty()) {
            return false;
        }
        String eventFull = (!pkg.isEmpty() && !cls.isEmpty()) ? (pkg + "/" + cls) : pkg;
        if (!eventFull.isEmpty() && (eventFull.equals(expected) || eventFull.contains(expected))) {
            return true;
        }
        if (!pkg.isEmpty() && cls.startsWith(pkg + ".")) {
            String eventShort = pkg + "/" + cls.substring(pkg.length());
            if (eventShort.equals(expected) || eventShort.contains(expected)) {
                return true;
            }
        }
        return false;
    }

    public static final class BatchStep {
        public final int stepIndex;
        public final String op;
        public final int displayId;
        public final InputReq inputReq;
        public final SemanticActionReq semanticReq;
        public final OpenUrlReq openUrlReq;
        public final LaunchAppReq launchAppReq;
        public final WaitReq waitReq;
        public final UiTreeReq uiTreeReq;
        public final SnapshotReq snapshotReq;

        BatchStep(int stepIndex, String op, int displayId,
                  InputReq inputReq, SemanticActionReq semanticReq,
                  OpenUrlReq openUrlReq, LaunchAppReq launchAppReq,
                  WaitReq waitReq, UiTreeReq uiTreeReq, SnapshotReq snapshotReq) {
            this.stepIndex = stepIndex;
            this.op = op;
            this.displayId = displayId;
            this.inputReq = inputReq;
            this.semanticReq = semanticReq;
            this.openUrlReq = openUrlReq;
            this.launchAppReq = launchAppReq;
            this.waitReq = waitReq;
            this.uiTreeReq = uiTreeReq;
            this.snapshotReq = snapshotReq;
        }
    }

    public static final class BatchReq {
        public final int displayId;
        public final int timeoutMs;
        public final boolean captureOnError;
        public final List<BatchStep> steps;

        BatchReq(int displayId, int timeoutMs, boolean captureOnError, List<BatchStep> steps) {
            this.displayId = displayId;
            this.timeoutMs = timeoutMs;
            this.captureOnError = captureOnError;
            this.steps = steps;
        }
    }

    public static BatchReq parseBatchReq(byte[] body) {
        Map<String, Object> obj = parseJsonObject(body, false, MAX_BATCH_JSON_BYTES);
        for (String key : obj.keySet()) {
            switch (key) {
                case "display_id":
                case "timeout_ms":
                case "capture_on_error":
                case "steps":
                    break;
                default:
                    throw new IllegalArgumentException("unknown batch field: " + key);
            }
        }
        int displayId = getOptionalInt(obj, "display_id", 0);
        if (displayId < 0) {
            throw new IllegalArgumentException("display_id must be >= 0");
        }
        int timeoutMs = getOptionalInt(obj, "timeout_ms", DEFAULT_BATCH_TIMEOUT_MS);
        if (timeoutMs < 1 || timeoutMs > MAX_BATCH_TIMEOUT_MS) {
            throw new IllegalArgumentException("timeout_ms must be in 1.." + MAX_BATCH_TIMEOUT_MS);
        }
        boolean captureOnError = getOptionalBool(obj, "capture_on_error", false);
        if (!obj.containsKey("steps") || !(obj.get("steps") instanceof List<?>)) {
            throw new IllegalArgumentException("missing required array field: steps");
        }
        List<?> rawSteps = (List<?>) obj.get("steps");
        if (rawSteps.isEmpty() || rawSteps.size() > MAX_BATCH_STEPS) {
            throw new IllegalArgumentException("steps length must be in 1.." + MAX_BATCH_STEPS);
        }
        List<BatchStep> steps = new ArrayList<>(rawSteps.size());
        for (int i = 0; i < rawSteps.size(); i++) {
            Object rawStep = rawSteps.get(i);
            if (!(rawStep instanceof Map<?, ?>)) {
                throw new IllegalArgumentException("step " + i + ": must be a JSON object");
            }
            Map<String, Object> stepMap = asStringObjectMap((Map<?, ?>) rawStep, "step " + i);
            try {
                steps.add(parseBatchStep(i, stepMap, displayId));
            } catch (IllegalArgumentException e) {
                throw new IllegalArgumentException("step " + i + ": " + e.getMessage(), e);
            }
        }
        return new BatchReq(displayId, timeoutMs, captureOnError, steps);
    }

    private static void requireAllowedKeys(Map<String, Object> obj, String label, String... allowed) {
        for (String key : obj.keySet()) {
            boolean ok = false;
            for (String a : allowed) {
                if (a.equals(key)) {
                    ok = true;
                    break;
                }
            }
            if (!ok) {
                throw new IllegalArgumentException("unknown " + label + " field: " + key);
            }
        }
    }

    private static BatchStep parseBatchStep(int idx, Map<String, Object> stepMap, int defaultDisplayId) {
        String op = getRequiredString(stepMap, "op");
        Map<String, Object> payload = new LinkedHashMap<>(stepMap);
        payload.remove("op");
        switch (op) {
            case "tap": {
                requireAllowedKeys(payload, "tap", "display_id", "x", "y");
                InputReq in = parseInputMap(payload, "tap", defaultDisplayId);
                return new BatchStep(idx, op, in.displayId, in, null, null, null, null, null, null);
            }
            case "swipe": {
                requireAllowedKeys(payload, "swipe", "display_id", "x1", "y1", "x2", "y2", "duration_ms");
                InputReq in = parseInputMap(payload, "swipe", defaultDisplayId);
                return new BatchStep(idx, op, in.displayId, in, null, null, null, null, null, null);
            }
            case "key": {
                requireAllowedKeys(payload, "key", "display_id", "keycode", "key");
                boolean hasCode = payload.containsKey("keycode") && payload.get("keycode") != null;
                boolean hasName = payload.containsKey("key") && payload.get("key") != null;
                if (hasCode == hasName) {
                    throw new IllegalArgumentException("key step requires exactly one of keycode or key");
                }
                int displayId = getOptionalInt(payload, "display_id", defaultDisplayId);
                if (displayId < 0) {
                    throw new IllegalArgumentException("display_id must be >= 0");
                }
                int keycode;
                if (hasCode) {
                    keycode = getRequiredInt(payload, "keycode");
                    if (keycode < 0) {
                        throw new IllegalArgumentException("keycode must be >= 0");
                    }
                } else {
                    keycode = resolveKeyName(getRequiredString(payload, "key"));
                }
                InputReq in = new InputReq("key", displayId, 0, 0, 0, 0, 0, 0, 0, keycode, "");
                return new BatchStep(idx, op, displayId, in, null, null, null, null, null, null);
            }
            case "text": {
                requireAllowedKeys(payload, "text", "display_id", "text");
                InputReq in = parseInputMap(payload, "text", defaultDisplayId);
                return new BatchStep(idx, op, in.displayId, in, null, null, null, null, null, null);
            }
            case "semantic": {
                SemanticActionReq sem = parseSemanticActionMap(payload, defaultDisplayId);
                return new BatchStep(idx, op, sem.displayId, null, sem, null, null, null, null, null);
            }
            case "open": {
                requireAllowedKeys(payload, "open", "display_id", "url");
                OpenUrlReq open = parseOpenUrlMap(payload, defaultDisplayId);
                return new BatchStep(idx, op, open.displayId, null, null, open, null, null, null, null);
            }
            case "launch": {
                requireAllowedKeys(payload, "launch", "display_id", "package", "force_stop");
                LaunchAppReq launch = parseLaunchAppMap(payload, defaultDisplayId);
                return new BatchStep(idx, op, launch.displayId, null, null, null, launch, null, null, null);
            }
            case "wait": {
                WaitReq wait = parseWaitMap(payload, defaultDisplayId);
                return new BatchStep(idx, op, wait.displayId, null, null, null, null, wait, null, null);
            }
            case "ui": {
                requireAllowedKeys(payload, "ui", "display_id", "compact", "max_depth", "max_nodes", "include_invisible");
                UiTreeReq ui = parseUiTreeMap(payload, defaultDisplayId);
                return new BatchStep(idx, op, ui.displayId, null, null, null, null, null, ui, null);
            }
            case "shot": {
                requireAllowedKeys(payload, "shot", "display_id", "format", "quality", "max_size", "crop");
                SnapshotReq snap = parseSnapshotMap(payload, defaultDisplayId);
                return new BatchStep(idx, op, snap.displayId, null, null, null, null, null, null, snap);
            }
            default:
                throw new IllegalArgumentException("unsupported op: " + op);
        }
    }

    // ---------- Wave 3: Observability RPCs (LOGCAT = 19, APP_STATE = 20) ----------

    private static final String LOGCAT_FORBIDDEN_TAG_CHARS = ":*/\\'\"`$|;&<>(){}";
    private static final Pattern URL_QUERY_PATTERN =
            Pattern.compile("([A-Za-z][A-Za-z0-9+.-]*://[^\\s?#\"'<>]+)\\?[^\\s#\"'<>)]*");
    private static final Pattern URL_FRAG_PATTERN =
            Pattern.compile("([A-Za-z][A-Za-z0-9+.-]*://[^\\s#\"'<>]+)#[^\\s\"'<>)]*");
    private static final Pattern BEARER_PATTERN =
            Pattern.compile("(?i)\\b(bearer\\s++)[^\\s,;'\"}\\]]+");
    private static final Pattern AUTH_HEADER_PATTERN =
            Pattern.compile("(?i)(?<![A-Za-z0-9_-])(authorization[\"']?+\\s*+[:=]\\s*+[\"']?+)"
                    + "(?!bearer\\s+<redacted>(?:$|[\\s,;'\"}\\]]))([^\\r\\n,;'\"}\\]]+)");
    private static final Pattern COOKIE_HEADER_PATTERN =
            Pattern.compile("(?i)(?<![A-Za-z0-9_-])(set-cookie|cookie)(\\s*+:\\s*+)([^\\r\\n\"'}]+)");
    private static final Pattern SECRET_KV_PATTERN =
            Pattern.compile("(?i)(?<![A-Za-z0-9_-])"
                    + "(access_token|refresh_token|client_secret|session_id|api_key|apikey"
                    + "|password|passwd|secret|token|cookie)"
                    + "(\"\\s*:\\s*\"|'\\s*:\\s*'|=\\s*\"|=\\s*'|:\\s*\"|:\\s*'|=\\s*|:\\s+)"
                    + "((?<=\")[^\"]*|(?<=')[^']*|[^\\s&,;\"'}\\]]+)");
    private static final Pattern PID_TOKEN_PATTERN = Pattern.compile("\\b([1-9][0-9]{0,9})\\b");
    private static final Pattern GFX_TOTAL_PATTERN = Pattern.compile("^Total frames rendered:\\s*(\\d+)$");
    private static final Pattern GFX_JANKY_PATTERN = Pattern.compile("^Janky frames:\\s*(\\d+)\\b.*$");
    private static final Pattern GFX_PCT_PATTERN =
            Pattern.compile("^(50|90|95|99)th percentile:\\s*(\\d+(?:\\.\\d+)?)\\s*ms$");
    private static final Pattern NOTIF_PKG_PATTERN = Pattern.compile("\\bpkg=([A-Za-z0-9._]+)\\b");
    private static final Pattern NOTIF_ID_PATTERN = Pattern.compile("\\bid=(-?\\d+)\\b");
    private static final Pattern NOTIF_TAG_PATTERN = Pattern.compile("\\btag=([^\\s)]+)");
    private static final Pattern NOTIF_POST_TIME_PATTERN = Pattern.compile("\\bpostTime=(\\d+)\\b");
    private static final Pattern BATT_KV_PATTERN = Pattern.compile("^([A-Za-z][A-Za-z ]*):\\s*(.*)$");

    public static final class LogcatReq {
        public final String packageName;
        public final int pid;
        public final String tag;
        public final String level;
        public final String buffer;
        public final int lines;
        public final int maxBytes;
        public final long sinceMs;
        public final int timeoutMs;

        LogcatReq(String packageName, int pid, String tag, String level, String buffer,
                  int lines, int maxBytes, long sinceMs, int timeoutMs) {
            this.packageName = packageName;
            this.pid = pid;
            this.tag = tag;
            this.level = level;
            this.buffer = buffer;
            this.lines = lines;
            this.maxBytes = maxBytes;
            this.sinceMs = sinceMs;
            this.timeoutMs = timeoutMs;
        }
    }

    public static final class AppStateReq {
        public final String packageName;
        public final boolean includeGfxinfo;
        public final boolean includeNotifications;
        public final int timeoutMs;

        AppStateReq(String packageName, boolean includeGfxinfo,
                    boolean includeNotifications, int timeoutMs) {
            this.packageName = packageName;
            this.includeGfxinfo = includeGfxinfo;
            this.includeNotifications = includeNotifications;
            this.timeoutMs = timeoutMs;
        }
    }

    public static final class BatteryInfo {
        public final int level;
        public final boolean charging;
        public final double temperatureC;
        public final boolean available;
        public final String error;

        public BatteryInfo(int level, boolean charging, double temperatureC) {
            this(level, charging, temperatureC, level >= 0, "");
        }

        public BatteryInfo(int level, boolean charging, double temperatureC,
                           boolean available, String error) {
            this.level = level;
            this.charging = charging;
            this.temperatureC = temperatureC;
            this.available = available;
            this.error = nullToEmpty(error);
        }

        public static BatteryInfo unavailable(int level, boolean charging, double temperatureC,
                                              String error) {
            return new BatteryInfo(level, charging, temperatureC, false, error);
        }
    }

    public static final class GfxInfo {
        public final String packageName;
        public final boolean available;
        public final long totalFrames;
        public final long jankyFrames;
        public final double p50Ms;
        public final double p90Ms;
        public final double p95Ms;
        public final double p99Ms;
        public final String error;

        public GfxInfo(String packageName, boolean available, long totalFrames, long jankyFrames,
                       double p50Ms, double p90Ms, double p95Ms, double p99Ms) {
            this(packageName, available, totalFrames, jankyFrames, p50Ms, p90Ms, p95Ms, p99Ms, "");
        }

        public GfxInfo(String packageName, boolean available, long totalFrames, long jankyFrames,
                       double p50Ms, double p90Ms, double p95Ms, double p99Ms, String error) {
            this.packageName = nullToEmpty(packageName);
            this.available = available;
            this.totalFrames = totalFrames;
            this.jankyFrames = jankyFrames;
            this.p50Ms = p50Ms;
            this.p90Ms = p90Ms;
            this.p95Ms = p95Ms;
            this.p99Ms = p99Ms;
            this.error = nullToEmpty(error);
        }

        public static GfxInfo unavailable(String packageName) {
            return unavailable(packageName, "");
        }

        public static GfxInfo unavailable(String packageName, String error) {
            return new GfxInfo(packageName, false, 0L, 0L, 0.0, 0.0, 0.0, 0.0, error);
        }
    }

    public static final class NotificationSummary {
        public final String packageName;
        public final String tag;
        public final int id;
        public final long postTime;

        public NotificationSummary(String packageName, String tag, int id, long postTime) {
            this.packageName = nullToEmpty(packageName);
            this.tag = nullToEmpty(tag);
            this.id = id;
            this.postTime = postTime;
        }
    }

    public static final class NotificationsResult {
        public final boolean available;
        public final String error;
        public final List<NotificationSummary> items;

        public NotificationsResult(boolean available, String error, List<NotificationSummary> items) {
            this.available = available;
            this.error = nullToEmpty(error);
            this.items = items != null ? items : new ArrayList<>();
        }

        public static NotificationsResult of(List<NotificationSummary> items) {
            return new NotificationsResult(true, "", items);
        }

        public static NotificationsResult unavailable(String error) {
            return new NotificationsResult(false, error, new ArrayList<>());
        }
    }

    /**
     * Validates an optional {@code dumpsys} collector subprocess result before parsing stdout.
     * Returns {@code null} when stdout is safe to parse, or a concise failure reason otherwise.
     * When {@code allowTruncated} is true, {@code truncated && exitCode == -1} is accepted because
     * {@code runBoundedProcess} kills the child after hitting the byte cap without calling {@code waitFor}.
     */
    public static String classifyDumpsysFailure(String collector, boolean timedOut, boolean cancelled,
                                                boolean truncated, int exitCode, int stdoutLen,
                                                boolean allowTruncated) {
        String label = (collector == null || collector.isEmpty()) ? "dumpsys" : collector;
        if (cancelled) {
            return label + " cancelled";
        }
        if (timedOut) {
            return label + " timed out";
        }
        if (truncated && !allowTruncated) {
            return label + " output truncated";
        }
        if (exitCode != 0 && !(truncated && allowTruncated && exitCode == -1)) {
            return label + " exited " + exitCode;
        }
        if (stdoutLen <= 0) {
            return label + " produced no output";
        }
        return null;
    }

    /**
     * Resolves a {@code dumpsys battery} fallback subprocess result, refusing to parse stdout on failure.
     */
    public static BatteryInfo resolveBatteryFallback(int fastLevel, boolean fastCharging,
                                                     boolean hasTemp, double fastTempC,
                                                     boolean timedOut, boolean cancelled,
                                                     boolean truncated, int exitCode, byte[] stdout) {
        int stdoutLen = stdout != null ? stdout.length : 0;
        String err = classifyDumpsysFailure(
                "dumpsys battery", timedOut, cancelled, truncated, exitCode, stdoutLen, false);
        if (err != null) {
            return BatteryInfo.unavailable(fastLevel, fastCharging, fastTempC, err);
        }
        BatteryInfo parsed = parseDumpsysBattery(new String(stdout, StandardCharsets.UTF_8));
        int level = fastLevel < 0 ? parsed.level : fastLevel;
        boolean charging = fastCharging || parsed.charging;
        double tempC = hasTemp ? fastTempC : parsed.temperatureC;
        if (level < 0) {
            return BatteryInfo.unavailable(level, charging, tempC, "dumpsys battery missing level");
        }
        return new BatteryInfo(level, charging, tempC, true, "");
    }

    /**
     * Resolves a {@code dumpsys gfxinfo} subprocess result, refusing to parse stdout on failure.
     */
    public static GfxInfo resolveGfxinfoResult(String pkg, boolean timedOut, boolean cancelled,
                                               boolean truncated, int exitCode, byte[] stdout) {
        int stdoutLen = stdout != null ? stdout.length : 0;
        String err = classifyDumpsysFailure(
                "dumpsys gfxinfo", timedOut, cancelled, truncated, exitCode, stdoutLen, true);
        if (err != null) {
            return GfxInfo.unavailable(pkg, err);
        }
        GfxInfo parsed = parseGfxinfo(new String(stdout, StandardCharsets.UTF_8), pkg);
        if (!parsed.available) {
            return GfxInfo.unavailable(pkg, "dumpsys gfxinfo had no frame stats");
        }
        return parsed;
    }

    /**
     * Resolves a {@code dumpsys notification} subprocess result, refusing to parse stdout on failure.
     */
    public static NotificationsResult resolveNotificationsResult(boolean timedOut, boolean cancelled,
                                                                 boolean truncated, int exitCode,
                                                                 byte[] stdout, int maxEntries) {
        int stdoutLen = stdout != null ? stdout.length : 0;
        String err = classifyDumpsysFailure(
                "dumpsys notification", timedOut, cancelled, truncated, exitCode, stdoutLen, true);
        if (err != null) {
            return NotificationsResult.unavailable(err);
        }
        return NotificationsResult.of(
                parseNotificationsSummary(new String(stdout, StandardCharsets.UTF_8), maxEntries));
    }

    public static String validateStrictPackageName(String pkg, String fieldName) {
        if (pkg == null || pkg.isEmpty()) {
            throw new IllegalArgumentException(fieldName + " must not be empty");
        }
        int utf8Len = pkg.getBytes(StandardCharsets.UTF_8).length;
        if (utf8Len > MAX_RPC_PACKAGE_BYTES) {
            throw new IllegalArgumentException(fieldName + " exceeds " + MAX_RPC_PACKAGE_BYTES + " bytes");
        }
        if (pkg.charAt(0) == '.' || pkg.charAt(pkg.length() - 1) == '.' || pkg.contains("..")) {
            throw new IllegalArgumentException("invalid " + fieldName + ": malformed dots");
        }
        for (int i = 0; i < pkg.length(); i++) {
            char c = pkg.charAt(i);
            boolean ok = (c >= 'A' && c <= 'Z')
                    || (c >= 'a' && c <= 'z')
                    || (c >= '0' && c <= '9')
                    || c == '.'
                    || c == '_';
            if (!ok) {
                throw new IllegalArgumentException("invalid character in " + fieldName);
            }
        }
        return pkg;
    }

    private static String validateLogcatTag(String tag) {
        if (tag == null || tag.isEmpty()) {
            throw new IllegalArgumentException("tag must not be empty");
        }
        if (tag.length() > MAX_LOGCAT_TAG_BYTES) {
            throw new IllegalArgumentException("tag exceeds " + MAX_LOGCAT_TAG_BYTES + " bytes");
        }
        for (int i = 0; i < tag.length(); i++) {
            char c = tag.charAt(i);
            if (c < 0x21 || c > 0x7E) {
                throw new IllegalArgumentException("tag must be printable non-whitespace ASCII");
            }
            if (LOGCAT_FORBIDDEN_TAG_CHARS.indexOf(c) >= 0) {
                throw new IllegalArgumentException("forbidden character in tag");
            }
        }
        return tag;
    }

    public static LogcatReq parseLogcatReq(byte[] body) {
        Map<String, Object> obj = parseJsonObject(body, true, MAX_RPC_JSON_BYTES);
        requireAllowedKeys(obj, "logcat",
                "package", "pid", "tag", "level", "buffer",
                "lines", "max_bytes", "since_ms", "timeout_ms");
        String pkg = getOptionalNullableString(obj, "package", "package");
        if (pkg != null) {
            pkg = validateStrictPackageName(pkg, "package");
        }
        int pid = 0;
        if (obj.containsKey("pid") && obj.get("pid") != null) {
            pid = getRequiredInt(obj, "pid");
            if (pid < 1) {
                throw new IllegalArgumentException("pid must be in 1..2147483647");
            }
        }
        String tag = getOptionalNullableString(obj, "tag", "tag");
        if (tag != null) {
            tag = validateLogcatTag(tag);
        }
        String rawLevel = getOptionalString(obj, "level", "I");
        if (rawLevel.length() != 1) {
            throw new IllegalArgumentException("invalid logcat level: " + rawLevel);
        }
        String level = rawLevel.toUpperCase(Locale.ROOT);
        if (!"V".equals(level) && !"D".equals(level) && !"I".equals(level)
                && !"W".equals(level) && !"E".equals(level) && !"F".equals(level)) {
            throw new IllegalArgumentException("invalid logcat level: " + rawLevel);
        }
        String buffer = getOptionalString(obj, "buffer", "main");
        if (!"main".equals(buffer) && !"system".equals(buffer)
                && !"crash".equals(buffer) && !"all".equals(buffer)) {
            throw new IllegalArgumentException("invalid logcat buffer: " + buffer);
        }
        int lines = getOptionalInt(obj, "lines", DEFAULT_LOGCAT_LINES);
        if (lines < 1 || lines > MAX_LOGCAT_LINES) {
            throw new IllegalArgumentException("lines must be in 1.." + MAX_LOGCAT_LINES);
        }
        int maxBytes = getOptionalInt(obj, "max_bytes", DEFAULT_LOGCAT_MAX_BYTES);
        if (maxBytes < MIN_LOGCAT_MAX_BYTES || maxBytes > MAX_LOGCAT_MAX_BYTES) {
            throw new IllegalArgumentException(
                    "max_bytes must be in " + MIN_LOGCAT_MAX_BYTES + ".." + MAX_LOGCAT_MAX_BYTES);
        }
        long sinceMs = getOptionalLong(obj, "since_ms", 0L);
        if (sinceMs < 0L || sinceMs > MAX_LOGCAT_SINCE_MS) {
            throw new IllegalArgumentException("since_ms must be in 0.." + MAX_LOGCAT_SINCE_MS);
        }
        int timeoutMs = getOptionalInt(obj, "timeout_ms", DEFAULT_OBS_TIMEOUT_MS);
        if (timeoutMs < MIN_OBS_TIMEOUT_MS || timeoutMs > MAX_OBS_TIMEOUT_MS) {
            throw new IllegalArgumentException(
                    "timeout_ms must be in " + MIN_OBS_TIMEOUT_MS + ".." + MAX_OBS_TIMEOUT_MS);
        }
        return new LogcatReq(pkg, pid, tag, level, buffer, lines, maxBytes, sinceMs, timeoutMs);
    }

    public static List<String> buildLogcatCommand(LogcatReq req, int resolvedPid) {
        if (req == null) {
            throw new IllegalArgumentException("logcat request must not be null");
        }
        return buildLogcatCommand(req.buffer, req.lines, req.tag, req.level, req.sinceMs, resolvedPid);
    }

    public static List<String> buildLogcatCommand(String buffer, int lines, String tag,
                                                  String level, long sinceMs, int resolvedPid) {
        String bufArg;
        if ("main".equals(buffer) || "system".equals(buffer) || "crash".equals(buffer)) {
            bufArg = buffer;
        } else if ("all".equals(buffer)) {
            bufArg = "main,system,crash";
        } else {
            throw new IllegalArgumentException("invalid logcat buffer: " + buffer);
        }
        if (level == null || level.length() != 1
                || "VDIWEF".indexOf(level.charAt(0)) < 0) {
            throw new IllegalArgumentException("invalid logcat level: " + level);
        }
        if (lines < 1 || lines > MAX_LOGCAT_LINES) {
            throw new IllegalArgumentException("lines must be in 1.." + MAX_LOGCAT_LINES);
        }
        if (sinceMs < 0L || sinceMs > MAX_LOGCAT_SINCE_MS) {
            throw new IllegalArgumentException("since_ms out of bounds");
        }
        List<String> argv = new ArrayList<>(12);
        argv.add("logcat");
        argv.add("-d");
        argv.add("-v");
        argv.add("threadtime");
        argv.add("-b");
        argv.add(bufArg);
        if (sinceMs > 0L) {
            long sec = sinceMs / 1000L;
            long ms = sinceMs % 1000L;
            argv.add("-T");
            argv.add(String.format(Locale.ROOT, "%d.%03d", sec, ms));
        } else {
            argv.add("-t");
            argv.add(Integer.toString(lines));
        }
        if (resolvedPid > 0) {
            argv.add("--pid=" + resolvedPid);
        }
        if (tag != null && !tag.isEmpty()) {
            validateLogcatTag(tag);
            argv.add(tag + ":" + level);
            argv.add("*:S");
        } else {
            argv.add("*:" + level);
        }
        return argv;
    }

    public static int parseFirstPid(String raw) {
        if (raw == null || raw.isEmpty()) {
            return 0;
        }
        Matcher m = PID_TOKEN_PATTERN.matcher(raw);
        while (m.find()) {
            try {
                long v = Long.parseLong(m.group(1));
                if (v >= 1L && v <= Integer.MAX_VALUE) {
                    return (int) v;
                }
            } catch (NumberFormatException ignored) {}
        }
        return 0;
    }

    public static String stripLogControlChars(String line) {
        if (line == null || line.isEmpty()) {
            return "";
        }
        StringBuilder sb = null;
        for (int i = 0; i < line.length(); i++) {
            char c = line.charAt(i);
            boolean bad = (c < 0x20 && c != '\t') || c == 0x7F;
            if (bad) {
                if (sb == null) {
                    sb = new StringBuilder(line.length());
                    sb.append(line, 0, i);
                }
            } else if (sb != null) {
                sb.append(c);
            }
        }
        return sb != null ? sb.toString() : line;
    }

    /**
     * Strips raw control characters (preserving tabs) and redacts Bearer tokens, Authorization
     * headers, URL query/fragment secrets, cookies, and common secret key/value or JSON pairs.
     */
    public static String redactLogLine(String line) {
        String s = stripLogControlChars(line);
        if (s.isEmpty()) {
            return s;
        }
        s = URL_FRAG_PATTERN.matcher(s).replaceAll("$1#<redacted>");
        s = URL_QUERY_PATTERN.matcher(s).replaceAll("$1?<redacted>");
        s = BEARER_PATTERN.matcher(s).replaceAll("$1<redacted>");
        s = AUTH_HEADER_PATTERN.matcher(s).replaceAll("$1<redacted>");
        s = COOKIE_HEADER_PATTERN.matcher(s).replaceAll("$1$2<redacted>");
        s = replaceSecretKv(s);
        return s;
    }

    private static String replaceSecretKv(String s) {
        Matcher m = SECRET_KV_PATTERN.matcher(s);
        if (!m.find()) {
            return s;
        }
        StringBuffer sb = new StringBuffer(s.length() + 16);
        do {
            String key = m.group(1);
            String sep = m.group(2);
            String val = m.group(3);
            if (val.isEmpty() || "<redacted>".equalsIgnoreCase(val)) {
                m.appendReplacement(sb, Matcher.quoteReplacement(m.group(0)));
            } else {
                m.appendReplacement(sb, Matcher.quoteReplacement(key + sep + "<redacted>"));
            }
        } while (m.find());
        m.appendTail(sb);
        return sb.toString();
    }

    public static AppStateReq parseAppStateReq(byte[] body) {
        Map<String, Object> obj = parseJsonObject(body, true, MAX_RPC_JSON_BYTES);
        requireAllowedKeys(obj, "app_state",
                "package", "include_gfxinfo", "include_notifications", "timeout_ms");
        String pkg = getOptionalNullableString(obj, "package", "package");
        if (pkg != null) {
            pkg = validateStrictPackageName(pkg, "package");
        }
        boolean includeGfxinfo = getOptionalBool(obj, "include_gfxinfo", true);
        boolean includeNotifications = getOptionalBool(obj, "include_notifications", true);
        int timeoutMs = getOptionalInt(obj, "timeout_ms", DEFAULT_OBS_TIMEOUT_MS);
        if (timeoutMs < MIN_OBS_TIMEOUT_MS || timeoutMs > MAX_OBS_TIMEOUT_MS) {
            throw new IllegalArgumentException(
                    "timeout_ms must be in " + MIN_OBS_TIMEOUT_MS + ".." + MAX_OBS_TIMEOUT_MS);
        }
        return new AppStateReq(pkg, includeGfxinfo, includeNotifications, timeoutMs);
    }

    public static String thermalStatusName(int status) {
        switch (status) {
            case 0: return "none";
            case 1: return "light";
            case 2: return "moderate";
            case 3: return "severe";
            case 4: return "critical";
            case 5: return "emergency";
            case 6: return "shutdown";
            default: return "none";
        }
    }

    public static BatteryInfo parseDumpsysBattery(String raw) {
        int level = -1;
        boolean charging = false;
        double temperatureC = 0.0;
        if (raw == null || raw.isEmpty()) {
            return new BatteryInfo(level, charging, temperatureC);
        }
        String[] lines = raw.split("\\r?\\n");
        for (String rawLine : lines) {
            String line = rawLine.trim();
            if (line.isEmpty()) {
                continue;
            }
            Matcher m = BATT_KV_PATTERN.matcher(line);
            if (!m.matches()) {
                continue;
            }
            String k = m.group(1).trim().toLowerCase(Locale.ROOT);
            String v = m.group(2).trim();
            switch (k) {
                case "level": {
                    Integer parsed = parseIntOrNull(v);
                    if (parsed != null && parsed >= 0 && parsed <= 100) {
                        level = parsed;
                    }
                    break;
                }
                case "status": {
                    Integer parsed = parseIntOrNull(v);
                    if (parsed != null && (parsed == 2 || parsed == 5)) {
                        charging = true;
                    }
                    break;
                }
                case "ac powered":
                case "usb powered":
                case "wireless powered":
                case "dock powered":
                    if ("true".equalsIgnoreCase(v)) {
                        charging = true;
                    }
                    break;
                case "temperature": {
                    Integer tenths = parseIntOrNull(v);
                    if (tenths != null) {
                        temperatureC = tenths.intValue() / 10.0;
                    }
                    break;
                }
                default:
                    break;
            }
        }
        return new BatteryInfo(level, charging, temperatureC);
    }

    public static GfxInfo parseGfxinfo(String raw, String pkg) {
        if (raw == null || raw.isEmpty()) {
            return GfxInfo.unavailable(pkg);
        }
        boolean foundTotal = false;
        long totalFrames = 0L;
        long jankyFrames = 0L;
        double p50 = 0.0;
        double p90 = 0.0;
        double p95 = 0.0;
        double p99 = 0.0;
        String[] lines = raw.split("\\r?\\n");
        for (String rawLine : lines) {
            String line = rawLine.trim();
            if (line.isEmpty()) {
                continue;
            }
            Matcher mt = GFX_TOTAL_PATTERN.matcher(line);
            if (mt.matches()) {
                try {
                    totalFrames = Long.parseLong(mt.group(1));
                    foundTotal = true;
                } catch (NumberFormatException ignored) {}
                continue;
            }
            Matcher mj = GFX_JANKY_PATTERN.matcher(line);
            if (mj.matches()) {
                try {
                    jankyFrames = Long.parseLong(mj.group(1));
                } catch (NumberFormatException ignored) {}
                continue;
            }
            Matcher mp = GFX_PCT_PATTERN.matcher(line);
            if (mp.matches()) {
                double val;
                try {
                    val = Double.parseDouble(mp.group(2));
                } catch (NumberFormatException ignored) {
                    continue;
                }
                if (!Double.isFinite(val) || val < 0.0) {
                    continue;
                }
                String pct = mp.group(1);
                if ("50".equals(pct)) {
                    p50 = val;
                } else if ("90".equals(pct)) {
                    p90 = val;
                } else if ("95".equals(pct)) {
                    p95 = val;
                } else if ("99".equals(pct)) {
                    p99 = val;
                }
            }
        }
        if (!foundTotal) {
            return GfxInfo.unavailable(pkg);
        }
        return new GfxInfo(pkg, true, totalFrames, jankyFrames, p50, p90, p95, p99);
    }

    private static boolean isNotificationSectionEnd(String trimmed) {
        return trimmed.startsWith("Snoozed notifications")
                || trimmed.startsWith("Archived notifications")
                || trimmed.startsWith("mArchive=")
                || trimmed.startsWith("Ranking Config")
                || trimmed.startsWith("Notification Preferences")
                || trimmed.startsWith("Zen Mode")
                || trimmed.startsWith("Usage Stats")
                || trimmed.startsWith("AggregateStats");
    }

    private static String sanitizeNotificationTag(String rawTag) {
        if (rawTag == null || rawTag.isEmpty() || "null".equals(rawTag)) {
            return "";
        }
        String clean = redactLogLine(rawTag);
        if (clean.length() > MAX_NOTIFICATION_TAG_CHARS) {
            return clean.substring(0, MAX_NOTIFICATION_TAG_CHARS);
        }
        return clean;
    }

    /**
     * Parses only {@code NotificationRecord(... pkg=... id=... tag=...)} header fields and
     * {@code postTime=...} metadata lines, ignoring all title/text/extras/body fields.
     */
    public static List<NotificationSummary> parseNotificationsSummary(String raw, int maxEntries) {
        List<NotificationSummary> out = new ArrayList<>();
        if (raw == null || raw.isEmpty() || maxEntries <= 0) {
            return out;
        }
        int cap = Math.min(maxEntries, MAX_NOTIFICATIONS_SUMMARY);
        String curPkg = null;
        String curTag = "";
        int curId = 0;
        long curPostTime = 0L;
        boolean hasCurrent = false;

        String[] lines = raw.split("\\r?\\n");
        for (String rawLine : lines) {
            String trimmed = rawLine.trim();
            if (trimmed.isEmpty()) {
                continue;
            }
            if (isNotificationSectionEnd(trimmed)) {
                break;
            }
            int recIdx = trimmed.indexOf("NotificationRecord(");
            if (recIdx >= 0) {
                if (hasCurrent) {
                    out.add(new NotificationSummary(curPkg, curTag, curId, curPostTime));
                    hasCurrent = false;
                    if (out.size() >= cap) {
                        break;
                    }
                }
                String header = trimmed.substring(recIdx);
                int notifObjIdx = header.indexOf(": Notification(");
                if (notifObjIdx >= 0) {
                    header = header.substring(0, notifObjIdx);
                }
                int closeParen = header.indexOf(')');
                if (closeParen >= 0) {
                    header = header.substring(0, closeParen);
                }
                Matcher pkgM = NOTIF_PKG_PATTERN.matcher(header);
                if (!pkgM.find()) {
                    continue;
                }
                String pkg = pkgM.group(1);
                int id = 0;
                Matcher idM = NOTIF_ID_PATTERN.matcher(header);
                if (idM.find()) {
                    Integer parsedId = parseIntOrNull(idM.group(1));
                    if (parsedId != null) {
                        id = parsedId;
                    }
                }
                String tag = "";
                Matcher tagM = NOTIF_TAG_PATTERN.matcher(header);
                if (tagM.find()) {
                    tag = sanitizeNotificationTag(tagM.group(1));
                }
                curPkg = pkg;
                curTag = tag;
                curId = id;
                curPostTime = 0L;
                hasCurrent = true;
                continue;
            }
            if (hasCurrent && curPostTime == 0L && trimmed.startsWith("postTime=")) {
                Matcher ptM = NOTIF_POST_TIME_PATTERN.matcher(trimmed);
                if (ptM.find()) {
                    try {
                        curPostTime = Long.parseLong(ptM.group(1));
                    } catch (NumberFormatException ignored) {}
                }
            }
        }
        if (hasCurrent && out.size() < cap) {
            out.add(new NotificationSummary(curPkg, curTag, curId, curPostTime));
        }
        return out;
    }

    // ---------- Phase 4: UiAutomation pre-warm coordinator ----------

    /**
     * Thread-safe coordinator for background {@code UiAutomation} pre-warming and foreground
     * in-flight join. {@code connector.connect()} always executes outside {@code lock} so shutdown
     * and close never deadlock on a slow binder call.
     */
    public static final class UiAutoCoordinator<T> {
        @FunctionalInterface
        public interface Connector<T> {
            T connect() throws Exception;
        }

        @FunctionalInterface
        public interface Disconnector<T> {
            void disconnect(T instance);
        }

        public static final class Lease<T> {
            public final T instance;
            public final boolean fresh;

            Lease(T instance, boolean fresh) {
                this.instance = instance;
                this.fresh = fresh;
            }
        }

        private final Object lock;
        private final int maxPrewarmAttempts;
        private final long prewarmBackoffMs;
        private T value;
        private boolean treeReady;
        private boolean connecting;
        private boolean prewarmStarted;
        private boolean closed;
        private int activeUsers;

        public UiAutoCoordinator(Object lock, int maxPrewarmAttempts, long prewarmBackoffMs) {
            this.lock = Objects.requireNonNull(lock, "lock");
            this.maxPrewarmAttempts = Math.max(1, maxPrewarmAttempts);
            this.prewarmBackoffMs = Math.max(0L, prewarmBackoffMs);
        }

        public Object lock() {
            return lock;
        }

        public boolean beginPrewarmStart() {
            synchronized (lock) {
                if (closed || prewarmStarted) {
                    return false;
                }
                prewarmStarted = true;
                return true;
            }
        }

        public void signalShutdownLocked() {
            closed = true;
            lock.notifyAll();
        }

        public boolean isClosed() {
            synchronized (lock) {
                return closed;
            }
        }

        public T getLocked() {
            return value;
        }

        public int activeUsersLocked() {
            return activeUsers;
        }

        public boolean isConnectingLocked() {
            return connecting;
        }

        public boolean isTreeReadyLocked() {
            return value != null && treeReady;
        }

        public void markTreeReady(T instance) {
            synchronized (lock) {
                if (!closed && instance != null && value == instance) {
                    treeReady = true;
                    lock.notifyAll();
                }
            }
        }

        public boolean runPrewarm(Connector<T> connector, Disconnector<T> disconnector,
                                  Runnable onConnectedIdleSchedule) {
            for (int attempt = 1; attempt <= maxPrewarmAttempts; attempt++) {
                synchronized (lock) {
                    while (connecting && !closed) {
                        if (Thread.currentThread().isInterrupted()) {
                            return false;
                        }
                        try {
                            lock.wait();
                        } catch (InterruptedException e) {
                            Thread.currentThread().interrupt();
                            return false;
                        }
                    }
                    if (closed || Thread.currentThread().isInterrupted()) {
                        return false;
                    }
                    if (value != null) {
                        return true;
                    }
                    connecting = true;
                }

                T created = null;
                try {
                    created = connector.connect();
                } catch (Throwable ignored) {
                    created = null;
                }

                T toDisconnect = null;
                boolean ok = false;
                boolean shouldBackoff = false;
                synchronized (lock) {
                    connecting = false;
                    if (created != null && !closed) {
                        value = created;
                        treeReady = false;
                        ok = true;
                        if (activeUsers == 0 && onConnectedIdleSchedule != null) {
                            onConnectedIdleSchedule.run();
                        }
                    } else {
                        toDisconnect = created;
                        if (!closed && !Thread.currentThread().isInterrupted()
                                && attempt < maxPrewarmAttempts) {
                            shouldBackoff = true;
                        }
                    }
                    lock.notifyAll();
                }

                if (toDisconnect != null && disconnector != null) {
                    disconnector.disconnect(toDisconnect);
                }
                if (ok) {
                    return true;
                }
                if (!shouldBackoff) {
                    return false;
                }
                synchronized (lock) {
                    if (closed || Thread.currentThread().isInterrupted()) {
                        return false;
                    }
                    if (value != null) {
                        return true;
                    }
                    if (prewarmBackoffMs > 0L) {
                        try {
                            lock.wait(prewarmBackoffMs);
                        } catch (InterruptedException e) {
                            Thread.currentThread().interrupt();
                            return false;
                        }
                    }
                    if (closed) {
                        return false;
                    }
                    if (value != null) {
                        return true;
                    }
                }
            }
            return false;
        }

        public Lease<T> acquire(Connector<T> connector, Disconnector<T> disconnector,
                                Runnable onAcquireLocked) {
            return acquireOrEnsure(connector, disconnector, onAcquireLocked, true);
        }

        public Lease<T> ensureConnected(Connector<T> connector, Disconnector<T> disconnector,
                                        Runnable onAcquireLocked) {
            return acquireOrEnsure(connector, disconnector, onAcquireLocked, false);
        }

        private Lease<T> acquireOrEnsure(Connector<T> connector, Disconnector<T> disconnector,
                                         Runnable onAcquireLocked, boolean incrementUser) {
            while (true) {
                synchronized (lock) {
                    while (connecting && !closed) {
                        if (Thread.currentThread().isInterrupted()) {
                            return null;
                        }
                        try {
                            lock.wait();
                        } catch (InterruptedException e) {
                            Thread.currentThread().interrupt();
                            return null;
                        }
                    }
                    if (closed) {
                        return null;
                    }
                    if (value != null) {
                        if (incrementUser) {
                            activeUsers++;
                        }
                        if (onAcquireLocked != null) {
                            onAcquireLocked.run();
                        }
                        return new Lease<>(value, !treeReady);
                    }
                    connecting = true;
                }

                T created = null;
                Throwable err = null;
                try {
                    created = connector.connect();
                } catch (Throwable t) {
                    err = t;
                }

                T toDisconnect = null;
                Lease<T> lease = null;
                boolean wasClosed;
                synchronized (lock) {
                    connecting = false;
                    wasClosed = closed;
                    if (created != null && !wasClosed && err == null) {
                        value = created;
                        treeReady = false;
                        if (incrementUser) {
                            activeUsers++;
                        }
                        if (onAcquireLocked != null) {
                            onAcquireLocked.run();
                        }
                        lease = new Lease<>(created, true);
                    } else {
                        toDisconnect = created;
                    }
                    lock.notifyAll();
                }

                if (toDisconnect != null && disconnector != null) {
                    disconnector.disconnect(toDisconnect);
                }
                if (lease != null) {
                    return lease;
                }
                if (wasClosed) {
                    return null;
                }
                if (err instanceof RuntimeException) {
                    throw (RuntimeException) err;
                }
                if (err instanceof Error) {
                    throw (Error) err;
                }
                if (err != null) {
                    throw new IllegalStateException("failed to initialize UiAutomation: " + err.getMessage(), err);
                }
                throw new IllegalStateException("UiAutomation connect returned null");
            }
        }

        public void release(Runnable onScheduleIdleLocked) {
            synchronized (lock) {
                if (activeUsers > 0) {
                    activeUsers--;
                }
                if (activeUsers == 0 && !closed && value != null && onScheduleIdleLocked != null) {
                    onScheduleIdleLocked.run();
                }
            }
        }

        public boolean runIdleDisconnectLocked(Disconnector<T> disconnector) {
            if (activeUsers != 0 || value == null) {
                return false;
            }
            T old = value;
            value = null;
            treeReady = false;
            if (disconnector != null) {
                disconnector.disconnect(old);
            }
            return true;
        }

        public boolean disconnectIfCurrentLocked(T failed, Disconnector<T> disconnector) {
            if (failed == null || value != failed) {
                return false;
            }
            value = null;
            treeReady = false;
            if (disconnector != null) {
                disconnector.disconnect(failed);
            }
            return true;
        }

        public T clearLocked() {
            T old = value;
            value = null;
            treeReady = false;
            return old;
        }
    }

    // ---------- Phase 4: On-demand snapshot capture pool helpers ----------

    public static final class SnapPoolSpec {
        public final int displayId;
        public final int displayW;
        public final int displayH;
        public final int rotation;
        public final int targetW;
        public final int targetH;

        public SnapPoolSpec(int displayId, int displayW, int displayH, int rotation,
                            int targetW, int targetH) {
            this.displayId = displayId;
            this.displayW = displayW;
            this.displayH = displayH;
            this.rotation = rotation;
            this.targetW = targetW;
            this.targetH = targetH;
        }

        @Override
        public boolean equals(Object o) {
            if (this == o) {
                return true;
            }
            if (!(o instanceof SnapPoolSpec)) {
                return false;
            }
            SnapPoolSpec other = (SnapPoolSpec) o;
            return displayId == other.displayId
                    && displayW == other.displayW
                    && displayH == other.displayH
                    && rotation == other.rotation
                    && targetW == other.targetW
                    && targetH == other.targetH;
        }

        @Override
        public int hashCode() {
            return Objects.hash(displayId, displayW, displayH, rotation, targetW, targetH);
        }
    }

    public static final class SnapPoolPolicy {
        private SnapPoolPolicy() {}

        public static boolean isPoolEligible(boolean hasCrop, boolean screenOn,
                                             int displayW, int displayH,
                                             int targetW, int targetH) {
            return !hasCrop && screenOn
                    && displayW > 0 && displayH > 0
                    && targetW > 0 && targetH > 0;
        }

        public static boolean acceptDisplayListenerOrCleanup(Object displayListener,
                                                             Runnable cleanupPartialResources) {
            if (displayListener != null) {
                return true;
            }
            if (cleanupPartialResources != null) {
                cleanupPartialResources.run();
            }
            return false;
        }

        public static boolean shouldInvalidate(SnapPoolSpec active, SnapPoolSpec requested,
                                               boolean listenerInvalidated, boolean screenOn) {
            if (active == null) {
                return false;
            }
            return !screenOn || listenerInvalidated || requested == null || !active.equals(requested);
        }

        public static boolean isIdleExpired(long nowMonoMs, long lastUsedMonoMs, long ttlMs) {
            return ttlMs <= 0L || (nowMonoMs - lastUsedMonoMs) >= ttlMs;
        }

        public static long remainingIdleMs(long nowMonoMs, long lastUsedMonoMs, long ttlMs) {
            if (ttlMs <= 0L) {
                return 0L;
            }
            long elapsed = nowMonoMs - lastUsedMonoMs;
            if (elapsed >= ttlMs) {
                return 0L;
            }
            return elapsed <= 0L ? ttlMs : (ttlMs - elapsed);
        }

        public static boolean needsMutationWait(long latestSeq, long latestFrameMonoMs,
                                                long lastMutationMonoMs) {
            return latestSeq <= 0L
                    || (lastMutationMonoMs > 0L && (latestFrameMonoMs - lastMutationMonoMs) < 0L);
        }

        /**
         * Packs RGBA_8888 image plane bytes tightly into {@code dst} ({@code w * h * 4} bytes).
         * Uses bulk row copies (zero per-pixel loop) whenever {@code pixelStride == 4}.
         */
        public static void packRgbaRows(ByteBuffer src, int srcW, int srcH,
                                        int reqW, int reqH,
                                        int pixelStride, int rowStride,
                                        byte[] dst) {
            if (src == null || dst == null) {
                throw new IllegalArgumentException("source buffer and destination array required");
            }
            int w = Math.min(reqW, srcW);
            int h = Math.min(reqH, srcH);
            if (w <= 0 || h <= 0) {
                throw new IllegalStateException("snapshot image has empty bounds");
            }
            if (pixelStride < 4 || rowStride < pixelStride * w) {
                throw new IllegalStateException("invalid RGBA image stride");
            }
            int tightRow = w * 4;
            long totalBytes = (long) tightRow * (long) h;
            if (totalBytes > dst.length) {
                throw new IllegalArgumentException("destination RGBA buffer too small");
            }
            int basePos = src.position();
            int limit = src.limit();
            if (pixelStride == 4) {
                if (rowStride == tightRow) {
                    if (basePos < 0 || totalBytes > (long) (limit - basePos)) {
                        throw new IllegalStateException("truncated RGBA image buffer at row 0");
                    }
                    src.get(dst, 0, (int) totalBytes);
                    return;
                }
                for (int y = 0; y < h; y++) {
                    int rowPos = basePos + y * rowStride;
                    if (rowPos < 0 || rowPos > limit || tightRow > limit - rowPos) {
                        throw new IllegalStateException("truncated RGBA image buffer at row " + y);
                    }
                    src.position(rowPos);
                    src.get(dst, y * tightRow, tightRow);
                }
                return;
            }
            int minRowBytes = (w - 1) * pixelStride + 4;
            byte[] rowBytes = new byte[rowStride];
            for (int y = 0; y < h; y++) {
                int rowPos = basePos + y * rowStride;
                int toRead = Math.min(rowStride, limit - rowPos);
                if (rowPos < 0 || rowPos > limit || toRead < minRowBytes) {
                    throw new IllegalStateException("truncated RGBA image buffer at row " + y);
                }
                src.position(rowPos);
                src.get(rowBytes, 0, toRead);
                int dstOff = y * tightRow;
                for (int x = 0; x < w; x++) {
                    int srcOff = x * pixelStride;
                    dst[dstOff] = rowBytes[srcOff];
                    dst[dstOff + 1] = rowBytes[srcOff + 1];
                    dst[dstOff + 2] = rowBytes[srcOff + 2];
                    dst[dstOff + 3] = rowBytes[srcOff + 3];
                    dstOff += 4;
                }
            }
        }
    }

    /**
     * Thread-safe freshness tracker enforcing strict post-mutation frame acceptance and
     * display-generation invalidation across the snapshot capture pool.
     */
    public static final class SnapFreshnessTracker {
        private long mutationSeq;
        private long lastMutationMonoNs;
        private long lastMutationBootNs;
        private long displayGen = 1L;

        public synchronized void recordMutation(long nowMonoNs, long nowBootNs) {
            mutationSeq++;
            lastMutationMonoNs = nowMonoNs;
            lastMutationBootNs = nowBootNs;
        }

        public synchronized void recordMutation(long nowMonoNs) {
            recordMutation(nowMonoNs, nowMonoNs);
        }

        public synchronized long mutationSeq() {
            return mutationSeq;
        }

        public synchronized long displayGen() {
            return displayGen;
        }

        public synchronized long invalidateDisplay() {
            return ++displayGen;
        }

        public synchronized boolean isFrameFresh(long frameSeq,
                                                 long frameImageTsNs,
                                                 long frameAcquireStartNs,
                                                 long frameDisplayGen,
                                                 long expectedDisplayGen) {
            if (frameSeq <= 0L || frameDisplayGen != expectedDisplayGen) {
                return false;
            }
            if (mutationSeq == 0L) {
                return true;
            }
            if (frameImageTsNs <= 0L) {
                return false;
            }
            // Fail closed across CLOCK_MONOTONIC / CLOCK_BOOTTIME divergence after deep sleep.
            long mutBoundNs = Math.max(lastMutationMonoNs, lastMutationBootNs);
            return frameImageTsNs > mutBoundNs && frameAcquireStartNs > lastMutationMonoNs;
        }
    }

    /**
     * Pure lock-order and lifecycle coordinator for a warm snapshot pool slot.
     * Strict canonical lock order everywhere: {@code poolLock -> readerLock -> frameMonitor}.
     * Never calls teardown or acquires {@code readerLock}/{@code poolLock} while holding {@code frameMonitor}.
     */
    public static final class SnapPoolSlotState {
        public interface Frame {
            int width();
            int height();
            long imageTsNs();
            void copyInto(byte[] dst);
            void close();
        }

        @FunctionalInterface
        public interface FrameSource {
            Frame acquire();
        }

        public interface SlotResources {
            void removeIdleCallback();
            void unregisterDisplayListener();
            void releaseReaderAndDisplay();
            void releaseBuffers();
        }

        @FunctionalInterface
        public interface IdleScheduler {
            void schedule(long delayMs);
        }

        @FunctionalInterface
        public interface FrameEncoder<R> {
            R encode(byte[] rgba);
        }

        public final Object readerLock = new Object();
        public final Object frameMonitor = new Object();
        public final SnapFreshnessTracker freshness;
        public final long createdDisplayGen;
        private byte[] bufA;
        private byte[] bufB;
        private byte[] latestBuf;
        private byte[] pinnedBuf;
        private long latestSeq;
        private long latestImageTsNs;
        private long latestAcquireStartNs;
        private long latestDisplayGen;
        private volatile boolean invalidated;
        private volatile boolean slotClosed;
        private volatile long lastUsedMonoMs;

        public SnapPoolSlotState(SnapFreshnessTracker freshness, long createdDisplayGen,
                                 int byteLen, long nowMonoMs) {
            this.freshness = Objects.requireNonNull(freshness, "freshness");
            this.createdDisplayGen = createdDisplayGen;
            this.bufA = new byte[byteLen];
            this.bufB = new byte[byteLen];
            this.latestBuf = this.bufA;
            this.lastUsedMonoMs = nowMonoMs;
        }

        public boolean isInvalidated() {
            return invalidated;
        }

        public boolean isSlotClosed() {
            return slotClosed;
        }

        public long lastUsedMonoMs() {
            return lastUsedMonoMs;
        }

        public void markClosedAndNotify() {
            slotClosed = true;
            synchronized (frameMonitor) {
                frameMonitor.notifyAll();
            }
        }

        public void markInvalidatedAndNotify() {
            invalidated = true;
            synchronized (frameMonitor) {
                frameMonitor.notifyAll();
            }
        }

        public void drainLatestImage(FrameSource source, int expectedW, int expectedH,
                                     LongSupplier monoNs) {
            synchronized (readerLock) {
                if (slotClosed || invalidated || freshness.displayGen() != createdDisplayGen) {
                    return;
                }
                long acquireStartNs = monoNs.getAsLong();
                Frame frame = source.acquire();
                if (frame == null) {
                    return;
                }
                try {
                    if (slotClosed || invalidated || freshness.displayGen() != createdDisplayGen
                            || frame.width() != expectedW || frame.height() != expectedH) {
                        return;
                    }
                    long imageTsNs = frame.imageTsNs();
                    synchronized (frameMonitor) {
                        if (slotClosed || invalidated || freshness.displayGen() != createdDisplayGen
                                || bufA == null || bufB == null) {
                            return;
                        }
                        byte[] dst;
                        if (pinnedBuf == bufA) {
                            dst = bufB;
                        } else if (pinnedBuf == bufB) {
                            dst = bufA;
                        } else {
                            dst = (latestBuf == bufA) ? bufB : bufA;
                        }
                        frame.copyInto(dst);
                        if (slotClosed || invalidated || freshness.displayGen() != createdDisplayGen) {
                            return;
                        }
                        latestBuf = dst;
                        latestSeq++;
                        latestImageTsNs = imageTsNs;
                        latestAcquireStartNs = acquireStartNs;
                        latestDisplayGen = createdDisplayGen;
                        frameMonitor.notifyAll();
                    }
                } finally {
                    frame.close();
                }
            }
        }

        /** Caller MUST hold poolLock (and MUST NOT hold readerLock or frameMonitor). */
        public void teardownLocked(SlotResources resources) {
            if (resources != null) {
                resources.removeIdleCallback();
            }
            markClosedAndNotify();
            if (resources != null) {
                resources.unregisterDisplayListener();
            }
            synchronized (readerLock) {
                if (resources != null) {
                    resources.releaseReaderAndDisplay();
                }
            }
            if (resources != null) {
                resources.releaseBuffers();
            }
            synchronized (frameMonitor) {
                bufA = null;
                bufB = null;
                latestBuf = null;
                pinnedBuf = null;
            }
        }

        /** Caller MUST hold poolLock (and MUST NOT hold readerLock or frameMonitor). */
        public boolean onIdleTimerLocked(long nowMonoMs, long ttlMs,
                                         IdleScheduler scheduler, Runnable teardownPoolLocked) {
            long remMs = SnapPoolPolicy.remainingIdleMs(nowMonoMs, lastUsedMonoMs, ttlMs);
            if (remMs <= 0L) {
                teardownPoolLocked.run();
                return true;
            }
            if (scheduler != null) {
                scheduler.schedule(remMs);
            }
            return false;
        }

        /** Caller MUST hold poolLock (and MUST NOT hold readerLock or frameMonitor). */
        public <R> R captureLocked(FrameSource source, int expectedW, int expectedH,
                                   long coldTimeoutMs, long mutationWaitMs, long ttlMs,
                                   BooleanSupplier isGlobalClosed,
                                   LongSupplier monoMs, LongSupplier monoNs,
                                   IdleScheduler scheduler, FrameEncoder<R> encoder,
                                   Runnable teardownPoolLocked) {
            final long expectedDisplayGen = createdDisplayGen;
            if (isGlobalClosed.getAsBoolean() || slotClosed || invalidated
                    || freshness.displayGen() != expectedDisplayGen) {
                teardownPoolLocked.run();
                return null;
            }
            lastUsedMonoMs = monoMs.getAsLong();

            drainLatestImage(source, expectedW, expectedH, monoNs);
            long seqSnap;
            long imgTsSnap;
            long acqNsSnap;
            long fGenSnap;
            synchronized (frameMonitor) {
                seqSnap = latestSeq;
                imgTsSnap = latestImageTsNs;
                acqNsSnap = latestAcquireStartNs;
                fGenSnap = latestDisplayGen;
            }

            if (seqSnap == 0L) {
                long deadlineMs = monoMs.getAsLong() + coldTimeoutMs;
                while (seqSnap == 0L && !isGlobalClosed.getAsBoolean() && !slotClosed
                        && !invalidated && freshness.displayGen() == expectedDisplayGen) {
                    drainLatestImage(source, expectedW, expectedH, monoNs);
                    long rem = deadlineMs - monoMs.getAsLong();
                    synchronized (frameMonitor) {
                        seqSnap = latestSeq;
                        imgTsSnap = latestImageTsNs;
                        acqNsSnap = latestAcquireStartNs;
                        fGenSnap = latestDisplayGen;
                        if (seqSnap > 0L || rem <= 0L || isGlobalClosed.getAsBoolean()
                                || slotClosed || invalidated
                                || freshness.displayGen() != expectedDisplayGen) {
                            break;
                        }
                        try {
                            frameMonitor.wait(Math.min(rem, 50L));
                        } catch (InterruptedException e) {
                            Thread.currentThread().interrupt();
                            rearmIfLive(isGlobalClosed, expectedDisplayGen, monoMs, ttlMs, scheduler);
                            return null;
                        }
                        seqSnap = latestSeq;
                        imgTsSnap = latestImageTsNs;
                        acqNsSnap = latestAcquireStartNs;
                        fGenSnap = latestDisplayGen;
                    }
                }
                if (seqSnap == 0L || isGlobalClosed.getAsBoolean() || slotClosed
                        || invalidated || freshness.displayGen() != expectedDisplayGen) {
                    teardownPoolLocked.run();
                    return null;
                }
            }

            if (!freshness.isFrameFresh(seqSnap, imgTsSnap, acqNsSnap, fGenSnap, expectedDisplayGen)) {
                long deadlineMs = monoMs.getAsLong() + mutationWaitMs;
                while (!isGlobalClosed.getAsBoolean() && !slotClosed && !invalidated
                        && freshness.displayGen() == expectedDisplayGen) {
                    drainLatestImage(source, expectedW, expectedH, monoNs);
                    long rem = deadlineMs - monoMs.getAsLong();
                    synchronized (frameMonitor) {
                        seqSnap = latestSeq;
                        imgTsSnap = latestImageTsNs;
                        acqNsSnap = latestAcquireStartNs;
                        fGenSnap = latestDisplayGen;
                        if (freshness.isFrameFresh(seqSnap, imgTsSnap, acqNsSnap, fGenSnap, expectedDisplayGen)
                                || rem <= 0L || isGlobalClosed.getAsBoolean() || slotClosed
                                || invalidated || freshness.displayGen() != expectedDisplayGen) {
                            break;
                        }
                        try {
                            frameMonitor.wait(Math.min(rem, 16L));
                        } catch (InterruptedException e) {
                            Thread.currentThread().interrupt();
                            rearmIfLive(isGlobalClosed, expectedDisplayGen, monoMs, ttlMs, scheduler);
                            return null;
                        }
                        seqSnap = latestSeq;
                        imgTsSnap = latestImageTsNs;
                        acqNsSnap = latestAcquireStartNs;
                        fGenSnap = latestDisplayGen;
                    }
                }
                if (isGlobalClosed.getAsBoolean() || slotClosed || invalidated
                        || freshness.displayGen() != expectedDisplayGen) {
                    teardownPoolLocked.run();
                    return null;
                }
                if (!freshness.isFrameFresh(seqSnap, imgTsSnap, acqNsSnap, fGenSnap, expectedDisplayGen)) {
                    rearmIfLive(isGlobalClosed, expectedDisplayGen, monoMs, ttlMs, scheduler);
                    return null;
                }
            }

            boolean needTeardown = false;
            boolean stale = false;
            byte[] rgba = null;
            synchronized (frameMonitor) {
                if (isGlobalClosed.getAsBoolean() || slotClosed || invalidated
                        || freshness.displayGen() != expectedDisplayGen) {
                    needTeardown = true;
                } else if (latestSeq == 0L || latestBuf == null
                        || !freshness.isFrameFresh(latestSeq, latestImageTsNs,
                                latestAcquireStartNs, latestDisplayGen, expectedDisplayGen)) {
                    stale = true;
                } else {
                    rgba = latestBuf;
                    pinnedBuf = rgba;
                }
            }
            if (needTeardown) {
                teardownPoolLocked.run();
                return null;
            }
            if (stale) {
                rearmIfLive(isGlobalClosed, expectedDisplayGen, monoMs, ttlMs, scheduler);
                return null;
            }

            R encoded;
            try {
                encoded = encoder.encode(rgba);
            } finally {
                synchronized (frameMonitor) {
                    pinnedBuf = null;
                }
                if (isGlobalClosed.getAsBoolean() || slotClosed || invalidated
                        || freshness.displayGen() != expectedDisplayGen) {
                    teardownPoolLocked.run();
                } else {
                    rearmIfLive(isGlobalClosed, expectedDisplayGen, monoMs, ttlMs, scheduler);
                }
            }
            if (isGlobalClosed.getAsBoolean() || slotClosed || invalidated
                    || freshness.displayGen() != expectedDisplayGen) {
                teardownPoolLocked.run();
                return null;
            }
            return encoded;
        }

        private void rearmIfLive(BooleanSupplier isGlobalClosed, long expectedDisplayGen,
                                 LongSupplier monoMs, long ttlMs, IdleScheduler scheduler) {
            if (!isGlobalClosed.getAsBoolean() && !slotClosed && !invalidated
                    && freshness.displayGen() == expectedDisplayGen) {
                lastUsedMonoMs = monoMs.getAsLong();
                if (scheduler != null) {
                    scheduler.schedule(ttlMs);
                }
            }
        }
    }

    // ---------- Phase 4: Live Android push event stream helpers ----------

    public static final class CrashMonitorDecision {
        public final boolean shouldRestart;
        public final long backoffMs;
        public final int nextConsecutiveFailures;
        public final boolean terminalFailure;

        CrashMonitorDecision(boolean shouldRestart, long backoffMs,
                             int nextConsecutiveFailures, boolean terminalFailure) {
            this.shouldRestart = shouldRestart;
            this.backoffMs = backoffMs;
            this.nextConsecutiveFailures = nextConsecutiveFailures;
            this.terminalFailure = terminalFailure;
        }
    }

    public static CrashMonitorDecision decideCrashMonitorRestart(
            boolean shuttingDown,
            int subscribers,
            boolean genMatches,
            boolean interrupted,
            long runDurationMs,
            int consecutiveFailures,
            int maxRestarts,
            long baseBackoffMs,
            long maxBackoffMs,
            long healthyRunMs) {
        if (shuttingDown || subscribers <= 0 || !genMatches || interrupted) {
            return new CrashMonitorDecision(false, 0L, 0, false);
        }
        int baseFailures = (runDurationMs >= healthyRunMs) ? 0 : Math.max(0, consecutiveFailures);
        int failures = baseFailures + 1;
        if (failures > Math.max(0, maxRestarts)) {
            return new CrashMonitorDecision(false, 0L, failures, true);
        }
        long delay = Math.max(0L, baseBackoffMs);
        long cap = Math.max(0L, maxBackoffMs);
        for (int i = 1; i < failures && delay < cap; i++) {
            delay = (delay > cap / 2L) ? cap : (delay * 2L);
        }
        if (delay > cap) {
            delay = cap;
        }
        return new CrashMonitorDecision(true, delay, failures, false);
    }

    public static Object requireDisplayListener(Object listener) {
        if (listener == null) {
            throw new IllegalStateException("display listener unavailable");
        }
        return listener;
    }

    public static boolean handleUiAutoDisconnectForStreams(
            boolean shuttingDown,
            boolean hasUiAutoSubscribers,
            BooleanSupplier reattach,
            Runnable closeAffectedStreams) {
        if (shuttingDown || !hasUiAutoSubscribers) {
            return true;
        }
        boolean ok;
        try {
            ok = reattach != null && reattach.getAsBoolean();
        } catch (Throwable ignored) {
            ok = false;
        }
        if (!ok && closeAffectedStreams != null) {
            closeAffectedStreams.run();
        }
        return ok;
    }

    public static boolean isToastEvent(boolean isNotificationStateChanged, String className,
                                       boolean parcelableIsNotification) {
        if (!isNotificationStateChanged || parcelableIsNotification || className == null) {
            return false;
        }
        return className.equals("android.widget.Toast")
                || className.equals("android.widget.Toast$TN")
                || className.equals("Toast")
                || className.equals("Toast$TN")
                || className.endsWith(".Toast")
                || className.endsWith(".Toast$TN");
    }

    public static String extractSafeEventSummary(boolean isPassword, String joinedText,
                                                 String contentDescription) {
        if (isPassword) {
            return "";
        }
        if (joinedText != null && !joinedText.isEmpty()) {
            return joinedText;
        }
        return contentDescription != null ? contentDescription : "";
    }

    public static final class StreamEventsReq {
        public final List<String> kinds;
        public final int maxQueue;
        private final Set<String> kindSet;

        StreamEventsReq(List<String> kinds, int maxQueue) {
            this.kinds = Collections.unmodifiableList(new ArrayList<>(kinds));
            this.kindSet = Collections.unmodifiableSet(new HashSet<>(kinds));
            this.maxQueue = maxQueue;
        }

        public boolean wants(String kind) {
            return kind != null && kindSet.contains(kind);
        }

        public boolean needsUiAutomation() {
            return kindSet.contains("activity")
                    || kindSet.contains("toast")
                    || kindSet.contains("focus");
        }
    }

    public static StreamEventsReq parseStreamEventsReq(byte[] body) {
        Map<String, Object> obj = parseJsonObject(body, true, MAX_RPC_JSON_BYTES);
        requireAllowedKeys(obj, "events", "kinds", "max_queue");
        List<String> kinds;
        if (!obj.containsKey("kinds") || obj.get("kinds") == null) {
            kinds = ALL_EVENT_KINDS;
        } else {
            Object rawKinds = obj.get("kinds");
            if (!(rawKinds instanceof List<?>)) {
                throw new IllegalArgumentException("field kinds must be an array of strings");
            }
            List<?> list = (List<?>) rawKinds;
            if (list.isEmpty()) {
                kinds = ALL_EVENT_KINDS;
            } else {
                Set<String> seen = new HashSet<>();
                for (Object entry : list) {
                    if (!(entry instanceof String)) {
                        throw new IllegalArgumentException("field kinds entries must be strings");
                    }
                    String k = (String) entry;
                    if (!VALID_SUBSCRIBED_EVENT_KINDS.contains(k)) {
                        throw new IllegalArgumentException("unknown event kind: " + k);
                    }
                    seen.add(k);
                }
                List<String> canonical = new ArrayList<>(seen.size());
                for (String k : ALL_EVENT_KINDS) {
                    if (seen.contains(k)) {
                        canonical.add(k);
                    }
                }
                kinds = canonical;
            }
        }
        int maxQueue = getOptionalInt(obj, "max_queue", DEFAULT_EVENT_MAX_QUEUE);
        if (maxQueue < 1 || maxQueue > MAX_EVENT_QUEUE) {
            throw new IllegalArgumentException("max_queue must be in 1.." + MAX_EVENT_QUEUE);
        }
        return new StreamEventsReq(kinds, maxQueue);
    }

    public static final class StreamEventItem {
        public final long tsMs;
        public final String kind;
        public final String pkg;
        public final String activity;
        public final String summary;

        public StreamEventItem(long tsMs, String kind, String pkg, String activity, String summary) {
            this.tsMs = tsMs;
            this.kind = kind != null ? kind : "";
            this.pkg = pkg != null ? pkg : "";
            this.activity = activity != null ? activity : "";
            this.summary = summary != null ? summary : "";
        }
    }

    /**
     * Thread-safe bounded FIFO event queue that drops the oldest item on overflow and wakes
     * blocked pollers immediately on enqueue or close.
     */
    public static final class EventStreamQueue {
        private final Object lock = new Object();
        private final int capacity;
        private final ArrayDeque<StreamEventItem> queue;
        private long dropped;
        private boolean closed;

        public EventStreamQueue(int capacity) {
            if (capacity < 1 || capacity > MAX_EVENT_QUEUE) {
                throw new IllegalArgumentException("event queue capacity must be in 1.." + MAX_EVENT_QUEUE);
            }
            this.capacity = capacity;
            this.queue = new ArrayDeque<>(Math.min(capacity, 64));
        }

        public boolean offer(long tsMs, String kind, String pkg, String activity, String summary) {
            StreamEventItem item = new StreamEventItem(tsMs, kind, pkg, activity, summary);
            synchronized (lock) {
                if (closed) {
                    return false;
                }
                if (queue.size() >= capacity) {
                    queue.removeFirst();
                    dropped++;
                }
                queue.addLast(item);
                lock.notifyAll();
                return true;
            }
        }

        public StreamEventItem pollWait(long timeoutMs) {
            synchronized (lock) {
                if (!queue.isEmpty()) {
                    return queue.removeFirst();
                }
                if (closed || timeoutMs <= 0L) {
                    return null;
                }
                long deadlineNs = System.nanoTime() + timeoutMs * 1_000_000L;
                while (queue.isEmpty() && !closed) {
                    long remNs = deadlineNs - System.nanoTime();
                    if (remNs <= 0L) {
                        return null;
                    }
                    long waitMs = Math.max(1L, (remNs + 999_999L) / 1_000_000L);
                    try {
                        lock.wait(waitMs);
                    } catch (InterruptedException e) {
                        Thread.currentThread().interrupt();
                        return null;
                    }
                }
                return queue.isEmpty() ? null : queue.removeFirst();
            }
        }

        public long droppedCount() {
            synchronized (lock) {
                return dropped;
            }
        }

        public int size() {
            synchronized (lock) {
                return queue.size();
            }
        }

        public boolean isClosed() {
            synchronized (lock) {
                return closed;
            }
        }

        public void close() {
            synchronized (lock) {
                if (closed) {
                    return;
                }
                closed = true;
                queue.clear();
                lock.notifyAll();
            }
        }
    }

    private static String stripSingleLineControlsAndTruncate(String raw, int maxChars) {
        if (raw == null || raw.isEmpty() || maxChars <= 0) {
            return "";
        }
        StringBuilder sb = new StringBuilder(Math.min(raw.length(), maxChars));
        for (int i = 0; i < raw.length() && sb.length() < maxChars; i++) {
            char c = raw.charAt(i);
            if (c == '\r' || c == '\n' || c == '\t') {
                if (sb.length() > 0 && sb.charAt(sb.length() - 1) != ' ') {
                    sb.append(' ');
                }
            } else if (c >= 0x20 && c != 0x7F) {
                if (Character.isHighSurrogate(c)) {
                    if (sb.length() + 2 > maxChars || i + 1 >= raw.length()
                            || !Character.isLowSurrogate(raw.charAt(i + 1))) {
                        break;
                    }
                    sb.append(c);
                    sb.append(raw.charAt(++i));
                } else if (!Character.isLowSurrogate(c)) {
                    sb.append(c);
                }
            }
        }
        int end = sb.length();
        while (end > 0 && sb.charAt(end - 1) == ' ') {
            end--;
        }
        return end == sb.length() ? sb.toString() : sb.substring(0, end);
    }

    public static String sanitizeEventSummary(String raw) {
        if (raw == null || raw.isEmpty()) {
            return "";
        }
        String normalized = stripSingleLineControlsAndTruncate(redactLogLine(raw), MAX_EVENT_SUMMARY_CHARS);
        return normalized;
    }

    public static String formatStreamEventsAckJson(List<String> kinds) {
        StringBuilder sb = new StringBuilder(96);
        sb.append("{\"ok\":true,\"subscribed\":true,\"kinds\":[");
        if (kinds != null) {
            for (int i = 0; i < kinds.size(); i++) {
                if (i > 0) {
                    sb.append(',');
                }
                sb.append('"').append(escapeJsonString(kinds.get(i))).append('"');
            }
        }
        sb.append("]}");
        return sb.toString();
    }

    public static String formatStreamEventJson(long seq, long tsMs, String kind,
                                               String pkg, String activity,
                                               String summary, long dropped) {
        if (kind == null || !VALID_WIRE_EVENT_KINDS.contains(kind)) {
            throw new IllegalArgumentException("invalid wire event kind: " + kind);
        }
        String safePkg = stripSingleLineControlsAndTruncate(pkg, MAX_EVENT_FIELD_CHARS);
        String safeAct = stripSingleLineControlsAndTruncate(activity, MAX_EVENT_FIELD_CHARS);
        String safeSummary = sanitizeEventSummary(summary);
        long safeDropped = Math.max(0L, dropped);
        String json = "{\"seq\":" + seq
                + ",\"ts_ms\":" + tsMs
                + ",\"kind\":\"" + kind
                + "\",\"package\":\"" + escapeJsonString(safePkg)
                + "\",\"activity\":\"" + escapeJsonString(safeAct)
                + "\",\"summary\":\"" + escapeJsonString(safeSummary)
                + "\",\"dropped\":" + safeDropped + "}";
        if (json.getBytes(StandardCharsets.UTF_8).length > MAX_EVENT_JSON_BYTES) {
            throw new IllegalStateException("serialized event exceeds " + MAX_EVENT_JSON_BYTES + " bytes");
        }
        return json;
    }

    /**
     * Parses a {@code logcat -b crash -v brief} line into {@code [package, redactedSummary]},
     * returning {@code null} for banner headers, blank lines, and pure stack-trace frame noise.
     */
    public static String[] parseCrashLogcatLine(String line) {
        if (line == null) {
            return null;
        }
        String trimmed = line.trim();
        if (trimmed.isEmpty() || trimmed.startsWith("---------")) {
            return null;
        }
        String body = trimmed;
        int colonIdx = trimmed.indexOf("): ");
        if (colonIdx > 0 && colonIdx + 3 <= trimmed.length()) {
            body = trimmed.substring(colonIdx + 3).trim();
        }
        if (body.isEmpty() || body.startsWith("at ") || CRASH_MORE_PATTERN.matcher(body).matches()) {
            return null;
        }
        String pkg = "";
        Matcher pm = CRASH_PROCESS_PATTERN.matcher(body);
        if (pm.find()) {
            pkg = pm.group(1);
        } else {
            Matcher am = CRASH_ANR_PATTERN.matcher(body);
            if (am.find()) {
                pkg = am.group(1);
            } else {
                Matcher cm = CRASH_CMDLINE_PATTERN.matcher(body);
                if (cm.find()) {
                    pkg = cm.group(1);
                }
            }
        }
        String summary = sanitizeEventSummary(trimmed);
        if (summary.isEmpty()) {
            return null;
        }
        return new String[]{pkg, summary};
    }

    private static final char[] BASE64_ALPHABET =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/".toCharArray();

    /**
     * Pure RFC 4648 standard Base64 encoder (no line wraps, {@code =} padded).
     */
    public static String encodeBase64(byte[] data) {
        if (data == null || data.length == 0) {
            return "";
        }
        return encodeBase64(data, 0, data.length);
    }

    public static String encodeBase64(byte[] data, int off, int len) {
        if (data == null || len == 0) {
            return "";
        }
        if (off < 0 || len < 0 || off > data.length || len > data.length - off) {
            throw new IllegalArgumentException("Base64 slice out of bounds");
        }
        int outLen = ((len + 2) / 3) * 4;
        char[] out = new char[outLen];
        int i = off;
        int end = off + len;
        int o = 0;
        while (i + 3 <= end) {
            int n = ((data[i] & 0xFF) << 16)
                    | ((data[i + 1] & 0xFF) << 8)
                    | (data[i + 2] & 0xFF);
            out[o++] = BASE64_ALPHABET[(n >>> 18) & 0x3F];
            out[o++] = BASE64_ALPHABET[(n >>> 12) & 0x3F];
            out[o++] = BASE64_ALPHABET[(n >>> 6) & 0x3F];
            out[o++] = BASE64_ALPHABET[n & 0x3F];
            i += 3;
        }
        int rem = end - i;
        if (rem == 1) {
            int n = (data[i] & 0xFF) << 16;
            out[o++] = BASE64_ALPHABET[(n >>> 18) & 0x3F];
            out[o++] = BASE64_ALPHABET[(n >>> 12) & 0x3F];
            out[o++] = '=';
            out[o] = '=';
        } else if (rem == 2) {
            int n = ((data[i] & 0xFF) << 16) | ((data[i + 1] & 0xFF) << 8);
            out[o++] = BASE64_ALPHABET[(n >>> 18) & 0x3F];
            out[o++] = BASE64_ALPHABET[(n >>> 12) & 0x3F];
            out[o++] = BASE64_ALPHABET[(n >>> 6) & 0x3F];
            out[o] = '=';
        }
        return new String(out);
    }

    public static Map<String, Object> parseJsonObject(byte[] body, boolean allowEmpty) {
        return parseJsonObject(body, allowEmpty, MAX_RPC_JSON_BYTES);
    }

    public static Map<String, Object> parseJsonObject(byte[] body, boolean allowEmpty, int maxBytes) {
        if (body == null || body.length == 0) {
            if (allowEmpty) {
                return new LinkedHashMap<>();
            }
            throw new IllegalArgumentException("JSON object body required");
        }
        if (body.length > maxBytes) {
            throw new IllegalArgumentException("JSON body exceeds " + maxBytes + " bytes");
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

    private static long getOptionalLong(Map<String, Object> obj, String key, long defaultVal) {
        if (!obj.containsKey(key) || obj.get(key) == null) {
            return defaultVal;
        }
        Object v = obj.get(key);
        if (!(v instanceof Long)) {
            throw new IllegalArgumentException("field " + key + " must be an integer");
        }
        return (Long) v;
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

    private static String getOptionalNullableString(Map<String, Object> obj, String key, String label) {
        if (!obj.containsKey(key) || obj.get(key) == null) {
            return null;
        }
        Object v = obj.get(key);
        if (!(v instanceof String)) {
            throw new IllegalArgumentException("field " + label + " must be a string");
        }
        return (String) v;
    }

    private static Boolean getOptionalNullableBool(Map<String, Object> obj, String key, String label) {
        if (!obj.containsKey(key) || obj.get(key) == null) {
            return null;
        }
        Object v = obj.get(key);
        if (!(v instanceof Boolean)) {
            throw new IllegalArgumentException("field " + label + " must be a boolean");
        }
        return (Boolean) v;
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
