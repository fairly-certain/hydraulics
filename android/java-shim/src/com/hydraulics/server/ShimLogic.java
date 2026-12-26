// SPDX-License-Identifier: Apache-2.0
package com.hydraulics.server;

/**
 * Pure zero-Android-dependency production helpers shared by {@code Server},
 * {@code BinderCallbacks}, {@code VideoAudioBridge}, and JVM {@code ShimUnitTests}.
 */
public final class ShimLogic {

    public static final double BOUNDS_EPS_PX = 1e-3;
    public static final int DEFAULT_CODEC_ALIGNMENT_FALLBACK = 8;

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
     * Decides whether JAR unlinking should be deferred to the cleanup watchdog child.
     */
    public static boolean shouldDeferJarUnlink(boolean cleanupEnabled, boolean needsImeWatchdog, boolean keepJar) {
        return cleanupEnabled && needsImeWatchdog && !keepJar;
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
     * Decides whether to unlink {@code serverPath} immediately on startup after watchdog creation
     * failed with deferred unlink requested (never at shutdown, avoiding racing replacement JARs).
     */
    public static boolean shouldImmediateUnlinkOnWatchdogFailure(boolean cleanupEnabled, boolean keepJar,
                                                                 boolean deferJarUnlink, long wdHandle,
                                                                 String serverPath) {
        return cleanupEnabled && !keepJar && deferJarUnlink && wdHandle == 0
                && serverPath != null && !serverPath.isEmpty();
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
}
