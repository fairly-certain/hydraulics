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
        testHyd1TlvConfigParsing();
        testHyd1HandshakeAndControlCodecs();
        testDaemonStateAndArgs();
        testAgentRpcCodecsAndValidators();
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

    private static void putTlvBool(java.io.ByteArrayOutputStream out, int tag, boolean v) {
        byte[] hdr = new byte[5];
        ShimLogic.putU16Be(hdr, 0, tag);
        ShimLogic.putU16Be(hdr, 2, 1);
        hdr[4] = (byte) (v ? 1 : 0);
        out.write(hdr, 0, hdr.length);
    }

    private static void putTlvI32(java.io.ByteArrayOutputStream out, int tag, int v) {
        byte[] hdr = new byte[8];
        ShimLogic.putU16Be(hdr, 0, tag);
        ShimLogic.putU16Be(hdr, 2, 4);
        ShimLogic.putU32Be(hdr, 4, v);
        out.write(hdr, 0, hdr.length);
    }

    private static void putTlvI64(java.io.ByteArrayOutputStream out, int tag, long v) {
        byte[] hdr = new byte[12];
        ShimLogic.putU16Be(hdr, 0, tag);
        ShimLogic.putU16Be(hdr, 2, 8);
        ShimLogic.putU64Be(hdr, 4, v);
        out.write(hdr, 0, hdr.length);
    }

    private static void putTlvStr(java.io.ByteArrayOutputStream out, int tag, String s) {
        byte[] b = s.getBytes(java.nio.charset.StandardCharsets.UTF_8);
        byte[] hdr = new byte[4];
        ShimLogic.putU16Be(hdr, 0, tag);
        ShimLogic.putU16Be(hdr, 2, b.length);
        out.write(hdr, 0, hdr.length);
        out.write(b, 0, b.length);
    }

    private static void testHyd1TlvConfigParsing() {
        java.io.ByteArrayOutputStream buf = new java.io.ByteArrayOutputStream();
        putTlvBool(buf, ShimLogic.HYD1_TLV_VIDEO, true);
        putTlvBool(buf, ShimLogic.HYD1_TLV_AUDIO, true);
        putTlvBool(buf, ShimLogic.HYD1_TLV_CONTROL, false);
        putTlvI32(buf, ShimLogic.HYD1_TLV_VIDEO_CODEC, 0x68323635);
        putTlvI32(buf, ShimLogic.HYD1_TLV_MAX_SIZE, 1920);
        putTlvI32(buf, ShimLogic.HYD1_TLV_VIDEO_BIT_RATE, 4_000_000);
        putTlvI32(buf, ShimLogic.HYD1_TLV_MAX_FPS_MILLI, 60_000);
        putTlvStr(buf, ShimLogic.HYD1_TLV_CROP, "1080:1920:0:0");
        putTlvStr(buf, ShimLogic.HYD1_TLV_VIDEO_ENCODER, "c2.qti.hevc.encoder");
        putTlvI64(buf, ShimLogic.HYD1_TLV_SCREEN_OFF_MS, 60_000L);
        // Capture orientation packed byte: ord=2, locked=true (0x08), initial=true (0x10)
        byte[] orient = new byte[5];
        ShimLogic.putU16Be(orient, 0, ShimLogic.HYD1_TLV_CAPTURE_ORIENT);
        ShimLogic.putU16Be(orient, 2, 1);
        orient[4] = (byte) (2 | 0x08 | 0x10);
        buf.write(orient, 0, orient.length);
        // Unknown future tag safely skipped
        putTlvStr(buf, 0x7FFF, "future-value");

        byte[] raw = buf.toByteArray();
        ShimLogic.TlvConfig cfg = ShimLogic.parseTlvConfig(raw, 0, raw.length, 12);
        assertTrue(cfg.video, "tlv video=true");
        assertTrue(cfg.audio, "tlv audio=true");
        assertFalse(cfg.control, "tlv control=false");
        assertEquals(0x68323635, cfg.videoCodec, "tlv videoCodec H265");
        assertEquals(1920, cfg.maxSize, "tlv maxSize");
        assertEquals(4_000_000, cfg.videoBitRate, "tlv videoBitRate");
        assertEquals(60_000, cfg.maxFpsMilli, "tlv maxFpsMilli");
        assertEquals("1080:1920:0:0", cfg.crop, "tlv crop");
        assertEquals("c2.qti.hevc.encoder", cfg.videoEncoder, "tlv videoEncoder");
        assertEquals(Long.valueOf(60_000L), Long.valueOf(cfg.screenOffMs), "tlv screenOffMs i64");
        assertEquals(2, cfg.captureOrientOrd, "tlv orient ord");
        assertTrue(cfg.captureOrientLocked, "tlv orient locked");
        assertTrue(cfg.captureOrientInitial, "tlv orient initial");
        assertEquals(1, cfg.unknownTagCount, "tlv unknown tag skipped");

        long[] intParams = cfg.toIntParams();
        String[] strParams = cfg.toStrParams();
        assertEquals(45, intParams.length, "toIntParams length");
        assertEquals(11, strParams.length, "toStrParams length");
        assertEquals(1920, (int) intParams[7], "toIntParams P_MAX_SIZE");
        assertEquals(2, (int) intParams[27], "toIntParams P_CAPTURE_ORIENT_ORD");
        assertEquals(1, (int) intParams[28], "toIntParams P_CAPTURE_ORIENT_LOCKED");
        assertEquals(1, (int) intParams[29], "toIntParams P_CAPTURE_ORIENT_INITIAL");
        assertEquals(1000, (int) intParams[40], "toIntParams P_CAMERA_ZOOM_MILLI");
        assertEquals(2, (int) intParams[44], "toIntParams P_LOG_LEVEL");
        assertEquals("1080:1920:0:0", strParams[4], "toStrParams S_CROP");

        // Error cases: truncated header, truncated value, wrong count, wrong bool len, out-of-bounds offset.
        expectThrows(() -> ShimLogic.parseTlvConfig(new byte[]{0, 1, 0}, 0, 3, 1), "truncated TLV header");
        expectThrows(() -> ShimLogic.parseTlvConfig(new byte[]{0, 1, 0, 4, 1, 2}, 0, 6, 1), "truncated TLV value");
        expectThrows(() -> ShimLogic.parseTlvConfig(raw, 0, raw.length, 11), "TLV count mismatch (too low)");
        expectThrows(() -> ShimLogic.parseTlvConfig(raw, 0, raw.length, 13), "TLV count mismatch (too high)");
        expectThrows(() -> ShimLogic.parseTlvConfig(new byte[]{0, 1, 0, 2, 0, 1}, 0, 6, 1), "bool TLV wrong length");
        expectThrows(() -> ShimLogic.parseTlvConfig(new byte[]{0, 4, 0, 2, 0, 1}, 0, 6, 1), "i32 TLV wrong length");
        expectThrows(() -> ShimLogic.parseTlvConfig(raw, raw.length, 4, 0), "TLV offset out of range");
        expectThrows(() -> ShimLogic.parseTlvConfig(null, 0, 0, 0), "TLV null buffer");

        // Empty TLV list is valid.
        ShimLogic.TlvConfig empty = ShimLogic.parseTlvConfig(new byte[0], 0, 0, 0);
        assertTrue(empty.video && empty.control && !empty.audio, "empty TLV defaults");
        assertFalse(empty.hasNewDisplay, "empty TLV hasNewDisplay=false");
        assertEquals(0, empty.displayId, "empty TLV displayId=0");

        // B4: --new-display="" (empty string) and --new-display="720x1280" set displayId == -1.
        java.io.ByteArrayOutputStream ndEmptyBuf = new java.io.ByteArrayOutputStream();
        putTlvStr(ndEmptyBuf, ShimLogic.HYD1_TLV_NEW_DISPLAY, "");
        byte[] ndEmptyRaw = ndEmptyBuf.toByteArray();
        ShimLogic.TlvConfig ndEmpty = ShimLogic.parseTlvConfig(ndEmptyRaw, 0, ndEmptyRaw.length, 1);
        assertTrue(ndEmpty.hasNewDisplay, "new-display empty sets hasNewDisplay");
        assertEquals("", ndEmpty.newDisplay, "new-display empty value");
        assertEquals(-1, ndEmpty.displayId, "new-display empty sets displayId=-1");
        assertEquals(-1, (int) ndEmpty.toIntParams()[11], "new-display empty toIntParams()[P_DISPLAY_ID]==-1");

        java.io.ByteArrayOutputStream ndSizedBuf = new java.io.ByteArrayOutputStream();
        putTlvStr(ndSizedBuf, ShimLogic.HYD1_TLV_NEW_DISPLAY, "720x1280");
        byte[] ndSizedRaw = ndSizedBuf.toByteArray();
        ShimLogic.TlvConfig ndSized = ShimLogic.parseTlvConfig(ndSizedRaw, 0, ndSizedRaw.length, 1);
        assertTrue(ndSized.hasNewDisplay, "new-display sized sets hasNewDisplay");
        assertEquals("720x1280", ndSized.newDisplay, "new-display sized value");
        assertEquals(-1, ndSized.displayId, "new-display sized sets displayId=-1");
        assertEquals(-1, (int) ndSized.toIntParams()[11], "new-display sized toIntParams()[P_DISPLAY_ID]==-1");

        java.io.ByteArrayOutputStream flexBuf = new java.io.ByteArrayOutputStream();
        putTlvBool(flexBuf, ShimLogic.HYD1_TLV_FLEX_DISPLAY, true);
        byte[] flexRaw = flexBuf.toByteArray();
        ShimLogic.TlvConfig flexCfg = ShimLogic.parseTlvConfig(flexRaw, 0, flexRaw.length, 1);
        assertEquals(-1, flexCfg.displayId, "flex-display sets displayId=-1");
        assertEquals(-1, (int) flexCfg.toIntParams()[11], "flex-display toIntParams()[P_DISPLAY_ID]==-1");

        java.io.ByteArrayOutputStream conflictBuf = new java.io.ByteArrayOutputStream();
        putTlvI32(conflictBuf, ShimLogic.HYD1_TLV_DISPLAY_ID, 2);
        putTlvStr(conflictBuf, ShimLogic.HYD1_TLV_NEW_DISPLAY, "720x1280");
        byte[] conflictRaw = conflictBuf.toByteArray();
        expectThrows(() -> ShimLogic.parseTlvConfig(conflictRaw, 0, conflictRaw.length, 2),
                "display_id=2 + new_display rejected");

        // M6: reject count=129, boolean byte=2 (and 255), truncated TLV, trailing garbage.
        java.io.ByteArrayOutputStream overCapBuf = new java.io.ByteArrayOutputStream();
        for (int i = 0; i < 129; i++) {
            putTlvBool(overCapBuf, ShimLogic.HYD1_TLV_VIDEO, true);
        }
        byte[] overCapRaw = overCapBuf.toByteArray();
        expectThrows(() -> ShimLogic.parseTlvConfig(overCapRaw, 0, overCapRaw.length, 129),
                "TLV count=129 rejected");
        // M6: parseClientHello must reject tlvCount > 128 even for RPC-only clients.
        byte[] rpcOverHello = new byte[ShimLogic.HYD1_CLIENT_HELLO_FIXED_LEN];
        rpcOverHello[0] = 'H'; rpcOverHello[1] = 'Y'; rpcOverHello[2] = 'D'; rpcOverHello[3] = '1';
        rpcOverHello[4] = 0; rpcOverHello[5] = 1;
        rpcOverHello[6] = (byte) ShimLogic.HYD1_AUTH_TOKEN_LEN;
        rpcOverHello[7] = 0;
        rpcOverHello[27] = (byte) ShimLogic.HYD1_CAP_RPC_ONLY;
        rpcOverHello[28] = 0; rpcOverHello[29] = (byte) 129;
        expectThrows(() -> ShimLogic.parseClientHello(rpcOverHello, 0, rpcOverHello.length),
                "RPC-only ClientHello tlvCount=129 rejected");
        expectThrows(() -> ShimLogic.parseTlvConfig(overCapRaw, 0, overCapRaw.length, 1),
                "TLV stream with 129 entries rejected even if expectedCount=1");
        expectThrows(() -> ShimLogic.parseTlvConfig(new byte[]{0, 1, 0, 1, 2}, 0, 5, 1),
                "TLV bool byte=2 rejected");
        expectThrows(() -> ShimLogic.parseTlvConfig(new byte[]{0, 1, 0, 1, (byte) 255}, 0, 5, 1),
                "TLV bool byte=255 rejected");
        expectThrows(() -> ShimLogic.parseTlvConfig(new byte[]{0, 1, 0, 1, 1, 0x7F}, 0, 6, 1),
                "TLV trailing garbage byte rejected");
        expectThrows(() -> ShimLogic.parseTlvConfig(new byte[]{0, 1, 0, 1, 1, 0, 1, 0, 1}, 0, 9, 1),
                "TLV trailing extra entry rejected");
    }

    private static void testHyd1HandshakeAndControlCodecs() {
        byte[] hello = new byte[ShimLogic.HYD1_CLIENT_HELLO_FIXED_LEN + 5];
        ShimLogic.putU32Be(hello, 0, ShimLogic.HYD1_MAGIC);
        ShimLogic.putU16Be(hello, 4, ShimLogic.HYD1_PROTO_VERSION);
        hello[6] = (byte) ShimLogic.HYD1_AUTH_TOKEN_LEN;
        hello[7] = 0;
        for (int i = 0; i < ShimLogic.HYD1_AUTH_TOKEN_LEN; i++) {
            hello[8 + i] = (byte) (i + 1);
        }
        ShimLogic.putU32Be(hello, 24, ShimLogic.HYD1_CAP_VIDEO | ShimLogic.HYD1_CAP_CONTROL);
        ShimLogic.putU16Be(hello, 28, 1);
        ShimLogic.putU16Be(hello, 30, ShimLogic.HYD1_TLV_AUDIO);
        ShimLogic.putU16Be(hello, 32, 1);
        hello[34] = 1;

        ShimLogic.ClientHello parsed = ShimLogic.parseClientHello(hello, 0, hello.length);
        assertEquals(ShimLogic.HYD1_MAGIC, parsed.magic, "hello magic");
        assertEquals(1, parsed.protoVersion, "hello version");
        assertEquals(16, parsed.tokenLen, "hello tokenLen");
        assertEquals(5, parsed.clientCaps, "hello caps");
        assertEquals(1, parsed.tlvCount, "hello tlvCount");
        assertEquals((byte) 16, parsed.token[15], "hello token tail");
        ShimLogic.TlvConfig hcfg = ShimLogic.parseTlvConfig(hello, parsed.tlvOffset, parsed.tlvLen, parsed.tlvCount);
        assertTrue(hcfg.audio, "hello embedded tlv audio=true");

        expectThrows(() -> ShimLogic.parseClientHello(new byte[10], 0, 10), "truncated CLIENT_HELLO");

        byte[] badTokLen = hello.clone();
        badTokLen[6] = 15;
        expectThrows(() -> ShimLogic.parseClientHello(badTokLen, 0, badTokLen.length), "bad CLIENT_HELLO tokenLen");

        byte[] sHello = ShimLogic.encodeServerHello(0, 7, 0x68323634, 0, 1080, 2400, 35, "Pixel 9", "arm64-v8a", "deadbeef");
        assertEquals(ShimLogic.HYD1_MAGIC, ShimLogic.getI32Be(sHello, 0), "server hello magic");
        assertEquals(1, ShimLogic.getU16Be(sHello, 4), "server hello version");
        assertEquals(0, ShimLogic.getU16Be(sHello, 6), "server hello status");
        assertEquals(7, ShimLogic.getI32Be(sHello, 8), "server hello caps");
        assertEquals(35, ShimLogic.getU16Be(sHello, 12), "server hello sdk");
        assertEquals(1080, ShimLogic.getI32Be(sHello, 14), "server hello width");
        assertEquals(2400, ShimLogic.getI32Be(sHello, 18), "server hello height");
        assertEquals(0x68323634, ShimLogic.getI32Be(sHello, 22), "server hello videoCodec");
        assertEquals(0, ShimLogic.getI32Be(sHello, 26), "server hello audioCodec");
        assertEquals(7, ShimLogic.getU16Be(sHello, 30), "server hello model len");
        assertEquals(9, sHello[39] & 0xFF, "server hello abi len");
        assertEquals(8, sHello[49] & 0xFF, "server hello jar_hash len");

        byte[] scBytes = new byte[9];
        scBytes[0] = (byte) ShimLogic.HYD1_SCTRL_SET_BITRATE;
        ShimLogic.putU32Be(scBytes, 1, 2_500_000);
        ShimLogic.putU32Be(scBytes, 5, 0);
        ShimLogic.StreamCtrl sc = ShimLogic.parseStreamCtrl(scBytes, 0, scBytes.length);
        assertEquals(ShimLogic.HYD1_SCTRL_SET_BITRATE, sc.action, "stream ctrl action");
        assertEquals(2_500_000, sc.arg0, "stream ctrl arg0");
        assertEquals(0, sc.arg1, "stream ctrl arg1");
        expectThrows(() -> ShimLogic.parseStreamCtrl(new byte[]{1, 0, 2}, 0, 3), "truncated STREAM_CTRL");

        byte[] pong = ShimLogic.encodePong(123456L, 789012L);
        assertEquals(16, pong.length, "pong length");
        assertEquals(Long.valueOf(123456L), Long.valueOf(ShimLogic.getI64Be(pong, 0)), "pong clientUs");
        assertEquals(Long.valueOf(789012L), Long.valueOf(ShimLogic.getI64Be(pong, 8)), "pong serverUs");

        byte[] reqBytes = new byte[]{0, ShimLogic.HYD1_RPC_STATUS, 0, 0, 0x42};
        ShimLogic.RpcReq req = ShimLogic.parseRpcReq(reqBytes, 0, reqBytes.length);
        assertEquals(ShimLogic.HYD1_RPC_STATUS, req.opcode, "rpc req opcode");
        assertEquals(0, req.status, "rpc req status");
        assertEquals(1, req.body.length, "rpc req body len");
        byte[] resp = ShimLogic.encodeRpcResp(ShimLogic.HYD1_RPC_STATUS, 0, new byte[]{1, 2});
        assertEquals(6, resp.length, "rpc resp len");
        assertEquals(ShimLogic.HYD1_RPC_STATUS, ShimLogic.getU16Be(resp, 0), "rpc resp opcode");
        assertEquals(0, ShimLogic.getU16Be(resp, 2), "rpc resp status");
        expectThrows(() -> ShimLogic.parseRpcReq(new byte[]{0, 1}, 0, 2), "truncated rpc req");
    }

    private static void testDaemonStateAndArgs() {
        String hash64 = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
        String tok32 = "fedcba9876543210fedcba9876543210";
        String formatted = ShimLogic.formatDaemonState(1, 12345L, hash64, tok32, "hydraulicsd");
        ShimLogic.DaemonState st = ShimLogic.parseDaemonState(formatted);
        assertEquals(1, st.version, "state version");
        assertEquals(Long.valueOf(12345L), Long.valueOf(st.pid), "state pid");
        assertEquals(hash64, st.jarSha256, "state sha256");
        assertEquals(tok32, st.tokenHex, "state token");
        assertEquals("hydraulicsd", st.socketName, "state socket");

        expectThrows(() -> ShimLogic.parseDaemonState("version=2\npid=1\njar_sha256=\ntoken=" + tok32 + "\nsocket=s\n"),
                "reject unsupported state version");
        expectThrows(() -> ShimLogic.parseDaemonState("version=1\npid=1\njar_sha256=\ntoken=BAD\nsocket=s\n"),
                "reject bad token hex");
        expectThrows(() -> ShimLogic.formatDaemonState(1, 1L, "abc\ndef", tok32, "s"),
                "reject newline injection in state");

        ShimLogic.DaemonArgs dargs = ShimLogic.parseDaemonArgs(new String[]{
            "jar_sha256=" + hash64,
            "socket=hyd_test",
            "state_path=/data/local/tmp/t.state",
            "idle_timeout_ms=60000",
        });
        assertEquals(hash64, dargs.jarSha256, "dargs hash");
        assertEquals("hyd_test", dargs.socketName, "dargs socket");
        assertEquals("/data/local/tmp/t.state", dargs.statePath, "dargs state");
        assertEquals(60000, dargs.idleTimeoutMs, "dargs timeout");
        expectThrows(() -> ShimLogic.parseDaemonArgs(new String[]{"jar_sha256=nothex"}), "reject bad jar_sha256");
        expectThrows(() -> ShimLogic.parseDaemonArgs(new String[]{"idle_timeout_ms=50"}), "reject too-small timeout");
    }

    private static byte[] utf8(String s) {
        return s.getBytes(java.nio.charset.StandardCharsets.UTF_8);
    }

    private static void testAgentRpcCodecsAndValidators() {
        // Locked RPC opcodes & snapshot header constants
        assertEquals(10, ShimLogic.HYD1_RPC_SNAPSHOT, "opcode snapshot");
        assertEquals(11, ShimLogic.HYD1_RPC_UI_TREE, "opcode ui_tree");
        assertEquals(12, ShimLogic.HYD1_RPC_INPUT, "opcode input");
        assertEquals(13, ShimLogic.HYD1_RPC_OPEN_URL, "opcode open_url");
        assertEquals(14, ShimLogic.HYD1_RPC_LAUNCH_APP, "opcode launch_app");
        assertEquals(15, ShimLogic.HYD1_RPC_DEVICE_INFO, "opcode device_info");
        assertEquals(12, ShimLogic.HYD1_SNAP_HEADER_LEN, "snap header len");
        assertEquals(1, ShimLogic.HYD1_SNAP_FMT_PNG, "snap fmt png");
        assertEquals(2, ShimLogic.HYD1_SNAP_FMT_JPEG, "snap fmt jpeg");
        assertEquals(3, ShimLogic.HYD1_SNAP_FMT_RGBA, "snap fmt rgba");
        assertEquals(4, ShimLogic.HYD1_SNAP_FMT_WEBP, "snap fmt webp");
        assertEquals(ShimLogic.HYD1_MAX_PAYLOAD_LEN - 4, ShimLogic.HYD1_MAX_RPC_BODY_LEN, "max rpc body len");
        assertEquals(ShimLogic.HYD1_MAX_PAYLOAD_LEN, ShimLogic.HYD1_MAX_RPC_BODY_LEN + 4, "max payload len budget");

        // Snapshot request defaults and explicit fields
        ShimLogic.SnapshotReq sDef = ShimLogic.parseSnapshotReq(new byte[0]);
        assertEquals(0, sDef.displayId, "snap default displayId");
        assertEquals(ShimLogic.HYD1_SNAP_FMT_PNG, sDef.formatCode, "snap default png");
        assertEquals(90, sDef.quality, "snap default quality");
        assertEquals(0, sDef.maxSize, "snap default maxSize");
        assertNull(sDef.crop, "snap default crop null");

        ShimLogic.SnapshotReq sEmptyObj = ShimLogic.parseSnapshotReq(utf8("  {}  "));
        assertEquals(ShimLogic.HYD1_SNAP_FMT_PNG, sEmptyObj.formatCode, "snap empty obj png");
        assertNull(sEmptyObj.crop, "snap empty obj crop null");

        ShimLogic.SnapshotReq sNullCrop = ShimLogic.parseSnapshotReq(utf8("{\"crop\":null}"));
        assertNull(sNullCrop.crop, "snap explicit null crop");

        ShimLogic.SnapshotReq sJpg = ShimLogic.parseSnapshotReq(
                utf8("{\"display_id\":2,\"format\":\"jpg\",\"quality\":75,\"max_size\":1024}"));
        assertEquals(2, sJpg.displayId, "snap jpg displayId");
        assertEquals(ShimLogic.HYD1_SNAP_FMT_JPEG, sJpg.formatCode, "snap jpg code");
        assertEquals(75, sJpg.quality, "snap jpg quality");
        assertEquals(1024, sJpg.maxSize, "snap jpg maxSize");

        ShimLogic.SnapshotReq sJpeg = ShimLogic.parseSnapshotReq(utf8("{\"format\":\"JPEG\"}"));
        assertEquals(ShimLogic.HYD1_SNAP_FMT_JPEG, sJpeg.formatCode, "snap JPEG case-insensitive");

        ShimLogic.SnapshotReq sRgba = ShimLogic.parseSnapshotReq(utf8("{\"format\":\"rgba\"}"));
        assertEquals(ShimLogic.HYD1_SNAP_FMT_RGBA, sRgba.formatCode, "snap rgba code");
        ShimLogic.SnapshotReq sRgbaUpper = ShimLogic.parseSnapshotReq(utf8("{\"format\":\"RGBA\"}"));
        assertEquals(ShimLogic.HYD1_SNAP_FMT_RGBA, sRgbaUpper.formatCode, "snap RGBA case-insensitive");

        ShimLogic.SnapshotReq sWebp = ShimLogic.parseSnapshotReq(
                utf8("{\"format\":\"webp\",\"quality\":82,\"crop\":{\"x\":10,\"y\":20,\"w\":300,\"h\":400},\"max_size\":200}"));
        assertEquals(ShimLogic.HYD1_SNAP_FMT_WEBP, sWebp.formatCode, "snap webp code");
        assertEquals(82, sWebp.quality, "snap webp quality");
        assertEquals(200, sWebp.maxSize, "snap webp maxSize");
        assertTrue(sWebp.crop != null, "snap webp crop present");
        assertEquals(10, sWebp.crop.x, "snap crop x");
        assertEquals(20, sWebp.crop.y, "snap crop y");
        assertEquals(300, sWebp.crop.w, "snap crop w");
        assertEquals(400, sWebp.crop.h, "snap crop h");

        ShimLogic.SnapshotReq sWebpUpper = ShimLogic.parseSnapshotReq(utf8("{\"format\":\"WEBP\"}"));
        assertEquals(ShimLogic.HYD1_SNAP_FMT_WEBP, sWebpUpper.formatCode, "snap WEBP case-insensitive");

        ShimLogic.SnapshotReq sTinyCrop = ShimLogic.parseSnapshotReq(
                utf8("{\"crop\":{\"x\":0,\"y\":0,\"w\":1,\"h\":1}}"));
        assertTrue(sTinyCrop.crop != null && sTinyCrop.crop.x == 0 && sTinyCrop.crop.y == 0
                && sTinyCrop.crop.w == 1 && sTinyCrop.crop.h == 1, "snap zero-origin 1x1 crop");

        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"format\":\"avif\"}")), "snap reject avif");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"quality\":0}")), "snap reject quality 0");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"quality\":101}")), "snap reject quality 101");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"display_id\":-1}")), "snap reject negative display_id");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"max_size\":-5}")), "snap reject negative max_size");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"quality\":90.5}")), "snap reject float quality");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("[]")), "snap reject json array");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{} trailing")), "snap reject trailing garbage");

        // Snapshot crop validation
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"crop\":[]}")), "crop reject array");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"crop\":\"10,20,30,40\"}")), "crop reject string");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"crop\":123}")), "crop reject int");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"crop\":true}")), "crop reject bool");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"crop\":{\"y\":0,\"w\":10,\"h\":10}}")), "crop reject missing x");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"crop\":{\"x\":0,\"w\":10,\"h\":10}}")), "crop reject missing y");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"crop\":{\"x\":0,\"y\":0,\"h\":10}}")), "crop reject missing w");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"crop\":{\"x\":0,\"y\":0,\"w\":10}}")), "crop reject missing h");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"crop\":{\"x\":0,\"y\":0,\"w\":10,\"h\":10,\"z\":1}}")), "crop reject unknown key");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"crop\":{\"x\":-1,\"y\":0,\"w\":10,\"h\":10}}")), "crop reject negative x");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"crop\":{\"x\":0,\"y\":-1,\"w\":10,\"h\":10}}")), "crop reject negative y");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"crop\":{\"x\":0,\"y\":0,\"w\":0,\"h\":10}}")), "crop reject zero w");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"crop\":{\"x\":0,\"y\":0,\"w\":-5,\"h\":10}}")), "crop reject negative w");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"crop\":{\"x\":0,\"y\":0,\"w\":10,\"h\":0}}")), "crop reject zero h");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"crop\":{\"x\":0,\"y\":0,\"w\":10,\"h\":-5}}")), "crop reject negative h");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"crop\":{\"x\":10.5,\"y\":0,\"w\":10,\"h\":10}}")), "crop reject float x");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"crop\":{\"x\":0,\"y\":true,\"w\":10,\"h\":10}}")), "crop reject bool y");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"crop\":{\"x\":0,\"y\":0,\"w\":\"10\",\"h\":10}}")), "crop reject string w");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"crop\":{\"x\":0,\"y\":0,\"w\":10,\"h\":null}}")), "crop reject null h");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"crop\":{\"x\":2147483647,\"y\":0,\"w\":1,\"h\":1}}")), "crop reject x+w overflow");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"crop\":{\"x\":0,\"y\":2000000000,\"w\":1,\"h\":147483648}}")), "crop reject y+h overflow");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"crop\":{\"x\":2147483648,\"y\":0,\"w\":1,\"h\":1}}")), "crop reject x out of int32");

        // Duplicate JSON keys rejected (including escaped keys and nested objects)
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"format\":\"png\",\"format\":\"webp\"}")), "reject duplicate key");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"format\":\"png\",\"for\\u006dat\":\"webp\"}")), "reject escaped duplicate key");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"format\":null,\"format\":\"png\"}")), "reject duplicate key after null");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"crop\":{\"x\":1,\"y\":2,\"w\":3,\"h\":4,\"x\":5}}")), "reject duplicate nested crop key");
        expectThrows(() -> ShimLogic.parseSnapshotReq(utf8("{\"crop\":{\"x\":1,\"\\u0078\":1,\"y\":2,\"w\":3,\"h\":4}}")), "reject escaped duplicate crop key");
        expectThrows(() -> ShimLogic.parseUiTreeReq(utf8("{\"display_id\":0,\"display_id\":1}")), "ui reject duplicate key");

        // validateCropBounds
        ShimLogic.validateCropBounds(null, 0, 0);
        ShimLogic.SnapshotReq fullCropReq = ShimLogic.parseSnapshotReq(
                utf8("{\"crop\":{\"x\":0,\"y\":0,\"w\":1080,\"h\":2400}}"));
        ShimLogic.validateCropBounds(fullCropReq.crop, 1080, 2400);
        passed++;
        ShimLogic.SnapshotReq edgeCropReq = ShimLogic.parseSnapshotReq(
                utf8("{\"crop\":{\"x\":100,\"y\":200,\"w\":980,\"h\":2200}}"));
        ShimLogic.validateCropBounds(edgeCropReq.crop, 1080, 2400);
        passed++;
        ShimLogic.SnapshotReq overRightReq = ShimLogic.parseSnapshotReq(
                utf8("{\"crop\":{\"x\":100,\"y\":200,\"w\":981,\"h\":2200}}"));
        expectThrows(() -> ShimLogic.validateCropBounds(overRightReq.crop, 1080, 2400), "crop bounds reject +1px right");
        ShimLogic.SnapshotReq overBottomReq = ShimLogic.parseSnapshotReq(
                utf8("{\"crop\":{\"x\":100,\"y\":200,\"w\":980,\"h\":2201}}"));
        expectThrows(() -> ShimLogic.validateCropBounds(overBottomReq.crop, 1080, 2400), "crop bounds reject +1px bottom");
        expectThrows(() -> ShimLogic.validateCropBounds(edgeCropReq.crop, 0, 2400), "crop bounds reject zero displayW");
        expectThrows(() -> ShimLogic.validateCropBounds(edgeCropReq.crop, 1080, 0), "crop bounds reject zero displayH");
        expectThrows(() -> ShimLogic.validateCropBounds(edgeCropReq.crop, -1, 2400), "crop bounds reject negative displayW");

        // computeFrameScale edge cases
        assertNear(1.0, ShimLogic.computeFrameScale(1080, 2400, 0), "frameScale maxSize=0");
        assertNear(1.0, ShimLogic.computeFrameScale(1080, 2400, -10), "frameScale maxSize<0");
        assertNear(1.0, ShimLogic.computeFrameScale(1080, 2400, 2400), "frameScale maxSize==maxDim");
        assertNear(1.0, ShimLogic.computeFrameScale(800, 600, 1200), "frameScale maxSize>maxDim");
        assertNear(0.5, ShimLogic.computeFrameScale(1080, 2400, 1200), "frameScale portrait 0.5");
        assertNear(0.25, ShimLogic.computeFrameScale(2400, 1080, 600), "frameScale landscape 0.25");
        float nonExactScale = ShimLogic.computeFrameScale(1000, 500, 333);
        assertTrue(nonExactScale > 0.0f && nonExactScale <= 1.0f, "frameScale non-exact in (0, 1]");
        assertNear(333.0 / 1000.0, nonExactScale, "frameScale non-exact value");
        float tinyEdgeScale = ShimLogic.computeFrameScale(1, 1_000_000, 1);
        assertTrue(tinyEdgeScale > 0.0f && tinyEdgeScale < 1.0f, "frameScale 1px tiny edge in (0, 1)");
        assertNear(1.0 / 1_000_000.0, tinyEdgeScale, "frameScale 1px tiny edge value");
        expectThrows(() -> ShimLogic.computeFrameScale(0, 100, 50), "frameScale reject zero srcW");
        expectThrows(() -> ShimLogic.computeFrameScale(100, 0, 50), "frameScale reject zero srcH");
        expectThrows(() -> ShimLogic.computeFrameScale(-10, 100, 50), "frameScale reject negative srcW");

        // B4: planSnapshotCapture across portrait, rotated landscape, crop-only, crop+scale, and bounds checks
        expectThrows(() -> ShimLogic.planSnapshotCapture(1080, 2400, null), "plan rejects null req");

        ShimLogic.SnapshotCapturePlan portUnscaled = ShimLogic.planSnapshotCapture(
                1080, 2400, ShimLogic.parseSnapshotReq(utf8("{}")));
        assertTrue(!portUnscaled.cropped && !portUnscaled.scaled, "plan portrait unscaled flags");
        assertEquals(1080, portUnscaled.srcW, "plan portrait unscaled srcW");
        assertEquals(2400, portUnscaled.srcH, "plan portrait unscaled srcH");
        assertEquals(1080, portUnscaled.targetW, "plan portrait unscaled targetW");
        assertEquals(2400, portUnscaled.targetH, "plan portrait unscaled targetH");
        assertNear(1.0, portUnscaled.frameScale, "plan portrait unscaled frameScale");

        ShimLogic.SnapshotCapturePlan portScaled = ShimLogic.planSnapshotCapture(
                1080, 2400, ShimLogic.parseSnapshotReq(utf8("{\"max_size\":1024}")));
        assertTrue(!portScaled.cropped && portScaled.scaled, "plan portrait scaled flags");
        assertEquals(1080, portScaled.srcW, "plan portrait scaled srcW");
        assertEquals(2400, portScaled.srcH, "plan portrait scaled srcH");
        assertEquals(461, portScaled.targetW, "plan portrait scaled targetW");
        assertEquals(1024, portScaled.targetH, "plan portrait scaled targetH");
        assertNear(1024.0 / 2400.0, portScaled.frameScale, "plan portrait scaled frameScale");

        ShimLogic.SnapshotCapturePlan cropOnly = ShimLogic.planSnapshotCapture(
                1080, 2400, ShimLogic.parseSnapshotReq(
                        utf8("{\"crop\":{\"x\":100,\"y\":200,\"w\":400,\"h\":600}}")));
        assertTrue(cropOnly.cropped && !cropOnly.scaled, "plan crop-only flags");
        assertEquals(400, cropOnly.srcW, "plan crop-only srcW");
        assertEquals(600, cropOnly.srcH, "plan crop-only srcH");
        assertEquals(400, cropOnly.targetW, "plan crop-only targetW");
        assertEquals(600, cropOnly.targetH, "plan crop-only targetH");
        assertNear(1.0, cropOnly.frameScale, "plan crop-only frameScale");

        ShimLogic.SnapshotCapturePlan cropScaled = ShimLogic.planSnapshotCapture(
                1080, 2400, ShimLogic.parseSnapshotReq(
                        utf8("{\"crop\":{\"x\":100,\"y\":200,\"w\":800,\"h\":1200},\"max_size\":600}")));
        assertTrue(cropScaled.cropped && cropScaled.scaled, "plan crop+scale flags");
        assertEquals(800, cropScaled.srcW, "plan crop+scale srcW");
        assertEquals(1200, cropScaled.srcH, "plan crop+scale srcH");
        assertEquals(400, cropScaled.targetW, "plan crop+scale targetW");
        assertEquals(600, cropScaled.targetH, "plan crop+scale targetH");
        assertNear(0.5, cropScaled.frameScale, "plan crop+scale frameScale");

        ShimLogic.SnapshotCapturePlan landCropOnly = ShimLogic.planSnapshotCapture(
                2400, 1080, ShimLogic.parseSnapshotReq(
                        utf8("{\"crop\":{\"x\":1400,\"y\":100,\"w\":900,\"h\":600}}")));
        assertTrue(landCropOnly.cropped && !landCropOnly.scaled, "plan landscape crop-only flags");
        assertEquals(900, landCropOnly.targetW, "plan landscape crop-only targetW");
        assertEquals(600, landCropOnly.targetH, "plan landscape crop-only targetH");
        assertNear(1.0, landCropOnly.frameScale, "plan landscape crop-only frameScale");

        ShimLogic.SnapshotCapturePlan landCropScaled = ShimLogic.planSnapshotCapture(
                2400, 1080, ShimLogic.parseSnapshotReq(
                        utf8("{\"crop\":{\"x\":400,\"y\":80,\"w\":1600,\"h\":800},\"max_size\":800}")));
        assertTrue(landCropScaled.cropped && landCropScaled.scaled, "plan landscape crop+scale flags");
        assertEquals(800, landCropScaled.targetW, "plan landscape crop+scale targetW");
        assertEquals(400, landCropScaled.targetH, "plan landscape crop+scale targetH");
        assertNear(0.5, landCropScaled.frameScale, "plan landscape crop+scale frameScale");

        ShimLogic.SnapshotReq portraitBadCrop = ShimLogic.parseSnapshotReq(
                utf8("{\"crop\":{\"x\":100,\"y\":200,\"w\":981,\"h\":600}}"));
        expectThrows(() -> ShimLogic.planSnapshotCapture(1080, 2400, portraitBadCrop),
                "plan rejects out-of-bounds crop on portrait display");
        ShimLogic.SnapshotReq landscapeBadCrop = ShimLogic.parseSnapshotReq(
                utf8("{\"crop\":{\"x\":100,\"y\":200,\"w\":400,\"h\":881}}"));
        expectThrows(() -> ShimLogic.planSnapshotCapture(2400, 1080, landscapeBadCrop),
                "plan rejects out-of-bounds crop on rotated landscape display");
        ShimLogic.SnapshotCapturePlan unknownDisplayCrop = ShimLogic.planSnapshotCapture(
                0, 0, ShimLogic.parseSnapshotReq(
                        utf8("{\"crop\":{\"x\":100,\"y\":200,\"w\":800,\"h\":1200},\"max_size\":600}")));
        assertTrue(unknownDisplayCrop.cropped && unknownDisplayCrop.scaled
                && unknownDisplayCrop.targetW == 400 && unknownDisplayCrop.targetH == 600,
                "plan defers display bounds check when display size unknown");
        ShimLogic.SnapshotCapturePlan unknownDisplayFull = ShimLogic.planSnapshotCapture(
                0, 0, ShimLogic.parseSnapshotReq(utf8("{\"max_size\":600}")));
        assertTrue(!unknownDisplayFull.cropped && !unknownDisplayFull.scaled
                && unknownDisplayFull.targetW == 0 && unknownDisplayFull.targetH == 0,
                "plan leaves target 0x0 when uncropped and display size unknown");

        // B4: isSnapshotBufferDimsValid
        assertFalse(ShimLogic.isSnapshotBufferDimsValid(0, 600, 400, 600, false), "dims reject actualW=0");
        assertFalse(ShimLogic.isSnapshotBufferDimsValid(400, 0, 400, 600, true), "dims reject actualH=0");
        assertFalse(ShimLogic.isSnapshotBufferDimsValid(400, 600, -1, 600, false), "dims reject expectedW<=0");
        assertFalse(ShimLogic.isSnapshotBufferDimsValid(400, 600, 400, 0, true), "dims reject expectedH<=0");

        assertTrue(ShimLogic.isSnapshotBufferDimsValid(400, 600, 400, 600, false), "dims exact match unscaled");
        assertTrue(ShimLogic.isSnapshotBufferDimsValid(400, 600, 400, 600, true), "dims exact match scaled");

        assertTrue(ShimLogic.isSnapshotBufferDimsValid(401, 599, 400, 600, true), "dims +1/-1px allowed when scaled");
        assertTrue(ShimLogic.isSnapshotBufferDimsValid(402, 598, 400, 600, true), "dims +2/-2px allowed when scaled");
        assertFalse(ShimLogic.isSnapshotBufferDimsValid(403, 600, 400, 600, true), "dims +3px rejected when scaled");
        assertFalse(ShimLogic.isSnapshotBufferDimsValid(401, 600, 400, 600, false), "dims +1px rejected when unscaled");
        assertFalse(ShimLogic.isSnapshotBufferDimsValid(400, 599, 400, 600, false), "dims -1px rejected when unscaled");

        assertFalse(ShimLogic.isSnapshotBufferDimsValid(1080, 2400, 400, 600, false), "dims full-display buffer fails crop-only");
        assertFalse(ShimLogic.isSnapshotBufferDimsValid(1080, 2400, 400, 600, true), "dims full-display buffer fails crop+scale");
        assertFalse(ShimLogic.isSnapshotBufferDimsValid(200, 300, 400, 600, true), "dims double-scaled buffer fails");
        assertFalse(ShimLogic.isSnapshotBufferDimsValid(600, 400, 400, 600, true), "dims rotated aspect ratio fails");
        assertFalse(ShimLogic.isSnapshotBufferDimsValid(3, 5, 5, 3, true), "dims orientation mismatch fails when > 4");
        assertTrue(ShimLogic.isSnapshotBufferDimsValid(4, 3, 3, 4, true), "dims tiny <=4x4 skips orientation check");
        assertFalse(ShimLogic.isSnapshotBufferDimsValid(102, 16, 100, 16, true), "dims aspect drift > 0.05 fails when min>=16");
        assertTrue(ShimLogic.isSnapshotBufferDimsValid(100, 16, 100, 16, true), "dims exact wide thin strip passes when min>=16");

        // Snapshot 12-byte big-endian response header encoding
        byte[] img = new byte[]{(byte) 0x89, 0x50, 0x4E, 0x47};
        byte[] encoded = ShimLogic.encodeSnapshotResponse(1080, 2400, ShimLogic.HYD1_SNAP_FMT_PNG, img);
        assertEquals(16, encoded.length, "snap resp len");
        assertEquals(1080, ShimLogic.getI32Be(encoded, 0), "snap resp width BE");
        assertEquals(2400, ShimLogic.getI32Be(encoded, 4), "snap resp height BE");
        assertEquals(1, encoded[8] & 0xFF, "snap resp format");
        assertEquals(0, encoded[9] & 0xFF, "snap resp reserved0");
        assertEquals(0, ShimLogic.getU16Be(encoded, 10), "snap resp reserved1");
        assertEquals(0x89, encoded[12] & 0xFF, "snap resp payload byte 0");
        byte[] rgbaEncoded = ShimLogic.encodeSnapshotResponse(1, 1, ShimLogic.HYD1_SNAP_FMT_RGBA, new byte[]{1, 2, 3, 4});
        assertEquals(16, rgbaEncoded.length, "snap rgba resp len");
        assertEquals(ShimLogic.HYD1_SNAP_FMT_RGBA, rgbaEncoded[8] & 0xFF, "snap rgba resp format");
        byte[] webpPayload = new byte[]{'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'E', 'B', 'P'};
        byte[] webpEncoded = ShimLogic.encodeSnapshotResponse(320, 240, ShimLogic.HYD1_SNAP_FMT_WEBP, webpPayload);
        assertEquals(12 + webpPayload.length, webpEncoded.length, "snap webp resp len");
        assertEquals(320, ShimLogic.getI32Be(webpEncoded, 0), "snap webp resp width BE");
        assertEquals(240, ShimLogic.getI32Be(webpEncoded, 4), "snap webp resp height BE");
        assertEquals(ShimLogic.HYD1_SNAP_FMT_WEBP, webpEncoded[8] & 0xFF, "snap webp resp format");
        assertEquals('R', webpEncoded[12] & 0xFF, "snap webp resp payload byte 0");
        expectThrows(() -> ShimLogic.encodeSnapshotResponse(-1, 100, 1, img), "snap encode negative width");
        expectThrows(() -> ShimLogic.encodeSnapshotResponse(100, 100, 0, img), "snap encode bad fmt 0");
        expectThrows(() -> ShimLogic.encodeSnapshotResponse(100, 100, 5, img), "snap encode bad fmt 5");

        // M6: HYD1_MAX_RPC_BODY_LEN boundary (HYD1_MAX_PAYLOAD_LEN - 4 succeeds, - 3 fails).
        int maxSnapImgLen = ShimLogic.HYD1_MAX_RPC_BODY_LEN - ShimLogic.HYD1_SNAP_HEADER_LEN;
        byte[] maxOk = ShimLogic.encodeSnapshotResponse(1, 1, ShimLogic.HYD1_SNAP_FMT_RGBA, new byte[maxSnapImgLen]);
        assertEquals(ShimLogic.HYD1_MAX_RPC_BODY_LEN, maxOk.length, "snap encode max rpc body boundary");
        assertTrue(4L + maxOk.length <= ShimLogic.HYD1_MAX_PAYLOAD_LEN, "snap max rpc body fits HYD1_MAX_PAYLOAD_LEN");
        expectThrows(() -> ShimLogic.encodeSnapshotResponse(1, 1, ShimLogic.HYD1_SNAP_FMT_RGBA, new byte[maxSnapImgLen + 1]),
                "snap encode rejects HYD1_MAX_PAYLOAD_LEN - 3");

        // Scaled size calculation
        int[] sc0 = ShimLogic.computeScaledSize(1080, 2400, 0);
        assertTrue(sc0[0] == 1080 && sc0[1] == 2400, "scale maxSize=0 unchanged");
        int[] sc1 = ShimLogic.computeScaledSize(1080, 2400, 1200);
        assertTrue(sc1[0] == 540 && sc1[1] == 1200, "scale 1080x2400 -> 540x1200");
        int[] sc2 = ShimLogic.computeScaledSize(800, 600, 1200);
        assertTrue(sc2[0] == 800 && sc2[1] == 600, "scale already smaller unchanged");

        // UI tree request parsing
        ShimLogic.UiTreeReq uDef = ShimLogic.parseUiTreeReq(utf8("{}"));
        assertEquals(0, uDef.displayId, "ui default displayId");
        assertEquals(48, uDef.maxDepth, "ui default maxDepth");
        assertEquals(2000, uDef.maxNodes, "ui default maxNodes");
        assertFalse(uDef.includeInvisible, "ui default includeInvisible");

        ShimLogic.UiTreeReq uCustom = ShimLogic.parseUiTreeReq(
                utf8("{\"display_id\":1,\"max_depth\":60,\"max_nodes\":10000,\"include_invisible\":true}"));
        assertEquals(1, uCustom.displayId, "ui custom displayId");
        assertEquals(60, uCustom.maxDepth, "ui custom maxDepth");
        assertEquals(10000, uCustom.maxNodes, "ui custom maxNodes");
        assertTrue(uCustom.includeInvisible, "ui custom includeInvisible");

        expectThrows(() -> ShimLogic.parseUiTreeReq(utf8("{\"max_depth\":0}")), "ui reject depth 0");
        expectThrows(() -> ShimLogic.parseUiTreeReq(utf8("{\"max_depth\":61}")), "ui reject depth 61");
        expectThrows(() -> ShimLogic.parseUiTreeReq(utf8("{\"max_nodes\":0}")), "ui reject nodes 0");
        expectThrows(() -> ShimLogic.parseUiTreeReq(utf8("{\"max_nodes\":10001}")), "ui reject nodes 10001");
        expectThrows(() -> ShimLogic.parseUiTreeReq(utf8("{\"include_invisible\":\"yes\"}")), "ui reject string bool");

        // Input RPC parsing
        ShimLogic.InputReq tap = ShimLogic.parseInputReq(utf8("{\"kind\":\"tap\",\"x\":540,\"y\":1200,\"display_id\":0}"));
        assertEquals("tap", tap.kind, "input tap kind");
        assertTrue(tap.x == 540 && tap.y == 1200 && tap.displayId == 0, "input tap coords");

        ShimLogic.InputReq swipe = ShimLogic.parseInputReq(
                utf8("{\"kind\":\"swipe\",\"x1\":100,\"y1\":1800,\"x2\":100,\"y2\":400,\"duration_ms\":300}"));
        assertEquals("swipe", swipe.kind, "input swipe kind");
        assertTrue(swipe.x1 == 100 && swipe.y1 == 1800 && swipe.x2 == 100 && swipe.y2 == 400, "input swipe coords");
        assertEquals(300, swipe.durationMs, "input swipe duration");

        ShimLogic.InputReq swipeDef = ShimLogic.parseInputReq(
                utf8("{\"kind\":\"swipe\",\"x1\":0,\"y1\":0,\"x2\":50,\"y2\":50}"));
        assertEquals(250, swipeDef.durationMs, "input swipe default duration");

        ShimLogic.InputReq key = ShimLogic.parseInputReq(utf8("{\"kind\":\"key\",\"keycode\":4}"));
        assertEquals("key", key.kind, "input key kind");
        assertEquals(4, key.keycode, "input key keycode");

        ShimLogic.InputReq txt = ShimLogic.parseInputReq(utf8("{\"kind\":\"text\",\"text\":\"hello\\nworld\"}"));
        assertEquals("text", txt.kind, "input text kind");
        assertEquals("hello\nworld", txt.text, "input text unescaped");

        expectThrows(() -> ShimLogic.parseInputReq(new byte[0]), "input reject empty");
        expectThrows(() -> ShimLogic.parseInputReq(utf8("{\"kind\":\"pinch\"}")), "input reject unknown kind");
        expectThrows(() -> ShimLogic.parseInputReq(utf8("{\"kind\":\"tap\",\"x\":-1,\"y\":10}")), "input reject negative x");
        expectThrows(() -> ShimLogic.parseInputReq(utf8("{\"kind\":\"tap\",\"x\":10}")), "input reject missing y");
        expectThrows(() -> ShimLogic.parseInputReq(utf8("{\"kind\":\"swipe\",\"x1\":0,\"y1\":0,\"x2\":1,\"y2\":1,\"duration_ms\":0}")), "input reject duration 0");
        expectThrows(() -> ShimLogic.parseInputReq(utf8("{\"kind\":\"swipe\",\"x1\":0,\"y1\":0,\"x2\":1,\"y2\":1,\"duration_ms\":5001}")), "input reject duration 5001");
        expectThrows(() -> ShimLogic.parseInputReq(utf8("{\"kind\":\"key\",\"keycode\":-4}")), "input reject negative keycode");
        expectThrows(() -> ShimLogic.parseInputReq(utf8("{\"kind\":\"text\",\"text\":\"\"}")), "input reject empty text");
        expectThrows(() -> ShimLogic.parseInputReq(utf8("{\"kind\":\"text\",\"text\":\"a\\u0000b\"}")), "input reject NUL text");
        StringBuilder tooLong = new StringBuilder(4120);
        tooLong.append("{\"kind\":\"text\",\"text\":\"");
        for (int i = 0; i < 4097; i++) { tooLong.append('x'); }
        tooLong.append("\"}");
        expectThrows(() -> ShimLogic.parseInputReq(utf8(tooLong.toString())), "input reject text > 4096");

        // Open URL parsing and redaction
        ShimLogic.OpenUrlReq url = ShimLogic.parseOpenUrlReq(
                utf8("{\"url\":\"https://example.com/path?token=secret#frag\",\"display_id\":1}"));
        assertEquals("https://example.com/path?token=secret#frag", url.url, "open_url value");
        assertEquals(1, url.displayId, "open_url displayId");
        assertEquals("https://example.com/path", ShimLogic.redactUrl(url.url), "redactUrl strips query and fragment");
        assertEquals("https://example.com/a", ShimLogic.redactUrl("https://example.com/a#frag?q=1"), "redactUrl strips fragment before query");
        assertEquals("https://example.com", ShimLogic.redactUrl("https://example.com"), "redactUrl preserves clean url");
        expectThrows(() -> ShimLogic.parseOpenUrlReq(utf8("{\"url\":\"\"}")), "open_url reject empty");
        expectThrows(() -> ShimLogic.parseOpenUrlReq(utf8("{\"url\":\"https://a\\nb\"}")), "open_url reject control char");
        expectThrows(() -> ShimLogic.parseOpenUrlReq(utf8("{\"url\":\"https://a\\u007fb\"}")), "open_url reject DEL");

        // Launch App parsing
        ShimLogic.LaunchAppReq app = ShimLogic.parseLaunchAppReq(
                utf8("{\"package\":\"com.android.settings_2\",\"force_stop\":true,\"display_id\":0}"));
        assertEquals("com.android.settings_2", app.pkg, "launch_app pkg");
        assertTrue(app.forceStop, "launch_app forceStop");
        expectThrows(() -> ShimLogic.parseLaunchAppReq(utf8("{\"package\":\"\"}")), "launch_app reject empty pkg");
        expectThrows(() -> ShimLogic.parseLaunchAppReq(utf8("{\"package\":\"com.evil;rm\"}")), "launch_app reject semicolon");
        expectThrows(() -> ShimLogic.parseLaunchAppReq(utf8("{\"package\":\"com/evil\"}")), "launch_app reject slash");
        StringBuilder longPkg = new StringBuilder(300);
        longPkg.append("{\"package\":\"");
        for (int i = 0; i < 257; i++) { longPkg.append('a'); }
        longPkg.append("\"}");
        expectThrows(() -> ShimLogic.parseLaunchAppReq(utf8(longPkg.toString())), "launch_app reject pkg > 256");

        // Device Info parsing + invalid UTF-8 / malformed JSON
        ShimLogic.parseDeviceInfoReq(new byte[0]);
        ShimLogic.parseDeviceInfoReq(utf8("{}"));
        expectThrows(() -> ShimLogic.parseDeviceInfoReq(new byte[]{(byte) 0xFF, (byte) 0xFE}), "reject invalid UTF-8");
        expectThrows(() -> ShimLogic.parseDeviceInfoReq(utf8("{\"a\":1,}")), "reject trailing comma");
    }

    private static void expectThrows(Runnable r, String msg) {
        try {
            r.run();
        } catch (IllegalArgumentException expected) {
            passed++;
            return;
        }
        throw new AssertionError("FAILED (expected IllegalArgumentException): " + msg);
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
