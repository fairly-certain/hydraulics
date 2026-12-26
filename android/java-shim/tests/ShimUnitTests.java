// SPDX-License-Identifier: Apache-2.0

/**
 * Pure JVM unit tests for hydraulics Android shim logic (zero Android SDK / JUnit deps).
 * Covers:
 *   1. Read-before-write settings guard integer parsing ({@code Server.parseIntOrNull}).
 *   2. Inverse affine touch/scroll mapping ({@code BinderCallbacks.mapPoint} formula).
 *   3. Codec alignment fallback vs confirmed caching state machine (M9).
 */
public final class ShimUnitTests {

    private static final double BOUNDS_EPS_PX = 1e-3;
    private static final double TOL = 1e-4;
    private static final int DEFAULT_CODEC_ALIGNMENT_FALLBACK = 8;

    private static int passed;

    private ShimUnitTests() {}

    public static void main(String[] args) {
        testParseIntOrNull();
        testInverseAffineTouchTransform();
        testAlignmentCachingStateMachine();
        System.out.println("ShimUnitTests: " + passed + " checks passed");
    }

    // ---------- Reference implementations mirroring Server.java / BinderCallbacks.java / VideoAudioBridge.java ----------

    private static Integer parseIntOrNull(String s) {
        if (s == null || s.isEmpty()) { return null; }
        try { return Integer.parseInt(s.trim()); } catch (NumberFormatException e) { return null; }
    }

    private static boolean mapPoint(int x, int y, int screenW, int screenH, int dstW, int dstH,
                                    float[] m, float[] out) {
        if (screenW <= 0 || screenH <= 0) { return false; }
        if (m == null) {
            out[0] = (screenW > 0 && dstW > 0 && screenW != dstW) ? ((float) x * dstW / screenW) : x;
            out[1] = (screenH > 0 && dstH > 0 && screenH != dstH) ? ((float) y * dstH / screenH) : y;
            return true;
        }
        if (dstW <= 0 || dstH <= 0) { return false; }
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

    // Column-major 4x4 affine helpers matching gl_filter.blood conventions (bottom-left UV space).
    private static float[] matIdentity() {
        return new float[]{
            1f, 0f, 0f, 0f,
            0f, 1f, 0f, 0f,
            0f, 0f, 1f, 0f,
            0f, 0f, 0f, 1f,
        };
    }

    private static float[] matMul(float[] a, float[] b) {
        float[] out = new float[16];
        for (int col = 0; col < 4; col++) {
            int c4 = col * 4;
            for (int row = 0; row < 4; row++) {
                out[c4 + row] = a[row] * b[c4]
                        + a[4 + row] * b[c4 + 1]
                        + a[8 + row] * b[c4 + 2]
                        + a[12 + row] * b[c4 + 3];
            }
        }
        return out;
    }

    private static float[] matCrop(int dstW, int dstH, int cropX, int cropY, int cropW, int cropH) {
        float sx = (float) cropW / dstW;
        float sy = (float) cropH / dstH;
        float tx = (float) cropX / dstW;
        float ty = (float) (dstH - cropY - cropH) / dstH;
        return new float[]{
            sx, 0f, 0f, 0f,
            0f, sy, 0f, 0f,
            0f, 0f, 1f, 0f,
            tx, ty, 0f, 1f,
        };
    }

    private static float[] matOrthoRotateCcw(int turns) {
        switch (turns & 3) {
            case 1: return new float[]{0f, 1f, 0f, 0f, -1f, 0f, 0f, 0f, 0f, 0f, 1f, 0f, 1f, 0f, 0f, 1f};
            case 2: return new float[]{-1f, 0f, 0f, 0f, 0f, -1f, 0f, 0f, 0f, 0f, 1f, 0f, 1f, 1f, 0f, 1f};
            case 3: return new float[]{0f, -1f, 0f, 0f, 1f, 0f, 0f, 0f, 0f, 0f, 1f, 0f, 0f, 1f, 0f, 1f};
            default: return matIdentity();
        }
    }

    private static float[] matFlipX() {
        return new float[]{
            -1f, 0f, 0f, 0f,
            0f, 1f, 0f, 0f,
            0f, 0f, 1f, 0f,
            1f, 0f, 0f, 1f,
        };
    }

    private static float[] matFlipY() {
        return new float[]{
            1f, 0f, 0f, 0f,
            0f, -1f, 0f, 0f,
            0f, 0f, 1f, 0f,
            0f, 1f, 0f, 1f,
        };
    }

    private static float[] matRotateAroundCenter(double deg) {
        double rad = Math.toRadians(deg);
        float c = (float) Math.cos(rad);
        float s = (float) Math.sin(rad);
        float[] toOrigin = new float[]{1f, 0f, 0f, 0f, 0f, 1f, 0f, 0f, 0f, 0f, 1f, 0f, -0.5f, -0.5f, 0f, 1f};
        float[] rot = new float[]{c, s, 0f, 0f, -s, c, 0f, 0f, 0f, 0f, 1f, 0f, 0f, 0f, 0f, 1f};
        float[] back = new float[]{1f, 0f, 0f, 0f, 0f, 1f, 0f, 0f, 0f, 0f, 1f, 0f, 0.5f, 0.5f, 0f, 1f};
        return matMul(back, matMul(rot, toOrigin));
    }

    @FunctionalInterface
    private interface AlignmentProbe {
        Integer query();
    }

    private static final class AlignmentState {
        final int minSizeAlignment;
        final boolean ignoreVideoEncoderConstraints;
        volatile int cachedVideoAlignment;

        AlignmentState(int minSizeAlignment, boolean ignoreVideoEncoderConstraints) {
            this.minSizeAlignment = minSizeAlignment;
            this.ignoreVideoEncoderConstraints = ignoreVideoEncoderConstraints;
        }

        int resolve(AlignmentProbe probe) {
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
                } catch (Throwable t) {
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

    // ---------- Tests ----------

    private static void testParseIntOrNull() {
        assertEquals(Integer.valueOf(0), parseIntOrNull("0"), "parse 0");
        assertEquals(Integer.valueOf(1), parseIntOrNull("1"), "parse 1");
        assertEquals(Integer.valueOf(42), parseIntOrNull("  42\t"), "parse trimmed 42");
        assertEquals(Integer.valueOf(30000), parseIntOrNull("30000"), "parse 30000");
        assertEquals(Integer.valueOf(-5), parseIntOrNull("-5"), "parse -5");

        assertNull(parseIntOrNull(null), "reject null");
        assertNull(parseIntOrNull(""), "reject empty");
        assertNull(parseIntOrNull("   "), "reject whitespace");
        assertNull(parseIntOrNull("null"), "reject literal null");
        assertNull(parseIntOrNull("abc"), "reject garbage");
        assertNull(parseIntOrNull("12.5"), "reject decimal");
        assertNull(parseIntOrNull("999999999999"), "reject overflow");
    }

    private static void testInverseAffineTouchTransform() {
        float[] out = new float[2];

        // Null matrix: identity and scaled coordinate mapping.
        assertTrue(mapPoint(100, 200, 1080, 2400, 1080, 2400, null, out), "null mat identity ok");
        assertNear(100.0, out[0], "null mat identity x");
        assertNear(200.0, out[1], "null mat identity y");
        assertTrue(mapPoint(270, 600, 540, 1200, 1080, 2400, null, out), "null mat scaled ok");
        assertNear(540.0, out[0], "null mat scaled x");
        assertNear(1200.0, out[1], "null mat scaled y");
        assertFalse(mapPoint(10, 20, 0, 1200, 1080, 2400, null, out), "zero screenW rejected");

        // Explicit identity matrix.
        float[] id = matIdentity();
        assertTrue(mapPoint(540, 1200, 1080, 2400, 1080, 2400, id, out), "identity center ok");
        assertNear(540.0, out[0], "identity center x");
        assertNear(1200.0, out[1], "identity center y");
        assertFalse(mapPoint(1200, 100, 1080, 2400, 1080, 2400, id, out), "out of bounds rejected");

        // Crop offset (100, 200), size (600, 800) inside 1080x2400 display.
        float[] crop = matCrop(1080, 2400, 100, 200, 600, 800);
        assertTrue(mapPoint(0, 0, 600, 800, 1080, 2400, crop, out), "crop top-left ok");
        assertNear(100.0, out[0], "crop top-left x");
        assertNear(200.0, out[1], "crop top-left y");
        assertTrue(mapPoint(600, 800, 600, 800, 1080, 2400, crop, out), "crop bottom-right ok");
        assertNear(700.0, out[0], "crop bottom-right x");
        assertNear(1000.0, out[1], "crop bottom-right y");
        assertTrue(mapPoint(300, 400, 600, 800, 1080, 2400, crop, out), "crop center ok");
        assertNear(400.0, out[0], "crop center x");
        assertNear(600.0, out[1], "crop center y");

        // 90, 180, 270 degree rotations (top-left pixel (0, 0) in video space).
        float[] r90 = matOrthoRotateCcw(1);
        assertTrue(mapPoint(0, 0, 1000, 1000, 1000, 1000, r90, out), "rot90 top-left ok");
        assertNear(0.0, out[0], "rot90 top-left x");
        assertNear(1000.0, out[1], "rot90 top-left y");

        float[] r180 = matOrthoRotateCcw(2);
        assertTrue(mapPoint(0, 0, 1000, 1000, 1000, 1000, r180, out), "rot180 top-left ok");
        assertNear(1000.0, out[0], "rot180 top-left x");
        assertNear(1000.0, out[1], "rot180 top-left y");

        float[] r270 = matOrthoRotateCcw(3);
        assertTrue(mapPoint(0, 0, 1000, 1000, 1000, 1000, r270, out), "rot270 top-left ok");
        assertNear(1000.0, out[0], "rot270 top-left x");
        assertNear(0.0, out[1], "rot270 top-left y");

        // Horizontal and vertical flips.
        float[] fx = matFlipX();
        assertTrue(mapPoint(200, 300, 1000, 1000, 1000, 1000, fx, out), "flipX ok");
        assertNear(800.0, out[0], "flipX x");
        assertNear(300.0, out[1], "flipX y");

        float[] fy = matFlipY();
        assertTrue(mapPoint(200, 300, 1000, 1000, 1000, 1000, fy, out), "flipY ok");
        assertNear(200.0, out[0], "flipY x");
        assertNear(700.0, out[1], "flipY y");

        // Arbitrary 15-degree rotation around center: center fixed, +15 deg forward then -15 deg inverse round-trips.
        float[] rot15 = matRotateAroundCenter(15.0);
        assertTrue(mapPoint(500, 500, 1000, 1000, 1000, 1000, rot15, out), "rot15 center ok");
        assertNear(500.0, out[0], "rot15 center x");
        assertNear(500.0, out[1], "rot15 center y");

        float[] rotNeg15 = matRotateAroundCenter(-15.0);
        float[] roundTrip = matMul(rotNeg15, rot15);
        assertTrue(mapPoint(620, 410, 1000, 1000, 1000, 1000, roundTrip, out), "rot15 round-trip ok");
        assertNear(620.0, out[0], "rot15 round-trip x");
        assertNear(410.0, out[1], "rot15 round-trip y");

        // 15-degree rotated interior point matches analytic expectation in top-left screen coords.
        assertTrue(mapPoint(700, 500, 1000, 1000, 1000, 1000, rot15, out), "rot15 offset point ok");
        double expectedX = 500.0 + 200.0 * Math.cos(Math.toRadians(15.0));
        double expectedY = 500.0 - 200.0 * Math.sin(Math.toRadians(15.0));
        assertNear(expectedX, out[0], "rot15 offset x");
        assertNear(expectedY, out[1], "rot15 offset y");
    }

    private static void testAlignmentCachingStateMachine() {
        // M9: transient exception returns fallback 8px WITHOUT poisoning cachedVideoAlignment.
        int[] calls = new int[1];
        AlignmentState state = new AlignmentState(2, false);
        int first = state.resolve(() -> {
            calls[0]++;
            throw new RuntimeException("transient MediaCodecList failure");
        });
        assertEquals(8, first, "transient failure returns 8px fallback");
        assertEquals(0, state.cachedVideoAlignment, "transient failure must NOT cache fallback");
        assertEquals(1, calls[0], "first lookup invoked probe");

        // Second call retries and discovers real alignment 16px, caching it.
        int second = state.resolve(() -> {
            calls[0]++;
            return 16;
        });
        assertEquals(16, second, "retry discovers confirmed 16px alignment");
        assertEquals(16, state.cachedVideoAlignment, "confirmed alignment is cached");
        assertEquals(2, calls[0], "second lookup invoked probe");

        // Third call returns cached 16px without re-invoking probe.
        int third = state.resolve(() -> {
            calls[0]++;
            throw new AssertionError("probe must not be called once confirmed alignment is cached");
        });
        assertEquals(16, third, "cached alignment reused");
        assertEquals(2, calls[0], "probe not re-invoked after cache hit");

        // minSizeAlignment overrides smaller codec alignment.
        AlignmentState minOverride = new AlignmentState(32, false);
        assertEquals(32, minOverride.resolve(() -> 16), "minSizeAlignment wins when larger");
        assertEquals(32, minOverride.cachedVideoAlignment, "effective alignment cached");

        // Completed scan returning fallback 8px caches normally.
        AlignmentState confirmedFallback = new AlignmentState(1, false);
        assertEquals(8, confirmedFallback.resolve(() -> DEFAULT_CODEC_ALIGNMENT_FALLBACK), "confirmed fallback returned");
        assertEquals(8, confirmedFallback.cachedVideoAlignment, "confirmed fallback cached");

        // ignoreVideoEncoderConstraints bypasses probe completely and caches minAlign.
        AlignmentState ignored = new AlignmentState(4, true);
        int val = ignored.resolve(() -> {
            throw new AssertionError("probe must not run when constraints ignored");
        });
        assertEquals(4, val, "ignored constraints use minSizeAlignment");
        assertEquals(4, ignored.cachedVideoAlignment, "ignored constraints cached");
    }

    // ---------- Minimal assertion helpers ----------

    private static void assertTrue(boolean cond, String msg) {
        if (!cond) { throw new AssertionError("FAILED: " + msg); }
        passed++;
    }

    private static void assertFalse(boolean cond, String msg) {
        assertTrue(!cond, msg);
    }

    private static void assertNull(Object val, String msg) {
        if (val != null) { throw new AssertionError("FAILED: " + msg + " (got " + val + ")"); }
        passed++;
    }

    private static void assertEquals(Object expected, Object actual, String msg) {
        if (!expected.equals(actual)) {
            throw new AssertionError("FAILED: " + msg + " (expected=" + expected + ", actual=" + actual + ")");
        }
        passed++;
    }

    private static void assertEquals(int expected, int actual, String msg) {
        if (expected != actual) {
            throw new AssertionError("FAILED: " + msg + " (expected=" + expected + ", actual=" + actual + ")");
        }
        passed++;
    }

    private static void assertNear(double expected, double actual, String msg) {
        if (Math.abs(expected - actual) > TOL) {
            throw new AssertionError("FAILED: " + msg + " (expected=" + expected + ", actual=" + actual + ")");
        }
        passed++;
    }
}
