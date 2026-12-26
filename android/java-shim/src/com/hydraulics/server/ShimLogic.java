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
