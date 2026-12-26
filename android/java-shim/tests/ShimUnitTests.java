// SPDX-License-Identifier: Apache-2.0

import com.hydraulics.server.ShimLogic;

/**
 * Pure JVM unit tests against real production {@link ShimLogic} helpers (zero Android SDK / JUnit deps).
 * Covers:
 *   1. Read-before-write settings guard integer parsing ({@code ShimLogic.parseIntOrNull}).
 *   2. Inverse affine touch/scroll mapping ({@code ShimLogic.mapPoint}).
 *   3. Codec alignment fallback vs confirmed caching state machine ({@code ShimLogic.AlignmentCache}, M9).
 */
public final class ShimUnitTests {

    private static final double TOL = 1e-4;

    private static int passed;

    private ShimUnitTests() {}

    public static void main(String[] args) {
        testParseIntOrNull();
        testParseImeCleanupArgs();
        testImeAndWatchdogPolicyHelpers();
        testInverseAffineTouchTransform();
        testAlignmentCachingStateMachine();
        System.out.println("ShimUnitTests: " + passed + " checks passed");
    }

    // ---------- Column-major 4x4 affine builders matching gl_filter.blood conventions ----------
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

    // ---------- Tests ----------

    private static void testParseIntOrNull() {
        assertEquals(Integer.valueOf(0), ShimLogic.parseIntOrNull("0"), "parse 0");
        assertEquals(Integer.valueOf(1), ShimLogic.parseIntOrNull("1"), "parse 1");
        assertEquals(Integer.valueOf(42), ShimLogic.parseIntOrNull("  42\t"), "parse trimmed 42");
        assertEquals(Integer.valueOf(30000), ShimLogic.parseIntOrNull("30000"), "parse 30000");
        assertEquals(Integer.valueOf(-5), ShimLogic.parseIntOrNull("-5"), "parse -5");

        assertNull(ShimLogic.parseIntOrNull(null), "reject null");
        assertNull(ShimLogic.parseIntOrNull(""), "reject empty");
        assertNull(ShimLogic.parseIntOrNull("   "), "reject whitespace");
        assertNull(ShimLogic.parseIntOrNull("null"), "reject literal null");
        assertNull(ShimLogic.parseIntOrNull("abc"), "reject garbage");
        assertNull(ShimLogic.parseIntOrNull("12.5"), "reject decimal");
        assertNull(ShimLogic.parseIntOrNull("999999999999"), "reject overflow");
    }

    private static void testParseImeCleanupArgs() {
        int[] p0 = ShimLogic.parseImeCleanupArgs(new String[]{"2", "0"});
        assertTrue(p0 != null && p0.length == 2, "valid ime args (2, 0)");
        assertEquals(2, p0[0], "ime displayId 2");
        assertEquals(0, p0[1], "ime policy 0");

        int[] p1 = ShimLogic.parseImeCleanupArgs(new String[]{"5", "1"});
        assertTrue(p1 != null && p1.length == 2, "valid ime args (5, 1)");
        assertEquals(5, p1[0], "ime displayId 5");
        assertEquals(1, p1[1], "ime policy 1");

        int[] p2 = ShimLogic.parseImeCleanupArgs(new String[]{"12", "2"});
        assertTrue(p2 != null && p2.length == 2, "valid ime args (12, 2)");
        assertEquals(12, p2[0], "ime displayId 12");
        assertEquals(2, p2[1], "ime policy 2");

        assertNull(ShimLogic.parseImeCleanupArgs(null), "reject null ime args");
        assertNull(ShimLogic.parseImeCleanupArgs(new String[]{}), "reject empty ime args");
        assertNull(ShimLogic.parseImeCleanupArgs(new String[]{"2"}), "reject single ime arg");
        assertNull(ShimLogic.parseImeCleanupArgs(new String[]{"2", "1", "0"}), "reject triple ime args");
        assertNull(ShimLogic.parseImeCleanupArgs(new String[]{"0", "0"}), "reject displayId 0");
        assertNull(ShimLogic.parseImeCleanupArgs(new String[]{"-1", "0"}), "reject negative displayId");
        assertNull(ShimLogic.parseImeCleanupArgs(new String[]{"2", "-1"}), "reject negative policy");
        assertNull(ShimLogic.parseImeCleanupArgs(new String[]{"2", "3"}), "reject policy > 2");
        assertNull(ShimLogic.parseImeCleanupArgs(new String[]{"abc", "0"}), "reject non-numeric displayId");
        assertNull(ShimLogic.parseImeCleanupArgs(new String[]{"2", "hide"}), "reject non-numeric policy");
        assertNull(ShimLogic.parseImeCleanupArgs(new String[]{"2147483648", "0"}), "reject displayId overflow");
        assertNull(ShimLogic.parseImeCleanupArgs(new String[]{"", "0"}), "reject empty displayId");
        assertNull(ShimLogic.parseImeCleanupArgs(new String[]{"2", ""}), "reject empty policy");
        assertNull(ShimLogic.parseImeCleanupArgs(new String[]{"+2", "0"}), "reject plus-signed displayId");
        assertNull(ShimLogic.parseImeCleanupArgs(new String[]{" 2 ", "0"}), "reject whitespace-padded displayId");
        assertNull(ShimLogic.parseImeCleanupArgs(new String[]{null, "0"}), "reject null displayId element");
        assertNull(ShimLogic.parseImeCleanupArgs(new String[]{"2", null}), "reject null policy element");
    }

    private static void testImeAndWatchdogPolicyHelpers() {
        // B1: IME restore confirmation requires setOk AND exact matching read-back (never -1).
        assertTrue(ShimLogic.isImeRestoreConfirmed(true, 0, 0), "confirmed when readBack matches 0");
        assertTrue(ShimLogic.isImeRestoreConfirmed(true, 2, 2), "confirmed when readBack matches 2");
        assertFalse(ShimLogic.isImeRestoreConfirmed(true, -1, 1), "unconfirmed when readBack unavailable");
        assertFalse(ShimLogic.isImeRestoreConfirmed(false, 0, 0), "unconfirmed when setOk is false");
        assertFalse(ShimLogic.isImeRestoreConfirmed(true, 2, 0), "unconfirmed when readBack mismatches");
        assertFalse(ShimLogic.isImeRestoreConfirmed(true, 0, -1), "unconfirmed when origPolicy negative");

        // B2/M2: Watchdog arming and deferred JAR unlink require cleanupEnabled.
        assertTrue(ShimLogic.shouldArmImeWatchdog(true, false, 2, true, 0, "/tmp/h.jar"), "arm IME watchdog valid");
        assertFalse(ShimLogic.shouldArmImeWatchdog(false, false, 2, true, 0, "/tmp/h.jar"), "no IME watchdog when cleanup=false");
        assertFalse(ShimLogic.shouldArmImeWatchdog(true, true, 2, true, 0, "/tmp/h.jar"), "no IME watchdog for camera");
        assertFalse(ShimLogic.shouldArmImeWatchdog(true, false, 0, true, 0, "/tmp/h.jar"), "no IME watchdog for display 0");
        assertFalse(ShimLogic.shouldArmImeWatchdog(true, false, 2, false, 0, "/tmp/h.jar"), "no IME watchdog without planned change");
        assertFalse(ShimLogic.shouldArmImeWatchdog(true, false, 2, true, -1, "/tmp/h.jar"), "no IME watchdog for negative policy");
        assertFalse(ShimLogic.shouldArmImeWatchdog(true, false, 2, true, 3, "/tmp/h.jar"), "no IME watchdog for policy > 2");
        assertFalse(ShimLogic.shouldArmImeWatchdog(true, false, 2, true, 0, ""), "no IME watchdog without server path");
        assertFalse(ShimLogic.shouldArmImeWatchdog(true, false, 2, true, 0, null), "no IME watchdog with null server path");

        assertTrue(ShimLogic.shouldDeferJarUnlink(true, true, false), "defer JAR unlink when cleanup+watchdog and !keepJar");
        assertFalse(ShimLogic.shouldDeferJarUnlink(false, true, false), "never defer JAR unlink when cleanup=false");
        assertFalse(ShimLogic.shouldDeferJarUnlink(true, false, false), "no defer JAR unlink without watchdog");
        assertFalse(ShimLogic.shouldDeferJarUnlink(true, true, true), "no defer JAR unlink when keepJar=true");

        // B2: Mutations require wdHandle != 0 whenever cleanupEnabled is true; IME mutation also requires needsImeWatchdog.
        assertTrue(ShimLogic.shouldApplyDeviceMutations(true, 123L), "mutate allowed when watchdog running");
        assertFalse(ShimLogic.shouldApplyDeviceMutations(true, 0L), "mutate blocked when cleanup=true and watchdog failed");
        assertTrue(ShimLogic.shouldApplyDeviceMutations(false, 0L), "mutate allowed when cleanup=false");

        assertTrue(ShimLogic.shouldApplyImeMutation(true, 123L, true), "IME mutate allowed when watchdog armed");
        assertFalse(ShimLogic.shouldApplyImeMutation(true, 123L, false), "IME mutate blocked under generic watchdog without IME recovery");
        assertFalse(ShimLogic.shouldApplyImeMutation(true, 0L, true), "IME mutate blocked when watchdog failed");
        assertTrue(ShimLogic.shouldApplyImeMutation(false, 0L, false), "IME mutate allowed when cleanup=false");

        // B1/B2: Watchdog stop code 2 (skipImeRestore) only when not applied or confirmed restored.
        assertTrue(ShimLogic.shouldSkipWatchdogImeRestore(false, false), "skip IME restore when not applied");
        assertTrue(ShimLogic.shouldSkipWatchdogImeRestore(false, true), "skip IME restore when not applied (true)");
        assertTrue(ShimLogic.shouldSkipWatchdogImeRestore(true, true), "skip IME restore when confirmed restored");
        assertFalse(ShimLogic.shouldSkipWatchdogImeRestore(true, false), "keep IME restore armed when unconfirmed");

        // M1/M2: Immediate startup unlink on watchdog failure (never at shutdown) strictly gated.
        assertTrue(ShimLogic.shouldImmediateUnlinkOnWatchdogFailure(true, false, true, 0L, "/tmp/h.jar"), "immediate startup unlink when watchdog failed");
        assertFalse(ShimLogic.shouldImmediateUnlinkOnWatchdogFailure(false, false, true, 0L, "/tmp/h.jar"), "no unlink when cleanup=false");
        assertFalse(ShimLogic.shouldImmediateUnlinkOnWatchdogFailure(true, true, true, 0L, "/tmp/h.jar"), "no unlink when keepJar=true");
        assertFalse(ShimLogic.shouldImmediateUnlinkOnWatchdogFailure(true, false, false, 0L, "/tmp/h.jar"), "no unlink when not deferred");
        assertFalse(ShimLogic.shouldImmediateUnlinkOnWatchdogFailure(true, false, true, 42L, "/tmp/h.jar"), "no unlink when watchdog active");
        assertFalse(ShimLogic.shouldImmediateUnlinkOnWatchdogFailure(true, false, true, 0L, ""), "no unlink with empty path");
    }

    private static void testInverseAffineTouchTransform() {
        float[] out = new float[2];

        // Null matrix: identity and scaled coordinate mapping.
        assertTrue(ShimLogic.mapPoint(100, 200, 1080, 2400, 1080, 2400, null, out), "null mat identity ok");
        assertNear(100.0, out[0], "null mat identity x");
        assertNear(200.0, out[1], "null mat identity y");
        assertTrue(ShimLogic.mapPoint(270, 600, 540, 1200, 1080, 2400, null, out), "null mat scaled ok");
        assertNear(540.0, out[0], "null mat scaled x");
        assertNear(1200.0, out[1], "null mat scaled y");
        assertFalse(ShimLogic.mapPoint(10, 20, 0, 1200, 1080, 2400, null, out), "zero screenW rejected");

        // Explicit identity matrix.
        float[] id = matIdentity();
        assertTrue(ShimLogic.mapPoint(540, 1200, 1080, 2400, 1080, 2400, id, out), "identity center ok");
        assertNear(540.0, out[0], "identity center x");
        assertNear(1200.0, out[1], "identity center y");
        assertFalse(ShimLogic.mapPoint(1200, 100, 1080, 2400, 1080, 2400, id, out), "out of bounds rejected");

        // Crop offset (100, 200), size (600, 800) inside 1080x2400 display.
        float[] crop = matCrop(1080, 2400, 100, 200, 600, 800);
        assertTrue(ShimLogic.mapPoint(0, 0, 600, 800, 1080, 2400, crop, out), "crop top-left ok");
        assertNear(100.0, out[0], "crop top-left x");
        assertNear(200.0, out[1], "crop top-left y");
        assertTrue(ShimLogic.mapPoint(600, 800, 600, 800, 1080, 2400, crop, out), "crop bottom-right ok");
        assertNear(700.0, out[0], "crop bottom-right x");
        assertNear(1000.0, out[1], "crop bottom-right y");
        assertTrue(ShimLogic.mapPoint(300, 400, 600, 800, 1080, 2400, crop, out), "crop center ok");
        assertNear(400.0, out[0], "crop center x");
        assertNear(600.0, out[1], "crop center y");

        // 90, 180, 270 degree rotations (top-left pixel (0, 0) in video space).
        float[] r90 = matOrthoRotateCcw(1);
        assertTrue(ShimLogic.mapPoint(0, 0, 1000, 1000, 1000, 1000, r90, out), "rot90 top-left ok");
        assertNear(0.0, out[0], "rot90 top-left x");
        assertNear(1000.0, out[1], "rot90 top-left y");

        float[] r180 = matOrthoRotateCcw(2);
        assertTrue(ShimLogic.mapPoint(0, 0, 1000, 1000, 1000, 1000, r180, out), "rot180 top-left ok");
        assertNear(1000.0, out[0], "rot180 top-left x");
        assertNear(1000.0, out[1], "rot180 top-left y");

        float[] r270 = matOrthoRotateCcw(3);
        assertTrue(ShimLogic.mapPoint(0, 0, 1000, 1000, 1000, 1000, r270, out), "rot270 top-left ok");
        assertNear(1000.0, out[0], "rot270 top-left x");
        assertNear(0.0, out[1], "rot270 top-left y");

        // Horizontal and vertical flips.
        float[] fx = matFlipX();
        assertTrue(ShimLogic.mapPoint(200, 300, 1000, 1000, 1000, 1000, fx, out), "flipX ok");
        assertNear(800.0, out[0], "flipX x");
        assertNear(300.0, out[1], "flipX y");

        float[] fy = matFlipY();
        assertTrue(ShimLogic.mapPoint(200, 300, 1000, 1000, 1000, 1000, fy, out), "flipY ok");
        assertNear(200.0, out[0], "flipY x");
        assertNear(700.0, out[1], "flipY y");

        // Arbitrary 15-degree rotation around center: center fixed, +15 deg forward then -15 deg inverse round-trips.
        float[] rot15 = matRotateAroundCenter(15.0);
        assertTrue(ShimLogic.mapPoint(500, 500, 1000, 1000, 1000, 1000, rot15, out), "rot15 center ok");
        assertNear(500.0, out[0], "rot15 center x");
        assertNear(500.0, out[1], "rot15 center y");

        float[] rotNeg15 = matRotateAroundCenter(-15.0);
        float[] roundTrip = matMul(rotNeg15, rot15);
        assertTrue(ShimLogic.mapPoint(620, 410, 1000, 1000, 1000, 1000, roundTrip, out), "rot15 round-trip ok");
        assertNear(620.0, out[0], "rot15 round-trip x");
        assertNear(410.0, out[1], "rot15 round-trip y");

        // 15-degree rotated interior point matches analytic expectation in top-left screen coords.
        assertTrue(ShimLogic.mapPoint(700, 500, 1000, 1000, 1000, 1000, rot15, out), "rot15 offset point ok");
        double expectedX = 500.0 + 200.0 * Math.cos(Math.toRadians(15.0));
        double expectedY = 500.0 - 200.0 * Math.sin(Math.toRadians(15.0));
        assertNear(expectedX, out[0], "rot15 offset x");
        assertNear(expectedY, out[1], "rot15 offset y");
    }

    private static void testAlignmentCachingStateMachine() {
        // M9: transient exception returns fallback 8px WITHOUT poisoning cachedVideoAlignment.
        int[] calls = new int[1];
        ShimLogic.AlignmentCache state = new ShimLogic.AlignmentCache(2, false);
        int first = state.resolve(() -> {
            calls[0]++;
            throw new RuntimeException("transient MediaCodecList failure");
        });
        assertEquals(8, first, "transient failure returns 8px fallback");
        assertEquals(0, state.cachedAlignment(), "transient failure must NOT cache fallback");
        assertEquals(1, calls[0], "first lookup invoked probe");

        // Second call retries and discovers real alignment 16px, caching it.
        int second = state.resolve(() -> {
            calls[0]++;
            return 16;
        });
        assertEquals(16, second, "retry discovers confirmed 16px alignment");
        assertEquals(16, state.cachedAlignment(), "confirmed alignment is cached");
        assertEquals(2, calls[0], "second lookup invoked probe");

        // Third call returns cached 16px without re-invoking probe.
        int third = state.resolve(() -> {
            calls[0]++;
            throw new AssertionError("probe must not be called once confirmed alignment is cached");
        });
        assertEquals(16, third, "cached alignment reused");
        assertEquals(2, calls[0], "probe not re-invoked after cache hit");

        // minSizeAlignment overrides smaller codec alignment.
        ShimLogic.AlignmentCache minOverride = new ShimLogic.AlignmentCache(32, false);
        assertEquals(32, minOverride.resolve(() -> 16), "minSizeAlignment wins when larger");
        assertEquals(32, minOverride.cachedAlignment(), "effective alignment cached");

        // Completed scan returning fallback 8px caches normally.
        ShimLogic.AlignmentCache confirmedFallback = new ShimLogic.AlignmentCache(1, false);
        assertEquals(8, confirmedFallback.resolve(() -> ShimLogic.DEFAULT_CODEC_ALIGNMENT_FALLBACK), "confirmed fallback returned");
        assertEquals(8, confirmedFallback.cachedAlignment(), "confirmed fallback cached");

        // ignoreVideoEncoderConstraints bypasses probe completely and caches minAlign.
        ShimLogic.AlignmentCache ignored = new ShimLogic.AlignmentCache(4, true);
        int val = ignored.resolve(() -> {
            throw new AssertionError("probe must not run when constraints ignored");
        });
        assertEquals(4, val, "ignored constraints use minSizeAlignment");
        assertEquals(4, ignored.cachedAlignment(), "ignored constraints cached");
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
