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
        testWave2RefSnapshotSelectorsWaitSemanticBatch();
        testWave2ReviewExecutionRegressions();
        testWave3ObservabilityRpcs();
        testWarmEncoderAndCodecRegistry();
        testPhase4PrewarmSnapPoolAndEventStream();
        testV5DisplayRpcAndFnv1a();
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

    private static void testWave2RefSnapshotSelectorsWaitSemanticBatch() {
        // Wave 2 opcode constants
        assertEquals(16, ShimLogic.HYD1_RPC_WAIT, "opcode wait");
        assertEquals(17, ShimLogic.HYD1_RPC_SEMANTIC_ACTION, "opcode semantic_action");
        assertEquals(18, ShimLogic.HYD1_RPC_BATCH, "opcode batch");

        // UiTreeReq compact flag
        ShimLogic.UiTreeReq uCompactDef = ShimLogic.parseUiTreeReq(utf8("{}"));
        assertFalse(uCompactDef.compact, "ui compact default false");
        ShimLogic.UiTreeReq uCompactFalse = ShimLogic.parseUiTreeReq(utf8("{\"compact\":false}"));
        assertFalse(uCompactFalse.compact, "ui compact explicit false");
        ShimLogic.UiTreeReq uCompactTrue = ShimLogic.parseUiTreeReq(utf8("{\"compact\":true,\"max_nodes\":50}"));
        assertTrue(uCompactTrue.compact, "ui compact explicit true");
        assertEquals(50, uCompactTrue.maxNodes, "ui compact max_nodes");
        expectThrows(() -> ShimLogic.parseUiTreeReq(utf8("{\"compact\":\"yes\"}")), "ui compact reject string");
        expectThrows(() -> ShimLogic.parseUiTreeReq(utf8("{\"compact\":true,\"compact\":false}")), "ui compact reject dup");

        // isMeaningfulUiNode boundary cases
        assertFalse(ShimLogic.isMeaningfulUiNode(10, 10, 10, 50, "ok", "", "", true, false, false, false, false, false),
                "zero-width node not meaningful");
        assertFalse(ShimLogic.isMeaningfulUiNode(10, 20, 50, 20, "ok", "", "", true, false, false, false, false, false),
                "zero-height node not meaningful");
        assertFalse(ShimLogic.isMeaningfulUiNode(50, 10, 10, 40, "ok", "", "", true, false, false, false, false, false),
                "inverted-x bounds not meaningful");
        assertFalse(ShimLogic.isMeaningfulUiNode(0, 0, 100, 100, "", "", "", false, false, false, false, false, false),
                "empty container wrapper not meaningful");
        assertFalse(ShimLogic.isMeaningfulUiNode(0, 0, 100, 100, "   ", "\t\n", " ", false, false, false, false, false, false),
                "whitespace-only metadata not meaningful");
        assertTrue(ShimLogic.isMeaningfulUiNode(0, 0, 100, 100, "", "", "", true, false, false, false, false, false),
                "clickable meaningful");
        assertTrue(ShimLogic.isMeaningfulUiNode(0, 0, 100, 100, "", "", "", false, true, false, false, false, false),
                "scrollable meaningful");
        assertTrue(ShimLogic.isMeaningfulUiNode(0, 0, 100, 100, "", "", "", false, false, true, false, false, false),
                "focused meaningful");
        assertTrue(ShimLogic.isMeaningfulUiNode(0, 0, 100, 100, "", "", "", false, false, false, true, false, false),
                "selected meaningful");
        assertTrue(ShimLogic.isMeaningfulUiNode(0, 0, 100, 100, "", "", "", false, false, false, false, true, false),
                "checked meaningful");
        assertTrue(ShimLogic.isMeaningfulUiNode(0, 0, 100, 100, "", "", "", false, false, false, false, false, true),
                "editable meaningful");
        assertTrue(ShimLogic.isMeaningfulUiNode(0, 0, 10, 10, "Save", "", "", false, false, false, false, false, false),
                "text-only meaningful");
        assertTrue(ShimLogic.isMeaningfulUiNode(0, 0, 10, 10, "", "Close", "", false, false, false, false, false, false),
                "content_desc-only meaningful");
        assertTrue(ShimLogic.isMeaningfulUiNode(0, 0, 10, 10, "", "", "com.a:id/b", false, false, false, false, false, false),
                "resource_id-only meaningful");

        // SnapshotCache monotonic IDs with boot-gen prefix, staleness, display isolation, bounded eviction at 16
        ShimLogic.SnapshotCache cache = new ShimLogic.SnapshotCache(ShimLogic.MAX_SNAPSHOT_CACHE, "g01234567-");
        ShimLogic.RefLookupResult emptyLookup = cache.resolve(0, null, "@e1");
        assertFalse(emptyLookup.ok, "empty cache fails");
        assertEquals("stale_ref", emptyLookup.code, "empty cache returns stale_ref");

        java.util.Map<String, ShimLogic.CachedRefTarget> refs1 = new java.util.LinkedHashMap<>();
        refs1.put("@e1", new ShimLogic.CachedRefTarget(
                "@e1", 0, 10, 20, 110, 70, "android.widget.Button", "com.app", "OK", "", "com.app:id/ok",
                true, false, false, 0));
        String s1 = cache.record(0, refs1);
        assertEquals("g01234567-s1", s1, "first snapshot g01234567-s1");
        assertEquals("g01234567-s1", cache.latestSnapshotId(0), "latest display 0 is g01234567-s1");

        ShimLogic.RefLookupResult hit1 = cache.resolve(0, "g01234567-s1", "@e1");
        assertTrue(hit1.ok && hit1.target != null && "OK".equals(hit1.target.text), "resolve s1 @e1");
        ShimLogic.RefLookupResult hitLatest = cache.resolve(0, null, "@e1");
        assertTrue(hitLatest.ok && "g01234567-s1".equals(hitLatest.snapshotId), "resolve omitted snapshot_id uses latest");
        ShimLogic.RefLookupResult missRef = cache.resolve(0, "g01234567-s1", "@e9");
        assertFalse(missRef.ok, "unknown @e9 rejected");
        assertEquals("not_found", missRef.code, "unknown @e9 returns not_found");
        ShimLogic.RefLookupResult wrongDisp = cache.resolve(1, "g01234567-s1", "@e1");
        assertFalse(wrongDisp.ok, "cross-display snapshot rejected");
        assertEquals("stale_ref", wrongDisp.code, "cross-display snapshot code stale_ref");
        ShimLogic.RefLookupResult bareLegacy = cache.resolve(0, "s1", "@e1");
        assertFalse(bareLegacy.ok, "bare legacy s1 rejected");
        assertEquals("stale_ref", bareLegacy.code, "bare legacy s1 stale_ref");

        String s2 = cache.record(0, refs1);
        assertEquals("g01234567-s2", s2, "second snapshot g01234567-s2");
        ShimLogic.RefLookupResult stale1 = cache.resolve(0, "g01234567-s1", "@e1");
        assertFalse(stale1.ok, "s1 stale once s2 recorded");
        assertEquals("stale_ref", stale1.code, "s1 stale code");
        assertTrue(cache.resolve(0, "g01234567-s2", "@e1").ok, "s2 active");

        // Display 1 snapshot does not invalidate display 0's s2
        String s3Disp1 = cache.record(1, refs1);
        assertEquals("g01234567-s3", s3Disp1, "third snapshot g01234567-s3 on display 1");
        assertTrue(cache.resolve(0, "g01234567-s2", "@e1").ok, "display 0 s2 still latest after display 1 s3");
        assertTrue(cache.resolve(1, "g01234567-s3", "@e1").ok, "display 1 s3 latest");

        // Evict s1 and s2 by pushing 15 more snapshots on display 1 (total 18 > 16)
        for (int i = 0; i < 15; i++) {
            cache.record(1, refs1);
        }
        assertEquals(16, cache.size(), "cache bounded at 16");
        ShimLogic.RefLookupResult evictedDisp0 = cache.resolve(0, null, "@e1");
        assertFalse(evictedDisp0.ok, "evicted display 0 latest rejected");
        assertEquals("stale_ref", evictedDisp0.code, "evicted display 0 latest stale_ref");
        ShimLogic.RefLookupResult evictedExplicit = cache.resolve(1, "g01234567-s3", "@e1");
        assertFalse(evictedExplicit.ok, "evicted s3 rejected");
        assertEquals("stale_ref", evictedExplicit.code, "evicted s3 stale_ref");
        assertTrue(cache.resolve(1, "g01234567-s18", "@e1").ok, "latest s18 resolves");

        // isValidRef & UiSelector parsing & validation
        assertTrue(ShimLogic.isValidRef("@e1"), "valid @e1");
        assertTrue(ShimLogic.isValidRef("@e42"), "valid @e42");
        assertFalse(ShimLogic.isValidRef(null), "reject null ref");
        assertFalse(ShimLogic.isValidRef(""), "reject empty ref");
        assertFalse(ShimLogic.isValidRef("@e0"), "reject @e0");
        assertFalse(ShimLogic.isValidRef("@e01"), "reject @e01");
        assertFalse(ShimLogic.isValidRef("e1"), "reject e1 without @");
        assertFalse(ShimLogic.isValidRef("@e"), "reject @e");
        assertFalse(ShimLogic.isValidRef("@e1a"), "reject @e1a");

        ShimLogic.UiSelector selRef = ShimLogic.parseUiSelector(utf8("{\"ref\":\"@e4\",\"snapshot_id\":\"s2\"}"));
        assertEquals("@e4", selRef.ref, "selector ref");
        assertEquals("s2", selRef.snapshotId, "selector snapshot_id");
        assertEquals(0, selRef.index, "selector default index");

        ShimLogic.UiSelector selFull = ShimLogic.parseUiSelector(utf8(
                "{\"text\":\"Save\",\"text_contains\":\"av\",\"resource_id\":\"save_btn\","
                        + "\"content_desc\":\"Save item\",\"class_name\":\"Button\",\"role\":\"button\",\"index\":2,"
                        + "\"clickable\":true,\"enabled\":false}"));
        assertEquals("Save", selFull.text, "sel text");
        assertEquals("av", selFull.textContains, "sel text_contains");
        assertEquals("save_btn", selFull.resourceId, "sel resource_id");
        assertEquals("Save item", selFull.contentDesc, "sel content_desc");
        assertEquals("Button", selFull.className, "sel class_name");
        assertEquals("button", selFull.role, "sel role");
        assertEquals(2, selFull.index, "sel index");
        assertEquals(Boolean.TRUE, selFull.clickable, "sel clickable");
        assertEquals(Boolean.FALSE, selFull.enabled, "sel enabled");

        expectThrows(() -> ShimLogic.parseUiSelector(utf8("{}")), "empty selector rejected");
        expectThrows(() -> ShimLogic.parseUiSelector(utf8("{\"index\":0}")), "index-only selector rejected");
        expectThrows(() -> ShimLogic.parseUiSelector(utf8("{\"snapshot_id\":\"s1\"}")), "snapshot_id without ref rejected");
        expectThrows(() -> ShimLogic.parseUiSelector(utf8("{\"ref\":\"@e0\"}")), "selector @e0 rejected");
        expectThrows(() -> ShimLogic.parseUiSelector(utf8("{\"ref\":\"@e1\",\"index\":1}")), "ref with index>0 rejected");
        expectThrows(() -> ShimLogic.parseUiSelector(utf8("{\"text\":\"a\",\"index\":-1}")), "negative index rejected");
        expectThrows(() -> ShimLogic.parseUiSelector(utf8("{\"text\":\"a\",\"index\":10001}")), "index > 10000 rejected");
        expectThrows(() -> ShimLogic.parseUiSelector(utf8("{\"bogus\":1}")), "unknown selector key rejected");
        expectThrows(() -> ShimLogic.parseUiSelector(utf8("{\"text\":\"a\",\"text\":\"b\"}")), "duplicate selector key rejected");
        expectThrows(() -> ShimLogic.parseUiSelector(utf8("{\"text\":\"a\",\"t\\u0065xt\":\"b\"}")), "escaped dup selector key rejected");
        expectThrows(() -> ShimLogic.parseUiSelector(utf8("{\"clickable\":\"true\"}")), "string clickable rejected");
        expectThrows(() -> ShimLogic.parseUiSelector(utf8("{\"text\":123}")), "int text rejected");
        expectThrows(() -> ShimLogic.parseUiSelector(utf8("{\"role\":\"\"}")), "empty role rejected");
        expectThrows(() -> ShimLogic.parseUiSelector(utf8("{\"role\":\"   \"}")), "blank role rejected");
        expectThrows(() -> ShimLogic.parseUiSelector(utf8("{\"role\":123}")), "int role rejected");
        expectThrows(() -> ShimLogic.parseUiSelector(utf8("{\"role\":\"button\",\"role\":\"text\"}")), "duplicate role key rejected");

        // matchesSelector
        assertTrue(ShimLogic.matchesSelector(
                ShimLogic.parseUiSelector(utf8("{\"text\":\"Submit\"}")),
                "android.widget.Button", "Submit", "", "com.app:id/btn", true, true), "exact text match");
        assertFalse(ShimLogic.matchesSelector(
                ShimLogic.parseUiSelector(utf8("{\"text\":\"Submit\"}")),
                "android.widget.Button", "Submit Now", "", "com.app:id/btn", true, true), "exact text rejects substring");
        assertTrue(ShimLogic.matchesSelector(
                ShimLogic.parseUiSelector(utf8("{\"text_contains\":\"mit\"}")),
                "android.widget.Button", "Submit Now", "", "", true, true), "text_contains match");
        assertTrue(ShimLogic.matchesSelector(
                ShimLogic.parseUiSelector(utf8("{\"resource_id\":\"submit\"}")),
                "android.widget.Button", "", "", "com.example:id/submit", true, true), "short resource_id match");
        assertFalse(ShimLogic.matchesSelector(
                ShimLogic.parseUiSelector(utf8("{\"resource_id\":\"submit\"}")),
                "android.widget.Button", "", "", "com.example:id/my_submit", true, true), "short resource_id whole token");
        assertTrue(ShimLogic.matchesSelector(
                ShimLogic.parseUiSelector(utf8("{\"resource_id\":\"com.example:id/submit\"}")),
                "android.widget.Button", "", "", "com.example:id/submit", true, true), "full resource_id match");
        assertTrue(ShimLogic.matchesSelector(
                ShimLogic.parseUiSelector(utf8("{\"class_name\":\"Button\"}")),
                "android.widget.Button", "", "", "", true, true), "short class_name match");
        assertFalse(ShimLogic.matchesSelector(
                ShimLogic.parseUiSelector(utf8("{\"class_name\":\"Button\"}")),
                "android.widget.ImageButton", "", "", "", true, true), "short class_name whole token");
        assertTrue(ShimLogic.matchesSelector(
                ShimLogic.parseUiSelector(utf8("{\"content_desc\":\"Back\",\"clickable\":true,\"enabled\":false}")),
                "android.widget.ImageView", "", "Back", "", true, false), "combined desc+flags match");
        assertFalse(ShimLogic.matchesSelector(
                ShimLogic.parseUiSelector(utf8("{\"content_desc\":\"Back\",\"enabled\":true}")),
                "android.widget.ImageView", "", "Back", "", true, false), "enabled mismatch rejected");

        // M5: role selector matching across canonical Android widget classes and fallbacks
        assertTrue(ShimLogic.matchesSelector(
                ShimLogic.parseUiSelector(utf8("{\"role\":\"button\"}")),
                "android.widget.Button", "OK", "", "", true, true), "role button matches Button");
        assertTrue(ShimLogic.matchesRole("android.widget.ImageButton", "button"), "role button matches ImageButton");
        assertTrue(ShimLogic.matchesRole("com.google.android.material.button.MaterialButton", "Button"), "role Button case-insensitive MaterialButton");
        assertTrue(ShimLogic.matchesRole("androidx.appcompat.widget.AppCompatButton", " button "), "role trimmed button matches AppCompatButton");
        assertTrue(ShimLogic.matchesRole("com.google.android.material.floatingactionbutton.FloatingActionButton", "button"), "role button matches FAB");
        assertFalse(ShimLogic.matchesRole("android.widget.RadioButton", "button"), "role button rejects RadioButton");
        assertFalse(ShimLogic.matchesRole("android.widget.ButtonBar", "button"), "role button rejects ButtonBar substring");
        assertTrue(ShimLogic.matchesRole("android.widget.CheckBox", "checkbox"), "role checkbox matches CheckBox");
        assertTrue(ShimLogic.matchesRole("com.google.android.material.checkbox.MaterialCheckBox", "checkbox"), "role checkbox matches MaterialCheckBox");
        assertTrue(ShimLogic.matchesRole("android.widget.EditText", "edit_text"), "role edit_text matches EditText");
        assertTrue(ShimLogic.matchesRole("android.widget.AutoCompleteTextView", "input"), "role input matches AutoCompleteTextView");
        assertTrue(ShimLogic.matchesRole("com.google.android.material.textfield.TextInputEditText", "textbox"), "role textbox matches TextInputEditText");
        assertFalse(ShimLogic.matchesRole("android.widget.TextView", "edit_text"), "role edit_text rejects TextView");
        assertTrue(ShimLogic.matchesRole("android.widget.TextView", "text"), "role text matches TextView");
        assertTrue(ShimLogic.matchesRole("com.google.android.material.textview.MaterialTextView", "text"), "role text matches MaterialTextView");
        assertFalse(ShimLogic.matchesRole("android.widget.Button", "text"), "role text rejects Button");
        assertFalse(ShimLogic.matchesRole("android.widget.EditText", "text"), "role text rejects EditText");
        assertTrue(ShimLogic.matchesRole("android.widget.ImageView", "image"), "role image matches ImageView");
        assertFalse(ShimLogic.matchesRole("android.widget.ImageButton", "image"), "role image rejects ImageButton");
        assertTrue(ShimLogic.matchesRole("android.widget.Switch", "switch"), "role switch matches Switch");
        assertTrue(ShimLogic.matchesRole("androidx.appcompat.widget.SwitchCompat", "switch"), "role switch matches SwitchCompat");
        assertTrue(ShimLogic.matchesRole("com.google.android.material.materialswitch.MaterialSwitch", "switch"), "role switch matches MaterialSwitch");
        assertTrue(ShimLogic.matchesRole("android.widget.ToggleButton", "toggle"), "role toggle matches ToggleButton");
        assertTrue(ShimLogic.matchesRole("androidx.appcompat.widget.SwitchCompat", "toggle"), "role toggle matches SwitchCompat");
        assertTrue(ShimLogic.matchesRole("android.widget.ListView", "list"), "role list matches ListView");
        assertTrue(ShimLogic.matchesRole("androidx.recyclerview.widget.RecyclerView", "list"), "role list matches RecyclerView");
        assertTrue(ShimLogic.matchesRole("android.widget.ScrollView", "scroll"), "role scroll matches ScrollView");
        assertTrue(ShimLogic.matchesRole("android.widget.HorizontalScrollView", "scroll"), "role scroll matches HorizontalScrollView");
        assertTrue(ShimLogic.matchesRole("androidx.core.widget.NestedScrollView", "scroll"), "role scroll matches NestedScrollView");
        assertTrue(ShimLogic.matchesRole("android.widget.TabWidget", "tab"), "role tab matches TabWidget");
        assertTrue(ShimLogic.matchesRole("com.google.android.material.tabs.TabLayout$TabView", "tab"), "role tab matches TabLayout$TabView");
        assertTrue(ShimLogic.matchesRole("android.widget.RadioButton", "radio"), "role radio matches RadioButton");
        assertTrue(ShimLogic.matchesRole("android.widget.SeekBar", "seekbar"), "role seekbar matches SeekBar");
        assertTrue(ShimLogic.matchesRole("com.google.android.material.slider.Slider", "slider"), "role slider matches Slider");
        assertTrue(ShimLogic.matchesRole("android.webkit.WebView", "webview"), "role webview matches WebView");
        assertTrue(ShimLogic.matchesRole("android.app.AlertDialog", "dialog"), "role dialog matches AlertDialog");
        assertTrue(ShimLogic.matchesRole("android.widget.Spinner", "Spinner"), "role fallback exact simple class name");
        assertFalse(ShimLogic.matchesRole("android.widget.Spinner", "Spin"), "role fallback rejects substring");
        assertTrue(ShimLogic.matchesRole("android.widget.Spinner", "android.widget.Spinner"), "role fallback exact FQCN");
        assertFalse(ShimLogic.matchesRole("com.other.Spinner", "android.widget.Spinner"), "role fallback FQCN rejects wrong pkg");
        assertFalse(ShimLogic.matchesRole(null, "button"), "role rejects null className");
        assertFalse(ShimLogic.matchesRole("android.widget.Button", null), "role rejects null role");
        assertFalse(ShimLogic.matchesRole("android.widget.Button", "  "), "role rejects blank role");
        assertFalse(ShimLogic.matchesRole("android.widget.", "button"), "role rejects trailing dot className");
        assertFalse(ShimLogic.matchesSelector(
                ShimLogic.parseUiSelector(utf8("{\"role\":\"button\",\"text\":\"Save\"}")),
                "android.widget.TextView", "Save", "", "", true, true), "combined role+text rejects wrong role");
        assertTrue(ShimLogic.matchesSelector(
                ShimLogic.parseUiSelector(utf8("{\"role\":\"button\",\"text\":\"Save\"}")),
                "com.google.android.material.button.MaterialButton", "Save", "", "", true, true), "combined role+text matches");

        // matchesCachedRefTarget + distance scoring
        ShimLogic.CachedRefTarget targetBtn = new ShimLogic.CachedRefTarget(
                "@e1", 0, 100, 200, 300, 280, "android.widget.Button", "com.app", "Save", "Save btn",
                "com.app:id/save", true, false, false, 0);
        ShimLogic.UiNodeSnapshot exactLive = new ShimLogic.UiNodeSnapshot(
                104, 202, 304, 282, "android.widget.Button", "com.app", "Save", "Save btn",
                "com.app:id/save", true, false, true, false, false, false, false);
        assertTrue(ShimLogic.matchesCachedRefTarget(targetBtn, exactLive), "cached ref matches live node");
        ShimLogic.UiNodeSnapshot driftedText = new ShimLogic.UiNodeSnapshot(
                100, 200, 300, 280, "android.widget.Button", "com.app", "Delete", "Save btn",
                "com.app:id/save", true, false, true, false, false, false, false);
        assertFalse(ShimLogic.matchesCachedRefTarget(targetBtn, driftedText), "cached ref rejects drifted text");
        ShimLogic.UiNodeSnapshot driftedId = new ShimLogic.UiNodeSnapshot(
                100, 200, 300, 280, "android.widget.Button", "com.app", "Save", "Save btn",
                "com.app:id/other", true, false, true, false, false, false, false);
        assertFalse(ShimLogic.matchesCachedRefTarget(targetBtn, driftedId), "cached ref rejects drifted id");
        ShimLogic.UiNodeSnapshot driftedPkg = new ShimLogic.UiNodeSnapshot(
                100, 200, 300, 280, "android.widget.Button", "com.other", "Save", "Save btn",
                "com.app:id/save", true, false, true, false, false, false, false);
        assertFalse(ShimLogic.matchesCachedRefTarget(targetBtn, driftedPkg), "cached ref rejects drifted package");
        ShimLogic.UiNodeSnapshot zeroBounds = new ShimLogic.UiNodeSnapshot(
                100, 200, 100, 280, "android.widget.Button", "com.app", "Save", "Save btn",
                "com.app:id/save", true, false, true, false, false, false, false);
        assertFalse(ShimLogic.matchesCachedRefTarget(targetBtn, zeroBounds), "cached ref rejects empty bounds");

        // EditText originally empty matches after text entered if resourceId+class match
        ShimLogic.CachedRefTarget targetEdit = new ShimLogic.CachedRefTarget(
                "@e2", 0, 10, 10, 200, 60, "android.widget.EditText", "com.app", "", "",
                "com.app:id/email", true, false, true, 0);
        ShimLogic.UiNodeSnapshot filledEdit = new ShimLogic.UiNodeSnapshot(
                10, 10, 200, 60, "android.widget.EditText", "com.app", "a@b.com", "",
                "com.app:id/email", true, false, true, true, false, false, true);
        assertTrue(ShimLogic.matchesCachedRefTarget(targetEdit, filledEdit), "empty edit ref matches after fill");

        // Interactive-only node with no text/desc/resId checks flags
        ShimLogic.CachedRefTarget targetIcon = new ShimLogic.CachedRefTarget(
                "@e3", 0, 0, 0, 50, 50, "android.view.View", "com.app", "", "", "", true, false, false, 0);
        ShimLogic.UiNodeSnapshot nonClickIcon = new ShimLogic.UiNodeSnapshot(
                0, 0, 50, 50, "android.view.View", "com.app", "", "", "", false, false, true, false, false, false, false);
        assertFalse(ShimLogic.matchesCachedRefTarget(targetIcon, nonClickIcon), "interactive-only ref checks flags");

        ShimLogic.UiNodeSnapshot farLive = new ShimLogic.UiNodeSnapshot(
                500, 600, 700, 680, "android.widget.Button", "com.app", "Save", "Save btn",
                "com.app:id/save", true, false, true, false, false, false, false);
        assertTrue(ShimLogic.cachedRefDistanceSq(targetBtn, exactLive)
                < ShimLogic.cachedRefDistanceSq(targetBtn, farLive), "distanceSq picks closer sibling");

        // Fnv1a64 determinism and boundary framing
        ShimLogic.Fnv1a64 h1 = new ShimLogic.Fnv1a64();
        h1.updateString("ab");
        h1.updateString("c");
        ShimLogic.Fnv1a64 h2 = new ShimLogic.Fnv1a64();
        h2.updateString("a");
        h2.updateString("bc");
        assertTrue(h1.digest() != h2.digest(), "Fnv1a64 length-prefixed strings differ");

        // WaitReq parsing & validation
        ShimLogic.WaitReq wForSel = ShimLogic.parseWaitReq(utf8(
                "{\"mode\":\"for\",\"selector\":{\"text\":\"Done\"},\"condition\":\"enabled\",\"timeout_ms\":1200}"));
        assertEquals("for", wForSel.mode, "wait for mode");
        assertEquals("enabled", wForSel.condition, "wait enabled condition");
        assertEquals(1200, wForSel.timeoutMs, "wait timeout");
        assertEquals(150, wForSel.quietMs, "wait default quiet_ms");
        assertTrue(wForSel.selector != null && "Done".equals(wForSel.selector.text), "wait selector");

        ShimLogic.WaitReq wForAct = ShimLogic.parseWaitReq(utf8(
                "{\"mode\":\"for\",\"activity\":\"com.app/.MainActivity\",\"timeout_ms\":1}"));
        assertEquals("com.app/.MainActivity", wForAct.activity, "wait activity");
        assertEquals(1, wForAct.timeoutMs, "wait min timeout 1");
        assertEquals("present", wForAct.condition, "wait default condition present");

        ShimLogic.WaitReq wIdle = ShimLogic.parseWaitReq(utf8(
                "{\"mode\":\"idle\",\"quiet_ms\":10,\"timeout_ms\":30000}"));
        assertEquals("idle", wIdle.mode, "wait idle");
        assertEquals(10, wIdle.quietMs, "wait min quiet_ms 10");
        assertEquals(30000, wIdle.timeoutMs, "wait max timeout 30000");

        ShimLogic.WaitReq wChange = ShimLogic.parseWaitReq(utf8("{\"mode\":\"change\",\"quiet_ms\":10000}"));
        assertEquals("change", wChange.mode, "wait change");
        assertEquals(10000, wChange.quietMs, "wait max quiet_ms 10000");

        expectThrows(() -> ShimLogic.parseWaitReq(utf8("{\"mode\":\"for\"}")), "wait for requires selector or activity");
        expectThrows(() -> ShimLogic.parseWaitReq(utf8("{\"mode\":\"for\",\"activity\":\"\"}")), "wait for empty activity rejected");
        expectThrows(() -> ShimLogic.parseWaitReq(utf8("{\"mode\":\"sleep\"}")), "wait invalid mode rejected");
        expectThrows(() -> ShimLogic.parseWaitReq(utf8("{\"mode\":\"idle\",\"timeout_ms\":0}")), "wait timeout 0 rejected");
        expectThrows(() -> ShimLogic.parseWaitReq(utf8("{\"mode\":\"idle\",\"timeout_ms\":30001}")), "wait timeout 30001 rejected");
        expectThrows(() -> ShimLogic.parseWaitReq(utf8("{\"mode\":\"idle\",\"quiet_ms\":9}")), "wait quiet 9 rejected");
        expectThrows(() -> ShimLogic.parseWaitReq(utf8("{\"mode\":\"idle\",\"quiet_ms\":10001}")), "wait quiet 10001 rejected");
        expectThrows(() -> ShimLogic.parseWaitReq(utf8("{\"mode\":\"for\",\"activity\":\"a\",\"condition\":\"visible\"}")), "wait bad condition rejected");
        expectThrows(() -> ShimLogic.parseWaitReq(utf8("{\"mode\":\"for\",\"activity\":\"a\\nb\"}")), "wait activity control char rejected");
        expectThrows(() -> ShimLogic.parseWaitReq(utf8("{\"mode\":\"idle\",\"extra\":1}")), "wait unknown key rejected");
        expectThrows(() -> ShimLogic.parseWaitReq(utf8("{\"mode\":\"idle\",\"mode\":\"change\"}")), "wait dup key rejected");
        StringBuilder longAct = new StringBuilder(300);
        longAct.append("{\"mode\":\"for\",\"activity\":\"");
        for (int i = 0; i < 257; i++) { longAct.append('a'); }
        longAct.append("\"}");
        expectThrows(() -> ShimLogic.parseWaitReq(utf8(longAct.toString())), "wait activity > 256 rejected");

        // SemanticActionReq parsing & validation
        ShimLogic.SemanticActionReq semTap = ShimLogic.parseSemanticActionReq(utf8(
                "{\"action\":\"tap\",\"selector\":{\"ref\":\"@e3\",\"snapshot_id\":\"s1\"}}"));
        assertEquals("tap", semTap.action, "sem tap");
        assertEquals("@e3", semTap.selector.ref, "sem tap ref");
        assertEquals(600, semTap.durationMs, "sem default duration_ms");
        assertEquals(5, semTap.maxScrolls, "sem default max_scrolls");
        assertEquals("down", semTap.direction, "sem default direction");
        assertTrue(semTap.clear, "sem default clear");

        ShimLogic.SemanticActionReq semLong = ShimLogic.parseSemanticActionReq(utf8(
                "{\"action\":\"long_press\",\"selector\":{\"text\":\"Hold\"},\"duration_ms\":5000}"));
        assertEquals(5000, semLong.durationMs, "sem long_press max 5000");

        ShimLogic.SemanticActionReq semFill = ShimLogic.parseSemanticActionReq(utf8(
                "{\"action\":\"fill\",\"selector\":{\"resource_id\":\"email\"},\"value\":\"\",\"clear\":false}"));
        assertEquals("fill", semFill.action, "sem fill");
        assertEquals("", semFill.value, "sem fill allows empty value");
        assertFalse(semFill.clear, "sem fill clear false");

        ShimLogic.SemanticActionReq semScroll = ShimLogic.parseSemanticActionReq(utf8(
                "{\"action\":\"scroll_to\",\"selector\":{\"text_contains\":\"Terms\"},\"max_scrolls\":20,\"direction\":\"right\"}"));
        assertEquals(20, semScroll.maxScrolls, "sem scroll max 20");
        assertEquals("right", semScroll.direction, "sem scroll right");

        expectThrows(() -> ShimLogic.parseSemanticActionReq(utf8("{\"action\":\"tap\"}")), "sem missing selector rejected");
        expectThrows(() -> ShimLogic.parseSemanticActionReq(utf8("{\"action\":\"tap\",\"selector\":{}}")), "sem empty selector rejected");
        expectThrows(() -> ShimLogic.parseSemanticActionReq(utf8("{\"action\":\"drag\",\"selector\":{\"text\":\"x\"}}")), "sem bad action rejected");
        expectThrows(() -> ShimLogic.parseSemanticActionReq(utf8("{\"action\":\"fill\",\"selector\":{\"text\":\"x\"}}")), "sem fill missing value rejected");
        expectThrows(() -> ShimLogic.parseSemanticActionReq(utf8("{\"action\":\"fill\",\"selector\":{\"text\":\"x\"},\"value\":\"a\\u0000b\"}")), "sem fill NUL rejected");
        expectThrows(() -> ShimLogic.parseSemanticActionReq(utf8("{\"action\":\"scroll_to\",\"selector\":{\"text\":\"x\"},\"max_scrolls\":0}")), "sem scroll 0 rejected");
        expectThrows(() -> ShimLogic.parseSemanticActionReq(utf8("{\"action\":\"scroll_to\",\"selector\":{\"text\":\"x\"},\"max_scrolls\":21}")), "sem scroll 21 rejected");
        expectThrows(() -> ShimLogic.parseSemanticActionReq(utf8("{\"action\":\"scroll_to\",\"selector\":{\"text\":\"x\"},\"direction\":\"diag\"}")), "sem bad direction rejected");
        expectThrows(() -> ShimLogic.parseSemanticActionReq(utf8("{\"action\":\"long_press\",\"selector\":{\"text\":\"x\"},\"duration_ms\":99}")), "sem long_press 99 rejected");
        expectThrows(() -> ShimLogic.parseSemanticActionReq(utf8("{\"action\":\"long_press\",\"selector\":{\"text\":\"x\"},\"duration_ms\":5001}")), "sem long_press 5001 rejected");
        expectThrows(() -> ShimLogic.parseSemanticActionReq(utf8("{\"action\":\"tap\",\"selector\":{\"text\":\"x\"},\"unknown\":1}")), "sem unknown key rejected");
        StringBuilder longVal = new StringBuilder(4150);
        longVal.append("{\"action\":\"fill\",\"selector\":{\"text\":\"x\"},\"value\":\"");
        for (int i = 0; i < 4097; i++) { longVal.append('v'); }
        longVal.append("\"}");
        expectThrows(() -> ShimLogic.parseSemanticActionReq(utf8(longVal.toString())), "sem fill value > 4096 rejected");

        // resolveKeyName
        assertEquals(3, ShimLogic.resolveKeyName("home"), "key home");
        assertEquals(4, ShimLogic.resolveKeyName("BACK"), "key BACK");
        assertEquals(66, ShimLogic.resolveKeyName("enter"), "key enter");
        assertEquals(66, ShimLogic.resolveKeyName("KEYCODE_ENTER"), "key KEYCODE_ENTER");
        assertEquals(67, ShimLogic.resolveKeyName("backspace"), "key backspace");
        assertEquals(187, ShimLogic.resolveKeyName("recents"), "key recents");
        assertEquals(29, ShimLogic.resolveKeyName("a"), "key a");
        assertEquals(7, ShimLogic.resolveKeyName("0"), "key 0");
        expectThrows(() -> ShimLogic.resolveKeyName(""), "key empty rejected");
        expectThrows(() -> ShimLogic.resolveKeyName("super_invalid_key"), "key unknown rejected");

        // encodeBase64 RFC 4648 golden vectors
        assertEquals("", ShimLogic.encodeBase64(new byte[0]), "b64 empty");
        assertEquals("Zg==", ShimLogic.encodeBase64(utf8("f")), "b64 f");
        assertEquals("Zm8=", ShimLogic.encodeBase64(utf8("fo")), "b64 fo");
        assertEquals("Zm9v", ShimLogic.encodeBase64(utf8("foo")), "b64 foo");
        assertEquals("Zm9vYg==", ShimLogic.encodeBase64(utf8("foob")), "b64 foob");
        assertEquals("Zm9vYmE=", ShimLogic.encodeBase64(utf8("fooba")), "b64 fooba");
        assertEquals("Zm9vYmFy", ShimLogic.encodeBase64(utf8("foobar")), "b64 foobar");
        assertEquals("//4A", ShimLogic.encodeBase64(new byte[]{(byte) 0xFF, (byte) 0xFE, 0x00}), "b64 binary");
        assertEquals("Zm8=", ShimLogic.encodeBase64(utf8("xfooy"), 1, 2), "b64 slice");

        // BatchReq with all 10 supported ops + display_id inheritance/override
        ShimLogic.BatchReq batch = ShimLogic.parseBatchReq(utf8(
                "{\"display_id\":2,\"timeout_ms\":15000,\"capture_on_error\":true,\"steps\":["
                        + "{\"op\":\"tap\",\"x\":10,\"y\":20},"
                        + "{\"op\":\"swipe\",\"x1\":1,\"y1\":2,\"x2\":3,\"y2\":4,\"duration_ms\":100},"
                        + "{\"op\":\"key\",\"keycode\":4},"
                        + "{\"op\":\"key\",\"key\":\"enter\",\"display_id\":0},"
                        + "{\"op\":\"text\",\"text\":\"hello\"},"
                        + "{\"op\":\"semantic\",\"action\":\"tap\",\"selector\":{\"text\":\"OK\"}},"
                        + "{\"op\":\"open\",\"url\":\"https://example.com\"},"
                        + "{\"op\":\"launch\",\"package\":\"com.android.settings\",\"force_stop\":true},"
                        + "{\"op\":\"wait\",\"mode\":\"idle\",\"quiet_ms\":50},"
                        + "{\"op\":\"ui\"},"
                        + "{\"op\":\"shot\"}"
                        + "]}"));
        assertEquals(2, batch.displayId, "batch display_id");
        assertEquals(15000, batch.timeoutMs, "batch timeout_ms");
        assertTrue(batch.captureOnError, "batch capture_on_error");
        assertEquals(11, batch.steps.size(), "batch 11 steps");
        assertEquals(2, batch.steps.get(0).displayId, "step 0 inherits display_id 2");
        assertEquals(0, batch.steps.get(3).displayId, "step 3 overrides display_id 0");
        assertEquals(66, batch.steps.get(3).inputReq.keycode, "step 3 resolved enter keycode 66");
        assertFalse(batch.steps.get(9).uiTreeReq.compact, "batch ui default compact=false");
        assertEquals(ShimLogic.HYD1_SNAP_FMT_PNG, batch.steps.get(10).snapshotReq.formatCode, "batch shot default png");

        // Batch bounds: 32 ok, 0 and 33 rejected, timeout bounds
        StringBuilder b32 = new StringBuilder();
        b32.append("{\"timeout_ms\":60000,\"steps\":[");
        for (int i = 0; i < 32; i++) {
            if (i > 0) { b32.append(','); }
            b32.append("{\"op\":\"tap\",\"x\":1,\"y\":1}");
        }
        b32.append("]}");
        assertEquals(32, ShimLogic.parseBatchReq(utf8(b32.toString())).steps.size(), "batch 32 steps ok");
        assertEquals(1, ShimLogic.parseBatchReq(utf8("{\"timeout_ms\":1,\"steps\":[{\"op\":\"ui\",\"compact\":true}]}")).timeoutMs,
                "batch min timeout 1");

        StringBuilder b33 = new StringBuilder();
        b33.append("{\"steps\":[");
        for (int i = 0; i < 33; i++) {
            if (i > 0) { b33.append(','); }
            b33.append("{\"op\":\"tap\",\"x\":1,\"y\":1}");
        }
        b33.append("]}");
        expectThrows(() -> ShimLogic.parseBatchReq(utf8(b33.toString())), "batch 33 steps rejected");
        expectThrows(() -> ShimLogic.parseBatchReq(utf8("{\"steps\":[]}")), "batch 0 steps rejected");
        expectThrows(() -> ShimLogic.parseBatchReq(utf8("{\"timeout_ms\":0,\"steps\":[{\"op\":\"ui\"}]}")), "batch timeout 0 rejected");
        expectThrows(() -> ShimLogic.parseBatchReq(utf8("{\"timeout_ms\":60001,\"steps\":[{\"op\":\"ui\"}]}")), "batch timeout 60001 rejected");
        expectThrows(() -> ShimLogic.parseBatchReq(utf8("{\"unknown\":1,\"steps\":[{\"op\":\"ui\"}]}")), "batch unknown top key rejected");
        expectThrows(() -> ShimLogic.parseBatchReq(utf8("{\"steps\":[{\"op\":\"tap\",\"x\":1,\"y\":2,\"extra\":3}]}")), "batch unknown step key rejected");
        expectThrows(() -> ShimLogic.parseBatchReq(utf8("{\"steps\":[{\"op\":\"key\",\"keycode\":4,\"key\":\"back\"}]}")), "batch ambiguous key rejected");
        expectThrows(() -> ShimLogic.parseBatchReq(utf8("{\"steps\":[{\"op\":\"key\"}]}")), "batch missing key rejected");
        // Step 5 invalid fails whole batch eagerly
        expectThrows(() -> ShimLogic.parseBatchReq(utf8(
                "{\"steps\":["
                        + "{\"op\":\"tap\",\"x\":1,\"y\":1},"
                        + "{\"op\":\"tap\",\"x\":2,\"y\":2},"
                        + "{\"op\":\"tap\",\"x\":3,\"y\":3},"
                        + "{\"op\":\"tap\",\"x\":4,\"y\":4},"
                        + "{\"op\":\"tap\",\"x\":5,\"y\":5},"
                        + "{\"op\":\"semantic\",\"action\":\"fill\",\"selector\":{\"text\":\"x\"}}"
                        + "]}")), "batch invalid step 5 fails eagerly");

        // Key name aliases and activity short/full component matching
        assertEquals(187, ShimLogic.resolveKeyName("recent"), "resolveKeyName recent");
        assertEquals(187, ShimLogic.resolveKeyName("recents"), "resolveKeyName recents");
        assertEquals(187, ShimLogic.resolveKeyName("overview"), "resolveKeyName overview");
        assertEquals(85, ShimLogic.resolveKeyName("play_pause"), "resolveKeyName play_pause");
        assertEquals(88, ShimLogic.resolveKeyName("media_prev"), "resolveKeyName media_prev");

        assertTrue(ShimLogic.matchesActivity(
                "com.example.shop/com.example.shop.CheckoutActivity",
                "com.example.shop/.CheckoutActivity",
                "", "", "com.example.shop/.CheckoutActivity"), "matchesActivity short component");
        assertTrue(ShimLogic.matchesActivity(
                "com.example.shop/com.example.shop.CheckoutActivity",
                "com.example.shop/.CheckoutActivity",
                "", "", ".CheckoutActivity"), "matchesActivity short suffix");
        assertTrue(ShimLogic.matchesActivity(
                "com.example.shop/com.example.shop.CheckoutActivity",
                "com.example.shop/.CheckoutActivity",
                "", "", "com.example.shop/com.example.shop.CheckoutActivity"), "matchesActivity full component");
        assertFalse(ShimLogic.matchesActivity(
                "com.example.shop/com.example.shop.HomeActivity",
                "com.example.shop/.HomeActivity",
                "com.example.shop", "com.example.shop.CheckoutActivity",
                ".CheckoutActivity"), "matchesActivity prefers live fg over stale event");
        assertTrue(ShimLogic.matchesActivity(
                "", "",
                "com.example.shop", "com.example.shop.CheckoutActivity",
                "com.example.shop/.CheckoutActivity"), "matchesActivity falls back to event short component");
        assertFalse(ShimLogic.matchesActivity(
                "", "", "", "", ".CheckoutActivity"), "matchesActivity empty returns false");
    }

    private static void testWave2ReviewExecutionRegressions() {
        testB1FillNoReplayAndFallback();
        testB3CrossClientMutationIsolation();
        testB4StrictGestureAndLockDeadlines();
        testB5CachedRefIdentityAndBootPrefix();
        testB6PeerDisconnectCancelsWaitAndSuppressesNextStep();
        testM1ExactDispatchedTracking();
        testM2EventDrivenWaitsAndPostExpiry();
        testM6BatchResponseByteBudget();
        testN1LatestByDisplayBounded();
    }

    private static void testB1FillNoReplayAndFallback() {
        // 1. ACTION_SET_TEXT throws -> dispatched=true, NO fallback tap/key injection.
        boolean[] fallbackCalled = new boolean[1];
        ShimLogic.FillOutcome thrown = ShimLogic.executeFill(
                true, true, true, false, "old", "new",
                0L, System::currentTimeMillis, () -> false, null,
                new ShimLogic.FillOps() {
                    @Override public void focus() { throw new AssertionError("focus not expected"); }
                    @Override public boolean setText(String t) { throw new RuntimeException("binder died"); }
                    @Override public String checkFallbackTextMappable(String v) { fallbackCalled[0] = true; return null; }
                    @Override public String tap() { fallbackCalled[0] = true; return null; }
                    @Override public String selectAllAndDelete() { fallbackCalled[0] = true; return null; }
                    @Override public String injectText(String v) { fallbackCalled[0] = true; return null; }
                });
        assertFalse(thrown.ok, "B1 throwing setText fails");
        assertTrue(thrown.dispatched, "B1 throwing setText reports dispatched=true");
        assertFalse(fallbackCalled[0], "B1 throwing setText must NOT invoke fallback");

        // 2. ACTION_SET_TEXT unsupported -> skips focus/setText and runs fallback cleanly.
        java.util.List<String> trace = new java.util.ArrayList<>();
        ShimLogic.FillOutcome unsupported = ShimLogic.executeFill(
                false, false, true, false, "old", "abc",
                0L, System::currentTimeMillis, () -> false, null,
                new ShimLogic.FillOps() {
                    @Override public void focus() { trace.add("focus"); }
                    @Override public boolean setText(String t) { trace.add("setText:" + t); return true; }
                    @Override public String checkFallbackTextMappable(String v) { trace.add("check:" + v); return null; }
                    @Override public String tap() { trace.add("tap"); return null; }
                    @Override public String selectAllAndDelete() { trace.add("clear"); return null; }
                    @Override public String injectText(String v) { trace.add("inject:" + v); return null; }
                });
        assertTrue(unsupported.ok && unsupported.dispatched, "B1 unsupported setText falls back cleanly");
        assertEquals(java.util.Arrays.asList("check:abc", "tap", "clear", "inject:abc"), trace,
                "B1 unsupported fallback call order");

        // 3. Clean false return from ACTION_SET_TEXT with clear=false skips selectAllAndDelete.
        java.util.List<String> appendTrace = new java.util.ArrayList<>();
        ShimLogic.FillOutcome cleanFalse = ShimLogic.executeFill(
                true, false, false, false, "hi ", "there",
                0L, System::currentTimeMillis, () -> false, null,
                new ShimLogic.FillOps() {
                    @Override public void focus() { appendTrace.add("focus"); }
                    @Override public boolean setText(String t) { appendTrace.add("setText:" + t); return false; }
                    @Override public String checkFallbackTextMappable(String v) { appendTrace.add("check:" + v); return null; }
                    @Override public String tap() { appendTrace.add("tap"); return null; }
                    @Override public String selectAllAndDelete() { appendTrace.add("clear"); return null; }
                    @Override public String injectText(String v) { appendTrace.add("inject:" + v); return null; }
                });
        assertTrue(cleanFalse.ok && cleanFalse.dispatched, "B1 clean false falls back");
        assertEquals(java.util.Arrays.asList("focus", "setText:hi there", "check:there", "tap", "inject:there"),
                appendTrace, "B1 no-clear fallback skips select-all/delete");

        // 4. --no-clear with showingHint=true passes only value to setText (never hint + value).
        String[] seenText = new String[1];
        ShimLogic.FillOutcome hintRes = ShimLogic.executeFill(
                true, true, false, true, "Enter email", "a@b.com",
                0L, System::currentTimeMillis, () -> false, null,
                new ShimLogic.FillOps() {
                    @Override public void focus() {}
                    @Override public boolean setText(String t) { seenText[0] = t; return true; }
                    @Override public String checkFallbackTextMappable(String v) { return null; }
                    @Override public String tap() { return null; }
                    @Override public String selectAllAndDelete() { return null; }
                    @Override public String injectText(String v) { return null; }
                });
        assertTrue(hintRes.ok && hintRes.dispatched, "B1 hint fill succeeds");
        assertEquals("a@b.com", seenText[0], "B1 showingHint excluded from no-clear append");

        // 5. Fallback with unmappable text rejects before tapping (dispatched=false).
        boolean[] tapped = new boolean[1];
        ShimLogic.FillOutcome unmappable = ShimLogic.executeFill(
                false, true, true, false, "", "\u2603",
                0L, System::currentTimeMillis, () -> false, null,
                new ShimLogic.FillOps() {
                    @Override public void focus() {}
                    @Override public boolean setText(String t) { return true; }
                    @Override public String checkFallbackTextMappable(String v) { return "unmappable character in text"; }
                    @Override public String tap() { tapped[0] = true; return null; }
                    @Override public String selectAllAndDelete() { return null; }
                    @Override public String injectText(String v) { return null; }
                });
        assertFalse(unmappable.ok, "B1/M1 unmappable fallback fails");
        assertFalse(unmappable.dispatched, "B1/M1 unmappable fallback reports dispatched=false");
        assertFalse(tapped[0], "B1/M1 unmappable fallback must NOT tap");
    }

    private static void testB3CrossClientMutationIsolation() {
        ShimLogic.BatchReq mutBatch = ShimLogic.parseBatchReq(utf8(
                "{\"steps\":[{\"op\":\"tap\",\"x\":1,\"y\":1},{\"op\":\"wait\",\"mode\":\"idle\",\"quiet_ms\":20},{\"op\":\"semantic\",\"action\":\"fill\",\"selector\":{\"text\":\"Email\"},\"value\":\"a\"}]}"));
        ShimLogic.BatchReq roBatch = ShimLogic.parseBatchReq(utf8(
                "{\"steps\":[{\"op\":\"ui\"},{\"op\":\"wait\",\"mode\":\"idle\",\"quiet_ms\":20}]}"));
        assertTrue(ShimLogic.batchContainsMutation(mutBatch), "B3 mutating batch detected");
        assertFalse(ShimLogic.batchContainsMutation(roBatch), "B3 read-only batch skips mutation lock");

        final java.util.concurrent.locks.ReentrantLock lock = new java.util.concurrent.locks.ReentrantLock(true);
        final java.util.concurrent.CountDownLatch aHolding = new java.util.concurrent.CountDownLatch(1);
        final java.util.concurrent.CountDownLatch allowARelease = new java.util.concurrent.CountDownLatch(1);
        final java.util.concurrent.CountDownLatch bStarted = new java.util.concurrent.CountDownLatch(1);
        final java.util.List<String> events = java.util.Collections.synchronizedList(new java.util.ArrayList<>());
        final java.util.concurrent.atomic.AtomicReference<Throwable> threadErr =
                new java.util.concurrent.atomic.AtomicReference<>();

        Thread batchA = new Thread(() -> {
            try {
                String err = ShimLogic.acquireLockWithDeadline(
                        lock, System.currentTimeMillis() + 5000L, System::currentTimeMillis, () -> false);
                if (err != null) { throw new AssertionError("A failed to lock: " + err); }
                try {
                    events.add("A:tap");
                    aHolding.countDown();
                    if (!allowARelease.await(2, java.util.concurrent.TimeUnit.SECONDS)) {
                        throw new AssertionError("A timed out waiting to release");
                    }
                    events.add("A:fill");
                } finally {
                    lock.unlock();
                }
            } catch (Throwable t) {
                threadErr.compareAndSet(null, t);
            }
        });

        Thread clientB = new Thread(() -> {
            try {
                if (!aHolding.await(2, java.util.concurrent.TimeUnit.SECONDS)) {
                    throw new AssertionError("B timed out waiting for A");
                }
                bStarted.countDown();
                String err = ShimLogic.acquireLockWithDeadline(
                        lock, System.currentTimeMillis() + 5000L, System::currentTimeMillis, () -> false);
                if (err != null) { throw new AssertionError("B failed to lock: " + err); }
                try {
                    events.add("B:tap");
                } finally {
                    lock.unlock();
                }
            } catch (Throwable t) {
                threadErr.compareAndSet(null, t);
            }
        });

        batchA.start();
        clientB.start();
        try {
            assertTrue(aHolding.await(2, java.util.concurrent.TimeUnit.SECONDS), "B3 A acquired lock");
            assertTrue(bStarted.await(2, java.util.concurrent.TimeUnit.SECONDS), "B3 B waiting on lock");

            // Client C times out cleanly while Batch A still holds the lock.
            String cErr = ShimLogic.acquireLockWithDeadline(
                    lock, System.currentTimeMillis() + 60L, System::currentTimeMillis, () -> false);
            assertEquals("timeout", cErr, "B3 contending mutation times out cleanly");
            assertFalse(lock.isHeldByCurrentThread(), "B3 timed-out caller does not hold lock");

            // Read-only observer does not touch mutationLock and proceeds immediately while A holds it.
            assertFalse(ShimLogic.batchContainsMutation(roBatch), "B3 observer unblocked while A holds lock");
            events.add("observer:ui");

            allowARelease.countDown();
            batchA.join(2000L);
            clientB.join(2000L);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            throw new AssertionError("B3 test interrupted", e);
        }
        assertNull(threadErr.get(), "B3 worker threads clean");
        assertEquals(java.util.Arrays.asList("A:tap", "observer:ui", "A:fill", "B:tap"), events,
                "B3 Batch A isolated from Client B while observer unblocked");
    }

    private static void testB4StrictGestureAndLockDeadlines() {
        assertEquals("timeout", ShimLogic.checkGestureBudget(80L, 600, true, false),
                "B4 600ms long press rejected with 80ms remaining");
        assertNull(ShimLogic.checkGestureBudget(600L, 600, true, false),
                "B4 exact 600ms budget allowed");
        assertEquals("timeout", ShimLogic.checkGestureBudget(0L, 100, true, false),
                "B4 zero budget rejected");
        assertNull(ShimLogic.checkGestureBudget(0L, 600, false, false),
                "B4 standalone without deadline allowed");
        assertEquals("cancelled", ShimLogic.checkGestureBudget(1000L, 600, true, true),
                "B4 cancelled gesture rejected");

        // Expired deadline right after lock acquisition unlocks and reports timeout.
        java.util.concurrent.locks.ReentrantLock lock = new java.util.concurrent.locks.ReentrantLock(true);
        long[] clock = new long[]{100L};
        java.util.function.LongSupplier advClock = () -> {
            long v = clock[0];
            clock[0] += 60L; // 100 on pre-check (<150), 160 on post-lock check (>=150)
            return v;
        };
        String err = ShimLogic.acquireLockWithDeadline(lock, 150L, advClock, () -> false);
        assertEquals("timeout", err, "B4 post-lock expired deadline returns timeout");
        assertFalse(lock.isLocked(), "B4 expired acquisition releases lock");

        // Expired deadline before fill never invokes any op and returns dispatched=false.
        boolean[] called = new boolean[1];
        ShimLogic.FillOutcome expFill = ShimLogic.executeFill(
                true, true, true, false, "", "x",
                100L, () -> 100L, () -> false, null,
                new ShimLogic.FillOps() {
                    @Override public void focus() { called[0] = true; }
                    @Override public boolean setText(String t) { called[0] = true; return true; }
                    @Override public String checkFallbackTextMappable(String v) { called[0] = true; return null; }
                    @Override public String tap() { called[0] = true; return null; }
                    @Override public String selectAllAndDelete() { called[0] = true; return null; }
                    @Override public String injectText(String v) { called[0] = true; return null; }
                });
        assertFalse(expFill.ok, "B4 expired fill rejected");
        assertEquals("timeout", expFill.code, "B4 expired fill code timeout");
        assertFalse(expFill.dispatched, "B4 expired fill dispatched=false");
        assertFalse(called[0], "B4 expired fill touches zero ops");

        // Fallback tap advancing mock clock to deadline stops immediately without clear or text injection.
        long[] fillClock = new long[]{99L};
        java.util.List<String> fillTrace = new java.util.ArrayList<>();
        ShimLogic.FillOutcome tapExpFill = ShimLogic.executeFill(
                false, true, true, false, "old", "abc",
                100L, () -> fillClock[0], () -> false, null,
                new ShimLogic.FillOps() {
                    @Override public void focus() { fillTrace.add("focus"); }
                    @Override public boolean setText(String t) { fillTrace.add("setText"); return true; }
                    @Override public String checkFallbackTextMappable(String v) { fillTrace.add("check"); return null; }
                    @Override public String tap() { fillTrace.add("tap"); fillClock[0] = 100L; return null; }
                    @Override public String selectAllAndDelete() { fillTrace.add("clear"); return null; }
                    @Override public String injectText(String v) { fillTrace.add("inject"); return null; }
                });
        assertFalse(tapExpFill.ok, "B4 fallback tap expiry fails");
        assertEquals("timeout", tapExpFill.code, "B4 fallback tap expiry returns timeout");
        assertTrue(tapExpFill.dispatched, "B4 fallback tap expiry reports dispatched=true");
        assertEquals(java.util.Arrays.asList("check", "tap"), fillTrace,
                "B4 fallback tap expiry executes zero clear/inject calls");

        // No-clear fallback tap advancing mock clock to deadline skips text injection.
        long[] noClearClock = new long[]{99L};
        java.util.List<String> noClearTrace = new java.util.ArrayList<>();
        ShimLogic.FillOutcome noClearExp = ShimLogic.executeFill(
                false, true, false, false, "", "abc",
                100L, () -> noClearClock[0], () -> false, null,
                new ShimLogic.FillOps() {
                    @Override public void focus() { noClearTrace.add("focus"); }
                    @Override public boolean setText(String t) { noClearTrace.add("setText"); return true; }
                    @Override public String checkFallbackTextMappable(String v) { noClearTrace.add("check"); return null; }
                    @Override public String tap() { noClearTrace.add("tap"); noClearClock[0] = 100L; return null; }
                    @Override public String selectAllAndDelete() { noClearTrace.add("clear"); return null; }
                    @Override public String injectText(String v) { noClearTrace.add("inject"); return null; }
                });
        assertFalse(noClearExp.ok, "B4 no-clear fallback tap expiry fails");
        assertEquals("timeout", noClearExp.code, "B4 no-clear fallback tap expiry returns timeout");
        assertTrue(noClearExp.dispatched, "B4 no-clear fallback tap expiry reports dispatched=true");
        assertEquals(java.util.Arrays.asList("check", "tap"), noClearTrace,
                "B4 no-clear fallback tap expiry executes zero inject calls");

        // Launch forceStop advancing mock clock past deadline stops without calling startActivity.
        long[] launchClock = new long[]{99L};
        java.util.List<String> launchTrace = new java.util.ArrayList<>();
        ShimLogic.ActionOutcome launchExp = ShimLogic.executeLaunchApp(
                "com.android.settings", true, 100L, () -> launchClock[0], () -> false,
                new ShimLogic.LaunchAppOps() {
                    @Override public boolean resolveLaunchIntent(String pkg) { launchTrace.add("resolve"); return true; }
                    @Override public boolean forceStop(String pkg) {
                        launchTrace.add("forceStop");
                        launchClock[0] = 101L;
                        return true;
                    }
                    @Override public String startActivity(String pkg) { launchTrace.add("start"); return null; }
                });
        assertFalse(launchExp.ok, "B4 launch forceStop expiry fails");
        assertEquals("timeout", launchExp.code, "B4 launch forceStop expiry returns timeout");
        assertTrue(launchExp.dispatched, "B4 launch forceStop expiry reports dispatched=true");
        assertEquals(java.util.Arrays.asList("resolve", "forceStop"), launchTrace,
                "B4 launch forceStop expiry executes zero startActivity calls");

        // Diagnostic capture skipped when disabled, cancelled, or at/past deadline.
        assertFalse(ShimLogic.shouldCaptureOnError(false, 100L, () -> 50L, () -> false),
                "B4 diagnostic capture disabled");
        assertFalse(ShimLogic.shouldCaptureOnError(true, 100L, () -> 100L, () -> false),
                "B4 diagnostic capture blocked at deadline");
        assertFalse(ShimLogic.shouldCaptureOnError(true, 100L, () -> 101L, () -> false),
                "B4 diagnostic capture blocked past deadline");
        assertFalse(ShimLogic.shouldCaptureOnError(true, 100L, () -> 50L, () -> true),
                "B4 diagnostic capture blocked when cancelled");
        assertTrue(ShimLogic.shouldCaptureOnError(true, 100L, () -> 99L, () -> false),
                "B4 diagnostic capture allowed before deadline");

        java.util.List<String> diagTrace = new java.util.ArrayList<>();
        ShimLogic.runCaptureOnError(true, 100L, () -> 100L, () -> false,
                new ShimLogic.ErrorDiagnosticOps() {
                    @Override public void captureUi() { diagTrace.add("ui"); }
                    @Override public void captureShot() { diagTrace.add("shot"); }
                });
        assertTrue(diagTrace.isEmpty(), "B4 expired diagnostic capture skips ui and shot");

        ShimLogic.runCaptureOnError(true, 100L, () -> 50L, () -> true,
                new ShimLogic.ErrorDiagnosticOps() {
                    @Override public void captureUi() { diagTrace.add("ui"); }
                    @Override public void captureShot() { diagTrace.add("shot"); }
                });
        assertTrue(diagTrace.isEmpty(), "B4 cancelled diagnostic capture skips ui and shot");

        long[] diagClock = new long[]{95L};
        ShimLogic.runCaptureOnError(true, 100L, () -> diagClock[0], () -> false,
                new ShimLogic.ErrorDiagnosticOps() {
                    @Override public void captureUi() { diagTrace.add("ui"); diagClock[0] = 100L; }
                    @Override public void captureShot() { diagTrace.add("shot"); }
                });
        assertEquals(java.util.Collections.singletonList("ui"), diagTrace,
                "B4 diagnostic shot skipped after ui capture reaches deadline");

        diagTrace.clear();
        long[] okDiagClock = new long[]{90L};
        ShimLogic.runCaptureOnError(true, 100L, () -> okDiagClock[0], () -> false,
                new ShimLogic.ErrorDiagnosticOps() {
                    @Override public void captureUi() { diagTrace.add("ui"); okDiagClock[0] = 95L; }
                    @Override public void captureShot() { diagTrace.add("shot"); }
                });
        assertEquals(java.util.Arrays.asList("ui", "shot"), diagTrace,
                "B4 diagnostic ui and shot run before deadline");
    }

    private static void testB5CachedRefIdentityAndBootPrefix() {
        // Distinct boot-generation prefixes match ^g[0-9a-f]{8}-s1$ and differ across instances.
        ShimLogic.SnapshotCache bootA = new ShimLogic.SnapshotCache(ShimLogic.MAX_SNAPSHOT_CACHE);
        ShimLogic.SnapshotCache bootB = new ShimLogic.SnapshotCache(ShimLogic.MAX_SNAPSHOT_CACHE);
        java.util.Map<String, ShimLogic.CachedRefTarget> refs = new java.util.LinkedHashMap<>();
        refs.put("@e1", new ShimLogic.CachedRefTarget(
                "@e1", 0, 0, 100, 200, 160, "android.widget.Button", "com.app", "Delete", "",
                "com.app:id/del", true, false, false, true, 0, 2, 2, 0));
        String snapA = bootA.record(0, refs);
        String snapB = bootB.record(0, refs);
        assertTrue(snapA.matches("^g[0-9a-f]{8}-s1$"), "B5 bootA snapshot_id format: " + snapA);
        assertTrue(snapB.matches("^g[0-9a-f]{8}-s1$"), "B5 bootB snapshot_id format: " + snapB);
        assertTrue(!snapA.equals(snapB), "B5 distinct boots produce distinct snapshot IDs");
        assertEquals("stale_ref", bootB.resolve(0, snapA, "@e1").code, "B5 restarted daemon rejects old boot ref");
        assertEquals("stale_ref", bootB.resolve(0, "s1", "@e1").code, "B5 restarted daemon rejects bare s1");
        assertTrue(bootA.isLatest(0, snapA), "B5 isLatest true before update");
        String snapA2 = bootA.record(0, refs);
        assertFalse(bootA.isLatest(0, snapA), "B5 isLatest false after newer snapshot");
        assertTrue(bootA.isLatest(0, snapA2), "B5 isLatest true for newest snapshot");

        // Two identical sibling buttons: row 0 vanishes and row 1 shifts into row 0's exact bounds.
        ShimLogic.CachedRefTarget row0 = new ShimLogic.CachedRefTarget(
                "@e1", 0, 0, 100, 200, 160, "android.widget.Button", "com.app", "Delete", "",
                "com.app:id/del", true, false, false, true, 0, 2, 2, 0);
        ShimLogic.CachedRefTarget row1 = new ShimLogic.CachedRefTarget(
                "@e2", 0, 0, 200, 200, 260, "android.widget.Button", "com.app", "Delete", "",
                "com.app:id/del", true, false, false, true, 1, 2, 2, 1);

        // Both present and unshifted -> exact occurrence matched.
        ShimLogic.UiNodeSnapshot liveRow0 = new ShimLogic.UiNodeSnapshot(
                0, 100, 200, 160, "android.widget.Button", "com.app", "Delete", "",
                "com.app:id/del", true, false, true, false, false, false, false, 2, 0);
        ShimLogic.UiNodeSnapshot liveRow1 = new ShimLogic.UiNodeSnapshot(
                0, 200, 200, 260, "android.widget.Button", "com.app", "Delete", "",
                "com.app:id/del", true, false, true, false, false, false, false, 2, 1);
        java.util.List<ShimLogic.UiNodeSnapshot> both = java.util.Arrays.asList(liveRow0, liveRow1);
        assertEquals(0, ShimLogic.selectCachedRefIndex(row0, both, null).index, "B5 row 0 matches index 0");
        assertEquals(1, ShimLogic.selectCachedRefIndex(row1, both, null).index, "B5 row 1 matches index 1");

        // Row 0 vanished, row 1 shifted into row 0's exact spot (count drops 2 -> 1).
        ShimLogic.UiNodeSnapshot shiftedRow1 = new ShimLogic.UiNodeSnapshot(
                0, 100, 200, 160, "android.widget.Button", "com.app", "Delete", "",
                "com.app:id/del", true, false, true, false, false, false, false, 1, 0);
        ShimLogic.RefMatchResult vanishedRow0 = ShimLogic.selectCachedRefIndex(
                row0, java.util.Collections.singletonList(shiftedRow1), null);
        assertFalse(vanishedRow0.ok(), "B5 row 0 REJECTED when row 1 shifted into its spot");

        // Backfilled list (count stays 2) but siblingCount changed (2 -> 3) -> still rejected.
        ShimLogic.UiNodeSnapshot backfill0 = new ShimLogic.UiNodeSnapshot(
                0, 100, 200, 160, "android.widget.Button", "com.app", "Delete", "",
                "com.app:id/del", true, false, true, false, false, false, false, 3, 0);
        ShimLogic.UiNodeSnapshot backfill1 = new ShimLogic.UiNodeSnapshot(
                0, 200, 200, 260, "android.widget.Button", "com.app", "Delete", "",
                "com.app:id/del", true, false, true, false, false, false, false, 3, 1);
        assertFalse(ShimLogic.selectCachedRefIndex(row0, java.util.Arrays.asList(backfill0, backfill1), null).ok(),
                "B5 sibling count shift rejected");

        // Bounds jumped dramatically on matching duplicate -> rejected.
        ShimLogic.UiNodeSnapshot movedRow0 = new ShimLogic.UiNodeSnapshot(
                0, 300, 200, 360, "android.widget.Button", "com.app", "Delete", "",
                "com.app:id/del", true, false, true, false, false, false, false, 2, 0);
        assertFalse(ShimLogic.selectCachedRefIndex(row0, java.util.Arrays.asList(movedRow0, liveRow1), null).ok(),
                "B5 large bounds shift on duplicate rejected");

        // Truncated snapshot ref (totalMatches = -1) MUST fail closed with stale_ref even when a live
        // replacement Delete button occupies the exact original position with identical parent metadata.
        ShimLogic.CachedRefTarget truncatedRow0 = new ShimLogic.CachedRefTarget(
                "@e1", 0, 0, 100, 200, 160, "android.widget.Button", "com.app", "Delete", "",
                "com.app:id/del", true, false, false, true, 0, -1, 2, 0);
        ShimLogic.RefMatchResult truncatedMatch = ShimLogic.selectCachedRefIndex(
                truncatedRow0, java.util.Collections.singletonList(liveRow0), null);
        assertFalse(truncatedMatch.ok(), "B5 truncated snapshot ref rejected");
        assertEquals("stale_ref", truncatedMatch.code, "B5 truncated snapshot ref returns stale_ref");

        ShimLogic.CachedRefTarget zeroTotalRow0 = new ShimLogic.CachedRefTarget(
                "@e1", 0, 0, 100, 200, 160, "android.widget.Button", "com.app", "Delete", "",
                "com.app:id/del", true, false, false, true, 0, 0, 2, 0);
        ShimLogic.RefMatchResult zeroTotalMatch = ShimLogic.selectCachedRefIndex(
                zeroTotalRow0, java.util.Collections.singletonList(liveRow0), null);
        assertFalse(zeroTotalMatch.ok(), "B5 zero totalMatches ref rejected");
        assertEquals("stale_ref", zeroTotalMatch.code, "B5 zero totalMatches ref returns stale_ref");
    }

    private static void testB6PeerDisconnectCancelsWaitAndSuppressesNextStep() {
        java.util.concurrent.atomic.AtomicBoolean disconnected = new java.util.concurrent.atomic.AtomicBoolean(false);
        boolean[] listenerRemoved = new boolean[1];
        boolean[] tapExecuted = new boolean[1];
        long[] now = new long[]{0L};

        ShimLogic.WaitLoopResult waitRes = ShimLogic.runWaitForLoop(
                true, false, 0L, 5000L,
                () -> now[0],
                disconnected::get,
                new ShimLogic.WaitForDriver() {
                    @Override public ShimLogic.WaitCheckResult checkSelector() {
                        return ShimLogic.WaitCheckResult.ok(false);
                    }
                    @Override public ShimLogic.WaitCheckResult checkActivity() {
                        return ShimLogic.WaitCheckResult.ok(true);
                    }
                    @Override public int awaitSlice(long sliceMs) {
                        assertTrue(sliceMs <= ShimLogic.WAIT_CANCEL_POLL_SLICE_MS, "B6 wait slice capped at 50ms");
                        now[0] += sliceMs;
                        disconnected.set(true);
                        return 0;
                    }
                    @Override public void cleanup() {
                        listenerRemoved[0] = true;
                    }
                });

        // Simulate batch gate: wait_for -> tap (must suppress tap once wait fails with cancelled).
        if (waitRes.ok && !disconnected.get()) {
            tapExecuted[0] = true;
        }
        assertFalse(waitRes.ok, "B6 disconnect aborts wait_for");
        assertEquals("cancelled", waitRes.code, "B6 disconnect returns cancelled");
        assertTrue(listenerRemoved[0], "B6 disconnect removes listener in finally");
        assertFalse(tapExecuted[0], "B6 disconnect suppresses subsequent tap step");
    }

    private static void testM1ExactDispatchedTracking() {
        // Nonexistent package launch -> dispatched=false, code=not_found, neither forceStop nor startActivity called.
        boolean[] sideEffect = new boolean[1];
        ShimLogic.ActionOutcome missingPkg = ShimLogic.executeLaunchApp(
                "com.does.not.exist", true, 0L, System::currentTimeMillis, () -> false,
                new ShimLogic.LaunchAppOps() {
                    @Override public boolean resolveLaunchIntent(String pkg) { return false; }
                    @Override public boolean forceStop(String pkg) { sideEffect[0] = true; return true; }
                    @Override public String startActivity(String pkg) { sideEffect[0] = true; return null; }
                });
        assertFalse(missingPkg.ok, "M1 nonexistent package fails");
        assertEquals("not_found", missingPkg.code, "M1 nonexistent package code not_found");
        assertFalse(missingPkg.dispatched, "M1 nonexistent package dispatched=false");
        assertFalse(sideEffect[0], "M1 nonexistent package triggers zero side effects");

        // Valid package launch flips dispatched=true only at forceStop / startActivity boundary.
        java.util.List<String> launchTrace = new java.util.ArrayList<>();
        ShimLogic.ActionOutcome validPkg = ShimLogic.executeLaunchApp(
                "com.android.settings", false, 0L, System::currentTimeMillis, () -> false,
                new ShimLogic.LaunchAppOps() {
                    @Override public boolean resolveLaunchIntent(String pkg) { launchTrace.add("resolve"); return true; }
                    @Override public boolean forceStop(String pkg) { launchTrace.add("forceStop"); return true; }
                    @Override public String startActivity(String pkg) { launchTrace.add("start"); return null; }
                });
        assertTrue(validPkg.ok && validPkg.dispatched, "M1 valid package succeeds with dispatched=true");
        assertEquals(java.util.Arrays.asList("resolve", "start"), launchTrace, "M1 launch order");

        // Unmappable text -> dispatched=false, injectPreparedEvents never called.
        boolean[] injected = new boolean[1];
        ShimLogic.ActionOutcome badText = ShimLogic.executeTextInput(
                "\u2603", 0L, System::currentTimeMillis, () -> false,
                new ShimLogic.TextInputOps() {
                    @Override public boolean hasMappableEvents(String text) { return false; }
                    @Override public String injectPreparedEvents() { injected[0] = true; return null; }
                });
        assertFalse(badText.ok, "M1 unmappable text fails");
        assertFalse(badText.dispatched, "M1 unmappable text dispatched=false");
        assertFalse(injected[0], "M1 unmappable text never injects");

        // focus() succeeds then clock advances past deadline -> timeout with dispatched=true, zero setText.
        long[] focusClock = new long[]{99L};
        java.util.List<String> focusTrace = new java.util.ArrayList<>();
        ShimLogic.FillOutcome focusExp = ShimLogic.executeFill(
                true, false, true, false, "old", "new",
                100L, () -> focusClock[0], () -> false, null,
                new ShimLogic.FillOps() {
                    @Override public void focus() { focusTrace.add("focus"); focusClock[0] = 101L; }
                    @Override public boolean setText(String t) { focusTrace.add("setText"); return true; }
                    @Override public String checkFallbackTextMappable(String v) { focusTrace.add("check"); return null; }
                    @Override public String tap() { focusTrace.add("tap"); return null; }
                    @Override public String selectAllAndDelete() { focusTrace.add("clear"); return null; }
                    @Override public String injectText(String v) { focusTrace.add("inject"); return null; }
                });
        assertFalse(focusExp.ok, "M1 focus followed by expiry fails");
        assertEquals("timeout", focusExp.code, "M1 focus followed by expiry returns timeout");
        assertTrue(focusExp.dispatched, "M1 focus followed by expiry reports dispatched=true");
        assertEquals(java.util.Collections.singletonList("focus"), focusTrace,
                "M1 focus followed by expiry executes zero setText/fallback calls");

        // focus() succeeds then cancellation fires -> cancelled with dispatched=true.
        boolean[] cancelFlag = new boolean[]{false};
        java.util.List<String> focusCancelTrace = new java.util.ArrayList<>();
        ShimLogic.FillOutcome focusCancel = ShimLogic.executeFill(
                true, false, true, false, "old", "new",
                500L, () -> 50L, () -> cancelFlag[0], null,
                new ShimLogic.FillOps() {
                    @Override public void focus() { focusCancelTrace.add("focus"); cancelFlag[0] = true; }
                    @Override public boolean setText(String t) { focusCancelTrace.add("setText"); return true; }
                    @Override public String checkFallbackTextMappable(String v) { focusCancelTrace.add("check"); return null; }
                    @Override public String tap() { focusCancelTrace.add("tap"); return null; }
                    @Override public String selectAllAndDelete() { focusCancelTrace.add("clear"); return null; }
                    @Override public String injectText(String v) { focusCancelTrace.add("inject"); return null; }
                });
        assertFalse(focusCancel.ok, "M1 focus followed by cancel fails");
        assertEquals("cancelled", focusCancel.code, "M1 focus followed by cancel returns cancelled");
        assertTrue(focusCancel.dispatched, "M1 focus followed by cancel reports dispatched=true");
        assertEquals(java.util.Collections.singletonList("focus"), focusCancelTrace,
                "M1 focus followed by cancel executes zero setText/fallback calls");

        // focus() throws -> rpc_failed with dispatched=true.
        ShimLogic.FillOutcome focusThrow = ShimLogic.executeFill(
                true, false, true, false, "old", "new",
                500L, () -> 50L, () -> false, null,
                new ShimLogic.FillOps() {
                    @Override public void focus() { throw new RuntimeException("binder died"); }
                    @Override public boolean setText(String t) { throw new AssertionError("setText not expected"); }
                    @Override public String checkFallbackTextMappable(String v) { return null; }
                    @Override public String tap() { return null; }
                    @Override public String selectAllAndDelete() { return null; }
                    @Override public String injectText(String v) { return null; }
                });
        assertFalse(focusThrow.ok, "M1 throwing focus fails");
        assertEquals("rpc_failed", focusThrow.code, "M1 throwing focus returns rpc_failed");
        assertTrue(focusThrow.dispatched, "M1 throwing focus reports dispatched=true");
    }

    private static void testM2EventDrivenWaitsAndPostExpiry() {
        // 1. Activity wait does NOT poll on idle 50ms cancel-poll wakeups; wakes immediately on WINDOW_STATE event.
        int[] activityChecks = new int[1];
        int[] sliceCount = new int[1];
        long[] clock = new long[]{0L};
        ShimLogic.WaitLoopResult actRes = ShimLogic.runWaitForLoop(
                false, true, 0L, 1000L,
                () -> clock[0],
                () -> false,
                new ShimLogic.WaitForDriver() {
                    @Override public ShimLogic.WaitCheckResult checkSelector() {
                        throw new AssertionError("selector must not be checked");
                    }
                    @Override public ShimLogic.WaitCheckResult checkActivity() {
                        activityChecks[0]++;
                        return ShimLogic.WaitCheckResult.ok(activityChecks[0] >= 2);
                    }
                    @Override public int awaitSlice(long sliceMs) {
                        clock[0] += sliceMs;
                        sliceCount[0]++;
                        // 5 idle wakeups, then a window-state event on slice 6.
                        return sliceCount[0] == 6 ? ShimLogic.WAIT_FLAG_WINDOW_STATE : 0;
                    }
                    @Override public void cleanup() {}
                });
        assertTrue(actRes.ok, "M2 activity wait succeeds on window-state event");
        assertEquals(2, activityChecks[0], "M2 zero blind activity polling during 5 idle slices");

        // 2. Post-expiry wakeup does NOT return ok=true even when selector would match.
        long[] expClock = new long[]{0L};
        ShimLogic.WaitLoopResult postExp = ShimLogic.runWaitForLoop(
                true, false, 0L, 100L,
                () -> expClock[0],
                () -> false,
                new ShimLogic.WaitForDriver() {
                    @Override public ShimLogic.WaitCheckResult checkSelector() {
                        // First check happens at t=0 (unmatched); second would match if called after deadline.
                        if (expClock[0] == 0L) {
                            return ShimLogic.WaitCheckResult.ok(false);
                        }
                        return ShimLogic.WaitCheckResult.ok(true);
                    }
                    @Override public ShimLogic.WaitCheckResult checkActivity() {
                        return ShimLogic.WaitCheckResult.ok(true);
                    }
                    @Override public int awaitSlice(long sliceMs) {
                        expClock[0] = 105L; // past deadlineMs=100
                        return ShimLogic.WAIT_FLAG_EVENT;
                    }
                    @Override public void cleanup() {}
                });
        assertFalse(postExp.ok, "M2 post-expiry wait_for must NOT return ok=true");
        assertEquals("timeout", postExp.code, "M2 post-expiry wait_for returns timeout");

        // 3. wait_change skips uiChanged on idle wakeups and never captures after deadlineMs.
        int[] uiChecks = new int[1];
        int[] visChecks = new int[1];
        long[] chgClock = new long[]{0L};
        int[] chgSlice = new int[1];
        ShimLogic.WaitLoopResult chgRes = ShimLogic.runWaitChangeLoop(
                0L, 120L, 200L,
                () -> chgClock[0],
                () -> false,
                new ShimLogic.WaitChangeDriver() {
                    @Override public boolean uiChanged() { uiChecks[0]++; return true; }
                    @Override public boolean hasVisualBaseline() { return true; }
                    @Override public boolean visualChanged() { visChecks[0]++; return true; }
                    @Override public int awaitSlice(long sliceMs) {
                        chgSlice[0]++;
                        if (chgSlice[0] <= 2) {
                            chgClock[0] += 40L;
                            return 0; // idle wakeup
                        }
                        chgClock[0] = 125L; // expired on event arrival
                        return ShimLogic.WAIT_FLAG_EVENT | ShimLogic.WAIT_FLAG_VISUAL_EVENT;
                    }
                    @Override public void cleanup() {}
                });
        assertFalse(chgRes.ok, "M2 post-expiry wait_change must NOT return ok=true");
        assertEquals("timeout", chgRes.code, "M2 post-expiry wait_change returns timeout");
        assertEquals(0, uiChecks[0], "M2 wait_change skips uiChanged on idle & post-expiry");
        assertEquals(0, visChecks[0], "M2 wait_change skips visualChanged post-expiry");
    }

    private static void testM6BatchResponseByteBudget() {
        assertEquals(16 * 1024 * 1024, ShimLogic.MAX_BATCH_RESPONSE_BYTES, "M6 max batch response 16 MiB");
        assertEquals(1 * 1024 * 1024, ShimLogic.BATCH_ENVELOPE_RESERVE_BYTES, "M6 envelope reserve 1 MiB");
        assertEquals(15 * 1024 * 1024, ShimLogic.BATCH_STEPS_BYTE_BUDGET, "M6 steps budget 15 MiB");

        ShimLogic.BatchResponseBudget budget = new ShimLogic.BatchResponseBudget(20);
        StringBuilder sb = new StringBuilder();
        assertTrue(budget.tryAppendUtf8(sb, "{\"ok\":true}"), "M6 first 11-byte step fits");
        assertEquals(9, budget.remaining(), "M6 remaining 9 bytes");
        // Multi-byte UTF-8: four '€' chars = 12 bytes > 9 remaining even though char length is 4.
        assertFalse(budget.tryAppendUtf8(sb, "\u20ac\u20ac\u20ac\u20ac"), "M6 UTF-8 byte cap rejects 12 bytes");
        assertEquals("{\"ok\":true}", sb.toString(), "M6 rejected step preserves prior buffer");
        assertEquals(9, budget.remaining(), "M6 rejected step leaves remaining unchanged");
        assertTrue(budget.tryAppendUtf8(sb, "\u20ac\u20ac\u20ac"), "M6 exact 9-byte UTF-8 fits");
        assertEquals(0, budget.remaining(), "M6 zero remaining");
    }

    private static void testN1LatestByDisplayBounded() {
        ShimLogic.SnapshotCache cache = new ShimLogic.SnapshotCache(ShimLogic.MAX_SNAPSHOT_CACHE);
        java.util.Map<String, ShimLogic.CachedRefTarget> refs = new java.util.LinkedHashMap<>();
        refs.put("@e1", new ShimLogic.CachedRefTarget(
                "@e1", 0, 0, 0, 100, 100, "android.widget.Button", "com.app", "OK", "", "",
                true, false, false, 0));
        for (int displayId = 0; displayId < 32; displayId++) {
            cache.record(displayId, refs);
        }
        assertEquals(16, cache.size(), "N1 entries bounded at 16");
        assertEquals(16, cache.latestDisplayCount(), "N1 latestByDisplay bounded at 16");
        assertNull(cache.latestSnapshotId(0), "N1 evicted display 0 removed from latestByDisplay");
        assertNull(cache.latestSnapshotId(15), "N1 evicted display 15 removed from latestByDisplay");
        assertTrue(cache.latestSnapshotId(16) != null, "N1 surviving display 16 retained");
        assertTrue(cache.latestSnapshotId(31) != null, "N1 surviving display 31 retained");
    }

    private static void testWave3ObservabilityRpcs() {
        assertEquals(19, ShimLogic.HYD1_RPC_LOGCAT, "opcode logcat");
        assertEquals(20, ShimLogic.HYD1_RPC_APP_STATE, "opcode app_state");

        // parseLogcatReq defaults
        ShimLogic.LogcatReq lcDef = ShimLogic.parseLogcatReq(new byte[0]);
        assertNull(lcDef.packageName, "logcat default package null");
        assertEquals(0, lcDef.pid, "logcat default pid 0");
        assertNull(lcDef.tag, "logcat default tag null");
        assertEquals("I", lcDef.level, "logcat default level I");
        assertEquals("main", lcDef.buffer, "logcat default buffer main");
        assertEquals(200, lcDef.lines, "logcat default lines 200");
        assertEquals(65536, lcDef.maxBytes, "logcat default max_bytes 65536");
        assertEquals(Long.valueOf(0L), Long.valueOf(lcDef.sinceMs), "logcat default since_ms 0");
        assertEquals(3000, lcDef.timeoutMs, "logcat default timeout_ms 3000");

        // parseLogcatReq valid explicit bounds + lowercase level normalization
        ShimLogic.LogcatReq lcFull = ShimLogic.parseLogcatReq(utf8(
                "{\"package\":\"com.example.app_1\",\"pid\":42,\"tag\":\"MyTag-1.0\","
                        + "\"level\":\"w\",\"buffer\":\"all\",\"lines\":2000,\"max_bytes\":524288,"
                        + "\"since_ms\":4102444800000,\"timeout_ms\":5000}"));
        assertEquals("com.example.app_1", lcFull.packageName, "logcat package");
        assertEquals(42, lcFull.pid, "logcat pid");
        assertEquals("MyTag-1.0", lcFull.tag, "logcat tag");
        assertEquals("W", lcFull.level, "logcat level normalized uppercase");
        assertEquals("all", lcFull.buffer, "logcat buffer all");
        assertEquals(2000, lcFull.lines, "logcat lines max");
        assertEquals(524288, lcFull.maxBytes, "logcat max_bytes max");
        assertEquals(Long.valueOf(4102444800000L), Long.valueOf(lcFull.sinceMs), "logcat since_ms max");
        assertEquals(5000, lcFull.timeoutMs, "logcat timeout_ms max");

        ShimLogic.LogcatReq lcMin = ShimLogic.parseLogcatReq(utf8(
                "{\"package\":\"a\",\"pid\":1,\"level\":\"v\",\"buffer\":\"crash\","
                        + "\"lines\":1,\"max_bytes\":1024,\"since_ms\":1,\"timeout_ms\":500}"));
        assertEquals("a", lcMin.packageName, "logcat min 1-char package");
        assertEquals("V", lcMin.level, "logcat min level V");
        assertEquals("crash", lcMin.buffer, "logcat buffer crash");
        assertEquals(1, lcMin.lines, "logcat min lines");
        assertEquals(1024, lcMin.maxBytes, "logcat min max_bytes");
        assertEquals(Long.valueOf(1L), Long.valueOf(lcMin.sinceMs), "logcat min since_ms");
        assertEquals(500, lcMin.timeoutMs, "logcat min timeout_ms");

        // Reject duplicate keys, unknown keys, trailing garbage, oversized JSON, invalid bounds
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"level\":\"I\",\"level\":\"D\"}")),
                "logcat reject duplicate key");
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"unknown\":1}")),
                "logcat reject unknown key");
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{} extra")),
                "logcat reject trailing garbage");
        StringBuilder oversized = new StringBuilder(ShimLogic.MAX_RPC_JSON_BYTES + 16);
        oversized.append("{\"tag\":\"");
        for (int i = 0; i < ShimLogic.MAX_RPC_JSON_BYTES; i++) {
            oversized.append('a');
        }
        oversized.append("\"}");
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8(oversized.toString())),
                "logcat reject oversized JSON");

        // Reject invalid package names
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"package\":\"\"}")), "logcat reject empty package");
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"package\":\".com.a\"}")), "logcat reject leading dot");
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"package\":\"com.a.\"}")), "logcat reject trailing dot");
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"package\":\"com..a\"}")), "logcat reject double dot");
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"package\":\"com.a;id\"}")), "logcat reject shell metachar pkg");
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"package\":\"com.a\\nb\"}")), "logcat reject newline pkg");
        StringBuilder longPkg = new StringBuilder(260);
        for (int i = 0; i < 257; i++) { longPkg.append('a'); }
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"package\":\"" + longPkg + "\"}")),
                "logcat reject 257-byte package");

        // Reject invalid tags (whitespace, control bytes, forbidden chars, length > 128)
        String[] badTags = new String[]{
            "", "a b", "a\tb", "a\\u0007b", "a:E", "a*b", "a/b", "a\\\\b",
            "a'b", "a\\\"b", "a`b", "a$b", "a|b", "a;b", "a&b", "a<b",
            "a>b", "a(b", "a)b", "a{b", "a}b",
        };
        for (String bt : badTags) {
            expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"tag\":\"" + bt + "\"}")),
                    "logcat reject bad tag: " + bt);
        }
        StringBuilder longTag = new StringBuilder(130);
        for (int i = 0; i < 129; i++) { longTag.append('T'); }
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"tag\":\"" + longTag + "\"}")),
                "logcat reject 129-byte tag");

        // Reject invalid level, buffer, pid, lines, max_bytes, since_ms, timeout_ms
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"level\":\"S\"}")), "logcat reject level S");
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"level\":\"INFO\"}")), "logcat reject level INFO");
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"buffer\":\"events\"}")), "logcat reject buffer events");
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"buffer\":\"MAIN\"}")), "logcat reject uppercase MAIN");
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"pid\":0}")), "logcat reject pid 0");
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"pid\":-5}")), "logcat reject negative pid");
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"pid\":2147483648}")), "logcat reject pid overflow");
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"lines\":0}")), "logcat reject lines 0");
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"lines\":2001}")), "logcat reject lines 2001");
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"max_bytes\":1023}")), "logcat reject max_bytes 1023");
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"max_bytes\":524289}")), "logcat reject max_bytes 524289");
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"since_ms\":-1}")), "logcat reject negative since_ms");
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"since_ms\":4102444800001}")), "logcat reject since_ms > 2100");
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"since_ms\":12.5}")), "logcat reject float since_ms");
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"timeout_ms\":499}")), "logcat reject timeout_ms 499");
        expectThrows(() -> ShimLogic.parseLogcatReq(utf8("{\"timeout_ms\":5001}")), "logcat reject timeout_ms 5001");

        // buildLogcatCommand argv (no shell, pid, tag+level, buffer, since_ms)
        java.util.List<String> cmdMain = ShimLogic.buildLogcatCommand(lcDef, 0);
        assertEquals(
                java.util.Arrays.asList("logcat", "-d", "-v", "threadtime", "-b", "main", "-t", "200", "*:I"),
                cmdMain, "logcat default argv");
        java.util.List<String> cmdScoped = ShimLogic.buildLogcatCommand(lcFull, 777);
        assertEquals(
                java.util.Arrays.asList("logcat", "-d", "-v", "threadtime", "-b", "main,system,crash",
                        "-T", "4102444800.000", "--pid=777", "MyTag-1.0:W", "*:S"),
                cmdScoped, "logcat full argv with since_ms, pid, tag");
        assertEquals(777, ShimLogic.parseFirstPid("777 888\n"), "parseFirstPid returns first pid");
        assertEquals(0, ShimLogic.parseFirstPid("  \n"), "parseFirstPid empty returns 0");

        // redactLogLine
        assertEquals("plain line\twith tab and frame=42",
                ShimLogic.redactLogLine("plain line\twith tab and frame=42"),
                "redact preserves non-secret line and tab");
        assertEquals("clean text",
                ShimLogic.redactLogLine("clean\u0007\u001b text\u007f"),
                "redact strips control chars");
        assertEquals("Authorization: Bearer <redacted>",
                ShimLogic.redactLogLine("Authorization: Bearer eyJhbGciOiJIUzI1NiJ9.payload.sig"),
                "redact Bearer header");
        assertEquals("{\"authorization\":\"Bearer <redacted>\"}",
                ShimLogic.redactLogLine("{\"authorization\":\"Bearer tok123\"}"),
                "redact JSON Bearer header");
        assertEquals("using bearer <redacted> token",
                ShimLogic.redactLogLine("using bearer abc123xyz token"),
                "redact lowercase bearer");
        assertEquals("Authorization: <redacted>",
                ShimLogic.redactLogLine("Authorization: Basic dXNlcjpwYXNz"),
                "redact non-bearer Authorization header");
        assertEquals("GET https://api.example.com/v1/login?<redacted>#<redacted>",
                ShimLogic.redactLogLine("GET https://api.example.com/v1/login?token=abc&x=1#frag123"),
                "redact URL query and fragment");
        assertEquals("GET https://api.example.com/v1/login#<redacted>",
                ShimLogic.redactLogLine("GET https://api.example.com/v1/login#frag123"),
                "redact URL fragment only");
        assertEquals("GET https://api.example.com/v1/login?<redacted>",
                ShimLogic.redactLogLine("GET https://api.example.com/v1/login?token=abc"),
                "redact URL query only");
        assertEquals("req api_key=<redacted> password=<redacted> ok",
                ShimLogic.redactLogLine("req api_key=sk_live_123 password=hunter2 ok"),
                "redact key=value secret pairs");
        assertEquals("{\"access_token\":\"<redacted>\",\"refresh_token\":\"<redacted>\",\"client_secret\":\"<redacted>\",\"session_id\":\"<redacted>\",\"passwd\":\"<redacted>\",\"secret\":\"<redacted>\",\"apikey\":\"<redacted>\"}",
                ShimLogic.redactLogLine("{\"access_token\":\"a1\",\"refresh_token\":\"r2\",\"client_secret\":\"cs3\",\"session_id\":\"sid4\",\"passwd\":\"pw5\",\"secret\":\"s6\",\"apikey\":\"k7\"}"),
                "redact JSON secret pairs");
        assertEquals("Set-Cookie: <redacted>",
                ShimLogic.redactLogLine("Set-Cookie: sid=abc123; Path=/; HttpOnly"),
                "redact Set-Cookie header");
        assertEquals("cookie=<redacted>",
                ShimLogic.redactLogLine("cookie=session_xyz"),
                "redact cookie= pair");
        assertEquals("max_tokens=1024",
                ShimLogic.redactLogLine("max_tokens=1024"),
                "redact does not corrupt non-secret max_tokens");

        // parseAppStateReq
        ShimLogic.AppStateReq asDef = ShimLogic.parseAppStateReq(new byte[0]);
        assertNull(asDef.packageName, "app_state default package null");
        assertTrue(asDef.includeGfxinfo, "app_state default include_gfxinfo true");
        assertTrue(asDef.includeNotifications, "app_state default include_notifications true");
        assertEquals(3000, asDef.timeoutMs, "app_state default timeout_ms 3000");

        ShimLogic.AppStateReq asFull = ShimLogic.parseAppStateReq(utf8(
                "{\"package\":\"com.example.demo\",\"include_gfxinfo\":false,"
                        + "\"include_notifications\":true,\"timeout_ms\":1500}"));
        assertEquals("com.example.demo", asFull.packageName, "app_state package");
        assertFalse(asFull.includeGfxinfo, "app_state include_gfxinfo false");
        assertTrue(asFull.includeNotifications, "app_state include_notifications true");
        assertEquals(1500, asFull.timeoutMs, "app_state timeout_ms 1500");

        expectThrows(() -> ShimLogic.parseAppStateReq(utf8("{\"timeout_ms\":1000,\"timeout_ms\":2000}")),
                "app_state reject duplicate key");
        expectThrows(() -> ShimLogic.parseAppStateReq(utf8("{\"package\":\"bad..pkg\"}")),
                "app_state reject invalid package");
        expectThrows(() -> ShimLogic.parseAppStateReq(utf8("{\"timeout_ms\":499}")),
                "app_state reject timeout_ms < 500");
        expectThrows(() -> ShimLogic.parseAppStateReq(utf8("{\"timeout_ms\":5001}")),
                "app_state reject timeout_ms > 5000");
        expectThrows(() -> ShimLogic.parseAppStateReq(utf8("{\"extra\":true}")),
                "app_state reject unknown key");

        // parseGfxinfo
        String gfxSample = "Applications Graphics Acceleration Info:\n"
                + "Stats since: 1000ms\n"
                + "Total frames rendered: 120\n"
                + "Janky frames: 8 (6.67%)\n"
                + "50th percentile: 7.5ms\n"
                + "90th percentile: 14ms\n"
                + "95th percentile: 18.25ms\n"
                + "99th percentile: 32ms\n"
                + "50th gpu percentile: 99ms\n";
        ShimLogic.GfxInfo gfx = ShimLogic.parseGfxinfo(gfxSample, "com.example.app");
        assertTrue(gfx.available, "gfxinfo available");
        assertEquals("com.example.app", gfx.packageName, "gfxinfo pkg");
        assertEquals(Long.valueOf(120L), Long.valueOf(gfx.totalFrames), "gfxinfo totalFrames");
        assertEquals(Long.valueOf(8L), Long.valueOf(gfx.jankyFrames), "gfxinfo jankyFrames");
        assertNear(7.5, gfx.p50Ms, "gfxinfo p50_ms ignores gpu percentile");
        assertNear(14.0, gfx.p90Ms, "gfxinfo p90_ms");
        assertNear(18.25, gfx.p95Ms, "gfxinfo p95_ms");
        assertNear(32.0, gfx.p99Ms, "gfxinfo p99_ms");

        ShimLogic.GfxInfo gfxMissing = ShimLogic.parseGfxinfo("No process found for: com.none\n", "com.none");
        assertFalse(gfxMissing.available, "gfxinfo missing -> available=false");
        assertEquals(Long.valueOf(0L), Long.valueOf(gfxMissing.totalFrames), "gfxinfo missing totalFrames 0");

        // parseDumpsysBattery
        String battSample = "Current Battery Service state:\n"
                + "  AC powered: false\n"
                + "  USB powered: true\n"
                + "  status: 2\n"
                + "  level: 85\n"
                + "  temperature: 295\n";
        ShimLogic.BatteryInfo batt = ShimLogic.parseDumpsysBattery(battSample);
        assertEquals(85, batt.level, "battery level");
        assertTrue(batt.charging, "battery charging");
        assertNear(29.5, batt.temperatureC, "battery temperature C");

        ShimLogic.BatteryInfo battDischarging = ShimLogic.parseDumpsysBattery(
                "  AC powered: false\n  USB powered: false\n  status: 3\n  level: 40\n  temperature: 310\n");
        assertEquals(40, battDischarging.level, "battery discharging level");
        assertFalse(battDischarging.charging, "battery discharging");
        assertNear(31.0, battDischarging.temperatureC, "battery discharging temp");

        // thermalStatusName
        assertEquals("none", ShimLogic.thermalStatusName(0), "thermal 0");
        assertEquals("light", ShimLogic.thermalStatusName(1), "thermal 1");
        assertEquals("moderate", ShimLogic.thermalStatusName(2), "thermal 2");
        assertEquals("severe", ShimLogic.thermalStatusName(3), "thermal 3");
        assertEquals("critical", ShimLogic.thermalStatusName(4), "thermal 4");
        assertEquals("emergency", ShimLogic.thermalStatusName(5), "thermal 5");
        assertEquals("shutdown", ShimLogic.thermalStatusName(6), "thermal 6");
        assertEquals("none", ShimLogic.thermalStatusName(-1), "thermal -1 fallback");
        assertEquals("none", ShimLogic.thermalStatusName(99), "thermal 99 fallback");

        // parseNotificationsSummary privacy invariant + cap at 16
        StringBuilder notifRaw = new StringBuilder();
        notifRaw.append("Current Notification Manager state:\n  Notification List:\n");
        for (int i = 1; i <= 20; i++) {
            notifRaw.append("    NotificationRecord(0xabc").append(i)
                    .append(": pkg=com.chat.app user=UserHandle{0} id=").append(i)
                    .append(" tag=").append(i == 1 ? "null" : (i == 2 ? "token=secret_tag_value" : ("msg-" + i)))
                    .append(" importance=3 key=0|com.chat.app|").append(i)
                    .append(": Notification(channel=dm pri=0 contentView=null tickerText=PRIVATE_TICKER_").append(i)
                    .append("))\n")
                    .append("      postTime=").append(1700000000000L + i).append('\n')
                    .append("      extras={\n")
                    .append("        android.title=String (TOP_SECRET_TITLE_").append(i).append(")\n")
                    .append("        android.text=String (ONE_TIME_CODE_999999_").append(i).append(")\n")
                    .append("        android.bigText=String (PRIVATE_BIG_TEXT_").append(i).append(")\n")
                    .append("        android.subText=String (PRIVATE_SUB_TEXT_").append(i).append(")\n")
                    .append("      }\n");
        }
        notifRaw.append("  Snoozed notifications:\n")
                .append("    NotificationRecord(0xdead: pkg=com.snoozed id=99 tag=snoozed)\n")
                .append("      postTime=1800000000000\n");

        java.util.List<ShimLogic.NotificationSummary> notifs =
                ShimLogic.parseNotificationsSummary(notifRaw.toString(), 32);
        assertEquals(16, notifs.size(), "notifications capped at 16");
        assertEquals("com.chat.app", notifs.get(0).packageName, "notif 0 pkg");
        assertEquals("", notifs.get(0).tag, "notif 0 null tag -> empty");
        assertEquals(1, notifs.get(0).id, "notif 0 id");
        assertEquals(Long.valueOf(1700000000001L), Long.valueOf(notifs.get(0).postTime), "notif 0 postTime");
        assertEquals("token=<redacted>", notifs.get(1).tag, "notif 1 tag redacted");
        for (ShimLogic.NotificationSummary n : notifs) {
            assertFalse(n.tag.contains("PRIVATE_") || n.tag.contains("SECRET")
                    || n.tag.contains("ONE_TIME_CODE"), "notif privacy invariant holds");
            assertTrue(n.tag.length() <= 64, "notif tag <= 64 chars");
        }
        // Long tag truncated to 64 chars
        StringBuilder longNotifTag = new StringBuilder(90);
        for (int i = 0; i < 90; i++) { longNotifTag.append('x'); }
        java.util.List<ShimLogic.NotificationSummary> longTagList = ShimLogic.parseNotificationsSummary(
                "NotificationRecord(0x1: pkg=com.test id=7 tag=" + longNotifTag + ")\n  postTime=123\n", 16);
        assertEquals(1, longTagList.size(), "long tag notif parsed");
        assertEquals(64, longTagList.get(0).tag.length(), "long tag capped at 64 chars");

        // M10: optional app_state collectors fail closed on rc != 0 / timeout / cancel / empty / invalid truncation
        assertNull(ShimLogic.classifyDumpsysFailure("dumpsys battery", false, false, false, 0, 12, false),
                "classify ok rc=0");
        assertEquals("dumpsys battery exited 1",
                ShimLogic.classifyDumpsysFailure("dumpsys battery", false, false, false, 1, 128, false),
                "classify rc=1 rejected");
        assertEquals("dumpsys battery timed out",
                ShimLogic.classifyDumpsysFailure("dumpsys battery", true, false, false, 0, 128, false),
                "classify timeout rejected even if rc=0");
        assertEquals("dumpsys battery cancelled",
                ShimLogic.classifyDumpsysFailure("dumpsys battery", false, true, false, 0, 128, false),
                "classify cancel rejected even if rc=0");
        assertEquals("dumpsys battery output truncated",
                ShimLogic.classifyDumpsysFailure("dumpsys battery", false, false, true, -1, 16384, false),
                "classify battery truncation rejected");
        assertNull(ShimLogic.classifyDumpsysFailure("dumpsys notification", false, false, true, -1, 131072, true),
                "classify notification truncation accepted when runner stopped at cap (rc=-1)");
        assertEquals("dumpsys notification exited 2",
                ShimLogic.classifyDumpsysFailure("dumpsys notification", false, false, true, 2, 131072, true),
                "classify notification truncation with nonzero rc=2 rejected");
        assertEquals("dumpsys gfxinfo produced no output",
                ShimLogic.classifyDumpsysFailure("dumpsys gfxinfo", false, false, false, 0, 0, true),
                "classify empty stdout rejected");

        // Battery fallback refuses partial stdout when dumpsys battery failed
        assertTrue(batt.available, "parsed battery with level is available");
        assertFalse(ShimLogic.parseDumpsysBattery("").available, "empty battery parse is unavailable");
        ShimLogic.BatteryInfo battFailPartial = ShimLogic.resolveBatteryFallback(
                -1, false, false, 0.0, false, false, false, 1, utf8(battSample));
        assertFalse(battFailPartial.available, "battery rc=1 must NOT parse partial stdout");
        assertEquals(-1, battFailPartial.level, "battery rc=1 keeps fast level -1");
        assertEquals("dumpsys battery exited 1", battFailPartial.error, "battery rc=1 error message");
        ShimLogic.BatteryInfo battFailWithFast = ShimLogic.resolveBatteryFallback(
                72, true, false, 0.0, true, false, false, -1, utf8(battSample));
        assertFalse(battFailWithFast.available, "battery timeout marks unavailable even with partial fast level");
        assertEquals(72, battFailWithFast.level, "battery timeout preserves fast level");
        assertEquals("dumpsys battery timed out", battFailWithFast.error, "battery timeout error message");
        ShimLogic.BatteryInfo battOk = ShimLogic.resolveBatteryFallback(
                -1, false, false, 0.0, false, false, false, 0, utf8(battSample));
        assertTrue(battOk.available, "battery rc=0 available");
        assertEquals(85, battOk.level, "battery rc=0 level");
        assertTrue(battOk.charging, "battery rc=0 charging");
        assertNear(29.5, battOk.temperatureC, "battery rc=0 temp");
        assertEquals("", battOk.error, "battery rc=0 empty error");
        ShimLogic.BatteryInfo battMissingLevel = ShimLogic.resolveBatteryFallback(
                -1, false, false, 0.0, false, false, false, 0, utf8("  temperature: 300\n"));
        assertFalse(battMissingLevel.available, "battery rc=0 without level unavailable");
        assertEquals("dumpsys battery missing level", battMissingLevel.error, "battery missing level error");

        // gfxinfo refuses partial stdout when dumpsys gfxinfo failed
        ShimLogic.GfxInfo gfxFail = ShimLogic.resolveGfxinfoResult(
                "com.example.app", false, false, false, 1, utf8(gfxSample));
        assertFalse(gfxFail.available, "gfxinfo rc=1 must NOT parse partial stdout");
        assertEquals(Long.valueOf(0L), Long.valueOf(gfxFail.totalFrames), "gfxinfo rc=1 totalFrames 0");
        assertEquals("dumpsys gfxinfo exited 1", gfxFail.error, "gfxinfo rc=1 error");
        ShimLogic.GfxInfo gfxTimeout = ShimLogic.resolveGfxinfoResult(
                "com.example.app", true, false, false, -1, utf8(gfxSample));
        assertFalse(gfxTimeout.available, "gfxinfo timeout unavailable");
        assertEquals("dumpsys gfxinfo timed out", gfxTimeout.error, "gfxinfo timeout error");
        ShimLogic.GfxInfo gfxNoStats = ShimLogic.resolveGfxinfoResult(
                "com.none", false, false, false, 0, utf8("No process found for: com.none\n"));
        assertFalse(gfxNoStats.available, "gfxinfo rc=0 without stats unavailable");
        assertEquals("dumpsys gfxinfo had no frame stats", gfxNoStats.error, "gfxinfo no stats error");
        ShimLogic.GfxInfo gfxOk = ShimLogic.resolveGfxinfoResult(
                "com.example.app", false, false, false, 0, utf8(gfxSample));
        assertTrue(gfxOk.available, "gfxinfo rc=0 available");
        assertEquals(Long.valueOf(120L), Long.valueOf(gfxOk.totalFrames), "gfxinfo rc=0 totalFrames");
        assertEquals("", gfxOk.error, "gfxinfo rc=0 empty error");
        ShimLogic.GfxInfo gfxTruncOk = ShimLogic.resolveGfxinfoResult(
                "com.example.app", false, false, true, -1, utf8(gfxSample));
        assertTrue(gfxTruncOk.available, "gfxinfo truncated at cap (rc=-1) accepted");

        // notifications refuses partial stdout on failure and distinguishes empty success from failure
        ShimLogic.NotificationsResult notifFail = ShimLogic.resolveNotificationsResult(
                false, false, false, 1, utf8(notifRaw.toString()), 16);
        assertFalse(notifFail.available, "notifications rc=1 must NOT parse partial stdout");
        assertEquals(0, notifFail.items.size(), "notifications rc=1 items empty");
        assertEquals("dumpsys notification exited 1", notifFail.error, "notifications rc=1 error");
        ShimLogic.NotificationsResult notifTimeout = ShimLogic.resolveNotificationsResult(
                true, false, false, -1, utf8(notifRaw.toString()), 16);
        assertFalse(notifTimeout.available, "notifications timeout unavailable");
        assertEquals("dumpsys notification timed out", notifTimeout.error, "notifications timeout error");
        ShimLogic.NotificationsResult notifEmptyOk = ShimLogic.resolveNotificationsResult(
                false, false, false, 0, utf8("Current Notification Manager state:\n  Notification List:\n"), 16);
        assertTrue(notifEmptyOk.available, "notifications rc=0 empty list is available");
        assertEquals(0, notifEmptyOk.items.size(), "notifications rc=0 empty list has 0 items");
        assertEquals("", notifEmptyOk.error, "notifications rc=0 empty error");
        ShimLogic.NotificationsResult notifTruncOk = ShimLogic.resolveNotificationsResult(
                false, false, true, -1, utf8(notifRaw.toString()), 16);
        assertTrue(notifTruncOk.available, "notifications truncated at cap (rc=-1) accepted");
        assertEquals(16, notifTruncOk.items.size(), "notifications truncated preserves capped items");

        // M4: UTF-8 byte length parity (not UTF-16 units) for activity (256 B) and selector strings (4096 B).
        String act256Utf8 = repeatChar('\u00e9', 128); // 128 * 2 = 256 UTF-8 bytes
        String act258Utf8 = repeatChar('\u00e9', 129); // 129 * 2 = 258 UTF-8 bytes
        ShimLogic.WaitReq okAct = ShimLogic.parseWaitReq(utf8("{\"mode\":\"for\",\"activity\":\"" + act256Utf8 + "\"}"));
        assertEquals(act256Utf8, okAct.activity, "256-byte UTF-8 activity accepted");
        expectThrows(() -> ShimLogic.parseWaitReq(utf8("{\"mode\":\"for\",\"activity\":\"" + act258Utf8 + "\"}")),
                "258-byte UTF-8 activity rejected");

        String sel4096Utf8 = repeatChar('\u00e9', 2048); // 2048 * 2 = 4096 UTF-8 bytes
        String sel4098Utf8 = repeatChar('\u00e9', 2049); // 2049 * 2 = 4098 UTF-8 bytes
        ShimLogic.UiSelector okRole = ShimLogic.parseUiSelector(utf8("{\"role\":\"" + sel4096Utf8 + "\"}"));
        assertEquals(sel4096Utf8, okRole.role, "4096-byte UTF-8 role accepted");
        ShimLogic.UiSelector okText = ShimLogic.parseUiSelector(utf8("{\"text\":\"" + sel4096Utf8 + "\"}"));
        assertEquals(sel4096Utf8, okText.text, "4096-byte UTF-8 text accepted");
        expectThrows(() -> ShimLogic.parseUiSelector(utf8("{\"role\":\"" + sel4098Utf8 + "\"}")),
                "4098-byte UTF-8 role rejected");
        expectThrows(() -> ShimLogic.parseUiSelector(utf8("{\"text\":\"" + sel4098Utf8 + "\"}")),
                "4098-byte UTF-8 text rejected");
    }

    private static void testWarmEncoderAndCodecRegistry() {
        // Locked TLV tags and defaults.
        assertEquals(0x002A, ShimLogic.HYD1_TLV_WARM_ENCODER, "warm encoder TLV tag");
        assertEquals(0x002B, ShimLogic.HYD1_TLV_WARM_ENCODER_TTL_MS, "warm encoder ttl TLV tag");
        assertEquals(15_000, ShimLogic.DEFAULT_WARM_ENCODER_TTL_MS, "default warm encoder ttl");
        assertEquals(1_000, ShimLogic.MIN_WARM_ENCODER_TTL_MS, "min warm encoder ttl");
        assertEquals(60_000, ShimLogic.MAX_WARM_ENCODER_TTL_MS, "max warm encoder ttl");

        ShimLogic.TlvConfig defCfg = ShimLogic.parseTlvConfig(new byte[0], 0, 0, 0);
        assertFalse(defCfg.warmEncoder, "warmEncoder defaults false");
        assertEquals(15_000, defCfg.warmEncoderTtlMs, "warmEncoderTtlMs defaults 15000");

        java.io.ByteArrayOutputStream warmBuf = new java.io.ByteArrayOutputStream();
        putTlvBool(warmBuf, ShimLogic.HYD1_TLV_WARM_ENCODER, true);
        putTlvI32(warmBuf, ShimLogic.HYD1_TLV_WARM_ENCODER_TTL_MS, 25_000);
        byte[] warmRaw = warmBuf.toByteArray();
        ShimLogic.TlvConfig warmCfg = ShimLogic.parseTlvConfig(warmRaw, 0, warmRaw.length, 2);
        assertTrue(warmCfg.warmEncoder, "warmEncoder parsed true");
        assertEquals(25_000, warmCfg.warmEncoderTtlMs, "warmEncoderTtlMs parsed 25000");

        // Boundary TTL values accepted.
        java.io.ByteArrayOutputStream minBuf = new java.io.ByteArrayOutputStream();
        putTlvI32(minBuf, ShimLogic.HYD1_TLV_WARM_ENCODER_TTL_MS, 1_000);
        assertEquals(1_000, ShimLogic.parseTlvConfig(minBuf.toByteArray(), 0, 8, 1).warmEncoderTtlMs, "ttl min 1000");
        java.io.ByteArrayOutputStream maxBuf = new java.io.ByteArrayOutputStream();
        putTlvI32(maxBuf, ShimLogic.HYD1_TLV_WARM_ENCODER_TTL_MS, 60_000);
        assertEquals(60_000, ShimLogic.parseTlvConfig(maxBuf.toByteArray(), 0, 8, 1).warmEncoderTtlMs, "ttl max 60000");

        // Out-of-range and malformed warm TLVs rejected.
        java.io.ByteArrayOutputStream lowBuf = new java.io.ByteArrayOutputStream();
        putTlvI32(lowBuf, ShimLogic.HYD1_TLV_WARM_ENCODER_TTL_MS, 999);
        byte[] lowRaw = lowBuf.toByteArray();
        expectThrows(() -> ShimLogic.parseTlvConfig(lowRaw, 0, lowRaw.length, 1), "ttl 999 rejected");

        java.io.ByteArrayOutputStream highBuf = new java.io.ByteArrayOutputStream();
        putTlvI32(highBuf, ShimLogic.HYD1_TLV_WARM_ENCODER_TTL_MS, 60_001);
        byte[] highRaw = highBuf.toByteArray();
        expectThrows(() -> ShimLogic.parseTlvConfig(highRaw, 0, highRaw.length, 1), "ttl 60001 rejected");

        java.io.ByteArrayOutputStream negBuf = new java.io.ByteArrayOutputStream();
        putTlvI32(negBuf, ShimLogic.HYD1_TLV_WARM_ENCODER_TTL_MS, -1);
        byte[] negRaw = negBuf.toByteArray();
        expectThrows(() -> ShimLogic.parseTlvConfig(negRaw, 0, negRaw.length, 1), "ttl -1 rejected");

        expectThrows(() -> ShimLogic.parseTlvConfig(new byte[]{0x00, 0x2A, 0x00, 0x01, 0x02}, 0, 5, 1),
                "warmEncoder bool byte=2 rejected");
        expectThrows(() -> ShimLogic.parseTlvConfig(new byte[]{0x00, 0x2B, 0x00, 0x02, 0x03, (byte) 0xE8}, 0, 6, 1),
                "warmEncoderTtlMs len=2 rejected");

        // CodecAlignmentRegistry: 1-time probe across sessions, transient failure non-poisoning,
        // distinct (mime, encoderName) keys, and per-session overrides.
        ShimLogic.CodecAlignmentRegistry reg = new ShimLogic.CodecAlignmentRegistry();
        int[] avcProbes = new int[1];
        assertEquals(8, reg.resolve("video/avc", null, 1, false, () -> {
            avcProbes[0]++;
            throw new RuntimeException("transient Binder failure");
        }), "registry exception returns uncached fallback");
        assertEquals(0, reg.cachedCount(), "registry exception must not poison cache");
        assertEquals(1, avcProbes[0], "registry exception invoked probe");

        assertEquals(8, reg.resolve("video/avc", "", 2, false, () -> {
            avcProbes[0]++;
            return null;
        }), "registry null returns uncached fallback");
        assertEquals(0, reg.cachedCount(), "registry null must not poison cache");
        assertEquals(2, avcProbes[0], "registry null invoked probe");

        assertEquals(16, reg.resolve("video/avc", "", 1, false, () -> {
            avcProbes[0]++;
            return 16;
        }), "registry retry caches real 16px");
        assertEquals(1, reg.cachedCount(), "registry has 1 cached entry");
        assertEquals(3, avcProbes[0], "registry retry invoked probe");

        // Second session hits cache (even with null vs "").
        assertEquals(16, reg.resolve("video/avc", null, 1, false, () -> {
            throw new AssertionError("probe must not be re-invoked for cached key");
        }), "registry reuses cached alignment across sessions");

        // Per-session minSizeAlignment overrides without mutating cached codec alignment.
        assertEquals(32, reg.resolve("video/avc", "", 32, false, () -> {
            throw new AssertionError("probe must not run on minSizeAlignment override");
        }), "per-session minSizeAlignment wins");
        assertEquals(Integer.valueOf(16), reg.getCachedCodecAlignment("video/avc", ""),
                "cached codec alignment stays unmutated at 16");

        // Per-session ignoreVideoEncoderConstraints bypasses probe and cache.
        assertEquals(4, reg.resolve("video/hevc", "c2.vendor.hevc", 4, true, () -> {
            throw new AssertionError("probe must not run when constraints ignored");
        }), "ignoreVideoEncoderConstraints bypasses probe");
        assertEquals(1, reg.cachedCount(), "ignored constraints do not populate cache");

        // Distinct (mime, encoderName) keys probe independently.
        int[] hevcProbes = new int[1];
        assertEquals(8, reg.resolve("video/hevc", "", 1, false, () -> { hevcProbes[0]++; return 8; }),
                "hevc default key cached");
        assertEquals(32, reg.resolve("video/hevc", "c2.vendor.hevc", 1, false, () -> { hevcProbes[0]++; return 32; }),
                "hevc explicit encoder key cached separately");
        assertEquals(2, hevcProbes[0], "distinct keys each probed once");
        assertEquals(3, reg.cachedCount(), "three distinct keys cached");

        // WarmEncoderKey equality & hashCode.
        ShimLogic.WarmEncoderKey base = new ShimLogic.WarmEncoderKey(
                0, 0x68323634, 1080, 2400, 8_000_000, 60_000, null, null, 1080, 2400, 0);
        ShimLogic.WarmEncoderKey same = new ShimLogic.WarmEncoderKey(
                0, 0x68323634, 1080, 2400, 8_000_000, 60_000, "", "", 1080, 2400, 0);
        assertEquals(base, same, "warm key normalizes null strings to empty");
        assertEquals(base.hashCode(), same.hashCode(), "warm key equal hashCode");
        assertFalse(base.equals(new ShimLogic.WarmEncoderKey(
                1, 0x68323634, 1080, 2400, 8_000_000, 60_000, "", "", 1080, 2400, 0)), "warm key diff displayId");
        assertFalse(base.equals(new ShimLogic.WarmEncoderKey(
                0, 0x68323635, 1080, 2400, 8_000_000, 60_000, "", "", 1080, 2400, 0)), "warm key diff codecId");
        assertFalse(base.equals(new ShimLogic.WarmEncoderKey(
                0, 0x68323634, 720, 2400, 8_000_000, 60_000, "", "", 1080, 2400, 0)), "warm key diff encW");
        assertFalse(base.equals(new ShimLogic.WarmEncoderKey(
                0, 0x68323634, 1080, 1600, 8_000_000, 60_000, "", "", 1080, 2400, 0)), "warm key diff encH");
        assertFalse(base.equals(new ShimLogic.WarmEncoderKey(
                0, 0x68323634, 1080, 2400, 4_000_000, 60_000, "", "", 1080, 2400, 0)), "warm key diff bitRate");
        assertFalse(base.equals(new ShimLogic.WarmEncoderKey(
                0, 0x68323634, 1080, 2400, 8_000_000, 30_000, "", "", 1080, 2400, 0)), "warm key diff maxFpsMilli");
        assertFalse(base.equals(new ShimLogic.WarmEncoderKey(
                0, 0x68323634, 1080, 2400, 8_000_000, 60_000, "c2.qti.avc", "", 1080, 2400, 0)), "warm key diff encoderName");
        assertFalse(base.equals(new ShimLogic.WarmEncoderKey(
                0, 0x68323634, 1080, 2400, 8_000_000, 60_000, "", "i-frame-interval=1", 1080, 2400, 0)), "warm key diff codecOptions");
        assertFalse(base.equals(new ShimLogic.WarmEncoderKey(
                0, 0x68323634, 1080, 2400, 8_000_000, 60_000, "", "", 1440, 2400, 0)), "warm key diff displayWidth");
        assertFalse(base.equals(new ShimLogic.WarmEncoderKey(
                0, 0x68323634, 1080, 2400, 8_000_000, 60_000, "", "", 1080, 2560, 0)), "warm key diff displayHeight");
        assertFalse(base.equals(new ShimLogic.WarmEncoderKey(
                0, 0x68323634, 1080, 2400, 8_000_000, 60_000, "", "", 1080, 2400, 1)), "warm key diff displayRotation");

        // WarmEncoderPolicy helpers.
        assertEquals(1_000, ShimLogic.WarmEncoderPolicy.clampWarmEncoderTtlMs(0), "clamp below min");
        assertEquals(1_000, ShimLogic.WarmEncoderPolicy.clampWarmEncoderTtlMs(999), "clamp 999");
        assertEquals(15_000, ShimLogic.WarmEncoderPolicy.clampWarmEncoderTtlMs(15_000), "clamp in range");
        assertEquals(60_000, ShimLogic.WarmEncoderPolicy.clampWarmEncoderTtlMs(60_001), "clamp above max");

        assertTrue(ShimLogic.WarmEncoderPolicy.isEligibleForWarmEncoder(true, false, false, false, 0), "eligible main display");
        assertFalse(ShimLogic.WarmEncoderPolicy.isEligibleForWarmEncoder(false, false, false, false, 0), "ineligible when not requested");
        assertFalse(ShimLogic.WarmEncoderPolicy.isEligibleForWarmEncoder(true, true, false, false, 0), "ineligible camera");
        assertFalse(ShimLogic.WarmEncoderPolicy.isEligibleForWarmEncoder(true, false, true, false, 0), "ineligible new display");
        assertFalse(ShimLogic.WarmEncoderPolicy.isEligibleForWarmEncoder(true, false, false, true, 0), "ineligible needsGl");
        assertFalse(ShimLogic.WarmEncoderPolicy.isEligibleForWarmEncoder(true, false, false, false, -1), "ineligible negative displayId");

        assertTrue(ShimLogic.WarmEncoderPolicy.shouldReuseWarmSlot(base, same, true, true), "reuse when matching and screen on");
        assertFalse(ShimLogic.WarmEncoderPolicy.shouldReuseWarmSlot(base, same, false, true), "no reuse when ineligible");
        assertFalse(ShimLogic.WarmEncoderPolicy.shouldReuseWarmSlot(base, same, true, false), "no reuse when screen off");
        assertFalse(ShimLogic.WarmEncoderPolicy.shouldReuseWarmSlot(null, same, true, true), "no reuse when null slot");

        assertTrue(ShimLogic.WarmEncoderPolicy.shouldParkWarmSlot(true, true, false, false, false, true), "park when clean warm detach");
        assertFalse(ShimLogic.WarmEncoderPolicy.shouldParkWarmSlot(false, true, false, false, false, true), "no park ineligible");
        assertFalse(ShimLogic.WarmEncoderPolicy.shouldParkWarmSlot(true, false, false, false, false, true), "no park not cleanly detached");
        assertFalse(ShimLogic.WarmEncoderPolicy.shouldParkWarmSlot(true, true, true, false, false, true), "no park encoder errored");
        assertFalse(ShimLogic.WarmEncoderPolicy.shouldParkWarmSlot(true, true, false, true, false, true), "no park reset requested");
        assertFalse(ShimLogic.WarmEncoderPolicy.shouldParkWarmSlot(true, true, false, false, true, true), "no park daemon shutting down");
        assertFalse(ShimLogic.WarmEncoderPolicy.shouldParkWarmSlot(true, true, false, false, false, false), "no park screen off");

        // M1: Monotonic WarmSlotExpiry enforces expiry even when main looper timer lags.
        long[] fakeClockNs = new long[]{1_000_000_000L};
        ShimLogic.WarmSlotExpiry<String> expiry = new ShimLogic.WarmSlotExpiry<>(() -> fakeClockNs[0]);
        expiry.installAt("slot-A", fakeClockNs[0], 5_000);
        assertEquals(6_000_000_000L, expiry.expiresAtNs(), "expiry deadline uses 5000ms monotonic TTL");
        assertNull(expiry.evictIfExpired(), "not expired at t=0");
        assertEquals("slot-A", expiry.peekRaw(), "slot remains parked at t=0");
        fakeClockNs[0] = 5_999_999_999L;
        assertNull(expiry.evictIfExpired(), "not expired 1ns before deadline");
        assertTrue(ShimLogic.WarmEncoderPolicy.shouldReuseWarmSlot(
                base, same, true, true, fakeClockNs[0], expiry.expiresAtNs()), "reuse allowed 1ns before deadline");
        fakeClockNs[0] = 6_000_000_000L;
        assertFalse(ShimLogic.WarmEncoderPolicy.shouldReuseWarmSlot(
                base, same, true, true, fakeClockNs[0], expiry.expiresAtNs()), "reuse denied at exact deadline");
        assertEquals("slot-A", expiry.evictIfExpired(), "evictIfExpired removes slot at deadline without looper timer");
        assertNull(expiry.peekRaw(), "slot cleared after lazy expiry eviction");
        // Wrap-around safe comparison across Long.MAX_VALUE.
        long wrapStart = Long.MAX_VALUE - 500_000_000L;
        long wrapDeadline = ShimLogic.WarmEncoderPolicy.computeExpiresAtNs(wrapStart, 1_000);
        assertFalse(ShimLogic.WarmEncoderPolicy.isExpiredNs(wrapStart + 999_999_999L, wrapDeadline), "wrap-safe before deadline");
        assertTrue(ShimLogic.WarmEncoderPolicy.isExpiredNs(wrapDeadline, wrapDeadline), "wrap-safe at deadline");
        assertTrue(ShimLogic.WarmEncoderPolicy.isExpiredNs(wrapDeadline + 1L, wrapDeadline), "wrap-safe past deadline");
        // TTL clamping enforced on computeExpiresAtNs.
        assertEquals(1_000_000_000L, ShimLogic.WarmEncoderPolicy.computeExpiresAtNs(0L, 10), "computeExpiresAtNs clamps min 1000ms");
        assertEquals(60_000_000_000L, ShimLogic.WarmEncoderPolicy.computeExpiresAtNs(0L, 120_000), "computeExpiresAtNs clamps max 60000ms");

        // M2: Adaptive bitrate restoration on warm reuse.
        int[] restoredTo = new int[1];
        int[] restoreCalls = new int[1];
        // (a) 8 Mbps -> 2 Mbps -> warm reuse by 8 Mbps restores to 8 Mbps.
        assertTrue(ShimLogic.WarmEncoderPolicy.ensureWarmBitRate(2_000_000, 8_000_000, bps -> {
            restoreCalls[0]++;
            restoredTo[0] = bps;
            return true;
        }), "bitrate lowered 8M->2M restores to 8M");
        assertEquals(1, restoreCalls[0], "restore invoked once on mismatch");
        assertEquals(8_000_000, restoredTo[0], "restore requested exact 8 Mbps");
        // (b) Restore failure returns false so caller evicts slot and cold-opens.
        assertFalse(ShimLogic.WarmEncoderPolicy.ensureWarmBitRate(2_000_000, 8_000_000, bps -> false),
                "bitrate restore failure triggers eviction");
        // (c) Matching bitrate skips redundant restore.
        restoreCalls[0] = 0;
        assertTrue(ShimLogic.WarmEncoderPolicy.ensureWarmBitRate(8_000_000, 8_000_000, bps -> {
            restoreCalls[0]++;
            return true;
        }), "matching bitrate succeeds without restore");
        assertEquals(0, restoreCalls[0], "matching bitrate skips redundant restore");
        assertFalse(ShimLogic.WarmEncoderPolicy.ensureWarmBitRate(8_000_000, 0, bps -> true),
                "non-positive expected bitrate rejected");
        assertFalse(ShimLogic.WarmEncoderPolicy.ensureWarmBitRate(2_000_000, 8_000_000, null),
                "null restore callback rejected on mismatch");

        // M3: Warm parking requires VirtualDisplay AND successful setSurface(null).
        assertTrue(ShimLogic.WarmEncoderPolicy.canParkAfterSurfaceDetach(true, true), "park allowed after VD detach");
        assertFalse(ShimLogic.WarmEncoderPolicy.canParkAfterSurfaceDetach(false, false), "abort park when vd==null");
        assertFalse(ShimLogic.WarmEncoderPolicy.canParkAfterSurfaceDetach(false, true), "abort park when vd==null even if flag true");
        assertFalse(ShimLogic.WarmEncoderPolicy.canParkAfterSurfaceDetach(true, false), "abort park when setSurface(null) threw");

        // M4: Java reattach keyframe timeout aligns with native 500ms + clean cold-open recovery.
        assertEquals(500, ShimLogic.WarmEncoderPolicy.REATTACH_KEYFRAME_TIMEOUT_MS,
                "reattach keyframe timeout matches native 500ms");
        assertTrue(ShimLogic.WarmEncoderPolicy.shouldRecoverReattachToColdOpen(true, false, false, false, false),
                "recover reattach failure before first frame");
        assertFalse(ShimLogic.WarmEncoderPolicy.shouldRecoverReattachToColdOpen(false, false, false, false, false),
                "do not recover non-reattach cold open");
        assertFalse(ShimLogic.WarmEncoderPolicy.shouldRecoverReattachToColdOpen(true, true, false, false, false),
                "do not recover reattach after first frame sent");
        assertFalse(ShimLogic.WarmEncoderPolicy.shouldRecoverReattachToColdOpen(true, false, true, false, false),
                "do not recover reattach when reset requested");
        assertFalse(ShimLogic.WarmEncoderPolicy.shouldRecoverReattachToColdOpen(true, false, false, true, false),
                "do not recover reattach when stopped");
        assertFalse(ShimLogic.WarmEncoderPolicy.shouldRecoverReattachToColdOpen(true, false, false, false, true),
                "do not recover reattach when warm detach requested");

        // M4: Early EOS before first reattached keyframe signals reattach failure -> cold-open recovery.
        assertTrue(ShimLogic.WarmEncoderPolicy.isUnexpectedEarlyReattachEos(true, false, false, false),
                "early EOS while awaiting first warm keyframe is unexpected reattach failure");
        assertFalse(ShimLogic.WarmEncoderPolicy.isUnexpectedEarlyReattachEos(false, false, false, false),
                "EOS after first warm keyframe (or cold open) exits cleanly");
        assertFalse(ShimLogic.WarmEncoderPolicy.isUnexpectedEarlyReattachEos(true, true, false, false),
                "EOS during explicit stop is not reattach failure");
        assertFalse(ShimLogic.WarmEncoderPolicy.isUnexpectedEarlyReattachEos(true, false, true, false),
                "EOS during explicit reset is not reattach failure");
        assertFalse(ShimLogic.WarmEncoderPolicy.isUnexpectedEarlyReattachEos(true, false, false, true),
                "EOS during warm detach is not reattach failure");
        testWarmReattachEarlyEosRecovery();

        // B5: AudioCaptureGuard stops audio on warm disconnect without setting video stopped,
        // exits zero-byte read loops promptly, and stops/releases late registrations exactly once.
        testAudioCaptureGuardWarmDisconnect();

        // B5: Two-phase warm slot parking blocks arriving takeOrEvict() until audio worker exits
        // and commitPark() runs, and releases cleanly without publishing if abortPark() runs.
        testTwoPhaseWarmParkWaitsForAudioWorker();
    }

    private static void testWarmReattachEarlyEosRecovery() {
        // Simulate drainFallbackEncoderHyd1() + runDisplayVideo() cold-open recovery loop:
        // attempt 1 uses warm reattach (waitingKey=true) and receives CSD + P-frame + early EOS
        // without ever emitting a keyframe -> must signal reattach failure and fall back to cold open!
        boolean triedWarm = false;
        boolean coldOpenSucceeded = false;
        int attempts = 0;
        while (attempts < 4) {
            attempts++;
            boolean usingReused = !triedWarm;
            triedWarm = true;
            boolean waitingKey = usingReused;
            boolean frameSentThisAttempt = false;
            boolean reattachFailed = false;

            if (usingReused) {
                // Buffer 0: CSD config (does not satisfy waitingKey).
                boolean isCfg0 = true, isKey0 = false, isEos0 = false;
                if (waitingKey && !isCfg0 && isKey0) { waitingKey = false; frameSentThisAttempt = true; }
                assertFalse(isEos0, "buffer 0 is not EOS");
                // Buffer 1: non-key P-frame + early EOS (no keyframe emitted!).
                boolean isCfg1 = false, isKey1 = false, isEos1 = true;
                if (waitingKey && !isCfg1 && isKey1) { waitingKey = false; frameSentThisAttempt = true; }
                if (isEos1 && ShimLogic.WarmEncoderPolicy.isUnexpectedEarlyReattachEos(
                        waitingKey, false, false, false)) {
                    reattachFailed = true;
                }
            } else {
                // Cold-open attempt emits keyframe and succeeds.
                frameSentThisAttempt = true;
                coldOpenSucceeded = true;
            }

            if (reattachFailed) {
                assertTrue(ShimLogic.WarmEncoderPolicy.shouldRecoverReattachToColdOpen(
                        usingReused, frameSentThisAttempt, false, false, false),
                        "early EOS before first warm keyframe must recover to cold open");
                continue;
            }
            break;
        }
        assertEquals(2, attempts, "early EOS triggers exactly one cold-open retry");
        assertTrue(coldOpenSucceeded, "cold-open recovery succeeded after warm early EOS");

        // Contrast: when first keyframe IS emitted before EOS, no reattach failure occurs.
        boolean waitingAfterKey = true;
        waitingAfterKey = false; // keyframe emitted
        assertFalse(ShimLogic.WarmEncoderPolicy.isUnexpectedEarlyReattachEos(
                waitingAfterKey, false, false, false),
                "EOS after first reattached keyframe exits cleanly without cold-open retry");
    }

    private static void testTwoPhaseWarmParkWaitsForAudioWorker() {
        // Case 1: videoWorker has detached and staged a private pendingWarmSlot while audioWorker
        // is still alive. Arriving client calling takeOrEvict() MUST block until audioWorker exits
        // and DaemonMain calls commitPark(), then acquire the committed slot.
        ShimLogic.WarmSlotCoordinator<String> pool =
                new ShimLogic.WarmSlotCoordinator<>(System::nanoTime, 2_000L);
        java.util.concurrent.CountDownLatch audioEntered = new java.util.concurrent.CountDownLatch(1);
        java.util.concurrent.CountDownLatch allowAudioExit = new java.util.concurrent.CountDownLatch(1);
        java.util.concurrent.CountDownLatch clientStarted = new java.util.concurrent.CountDownLatch(1);
        java.util.concurrent.CountDownLatch clientFinished = new java.util.concurrent.CountDownLatch(1);
        java.util.concurrent.atomic.AtomicReference<String> pendingWarmSlot =
                new java.util.concurrent.atomic.AtomicReference<>();
        java.util.concurrent.atomic.AtomicReference<String> clientAcquired =
                new java.util.concurrent.atomic.AtomicReference<>();
        java.util.concurrent.atomic.AtomicInteger releasedCount =
                new java.util.concurrent.atomic.AtomicInteger();

        Thread audioWorker = new Thread(() -> {
            audioEntered.countDown();
            try {
                allowAudioExit.await(2, java.util.concurrent.TimeUnit.SECONDS);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        }, "test-b5-audio-worker");

        Thread videoWorker = new Thread(() -> {
            // Phase 1: video worker detaches and holds slot privately (NOT published into pool).
            pendingWarmSlot.set("warm-slot-1");
        }, "test-b5-video-worker");

        try {
            audioWorker.start();
            assertTrue(audioEntered.await(1, java.util.concurrent.TimeUnit.SECONDS),
                    "audioWorker started");

            // Disconnect initiates Phase 1: beginPark() before workers detach.
            pool.beginPark();
            assertEquals(1, pool.pendingParks(), "pendingParks incremented in Phase 1");
            videoWorker.start();
            videoWorker.join(1_000L);
            assertFalse(videoWorker.isAlive(), "videoWorker detached and exited");
            assertEquals("warm-slot-1", pendingWarmSlot.get(), "slot staged privately on bridge");
            assertTrue(audioWorker.isAlive(), "audioWorker still alive after videoWorker detached");

            // Arriving client calls takeOrEvict() while audioWorker is still alive.
            Thread arrivingClient = new Thread(() -> {
                clientStarted.countDown();
                String taken = pool.takeOrEvict(null);
                clientAcquired.set(taken);
                clientFinished.countDown();
            }, "test-b5-arriving-client");
            arrivingClient.start();
            assertTrue(clientStarted.await(1, java.util.concurrent.TimeUnit.SECONDS),
                    "arriving client entered takeOrEvict");

            // Client MUST NOT acquire slot while audioWorker is still alive!
            assertFalse(clientFinished.await(60, java.util.concurrent.TimeUnit.MILLISECONDS),
                    "arriving client blocked while audioWorker still alive and pendingParks > 0");
            assertNull(clientAcquired.get(), "slot not acquired before audioWorker exits");
            assertTrue(audioWorker.isAlive(), "audioWorker still alive during block check");

            // Now allow audioWorker to terminate, confirm !isAlive(), and run Phase 2 commitPark().
            allowAudioExit.countDown();
            audioWorker.join(1_000L);
            assertFalse(audioWorker.isAlive(), "audioWorker confirmed !isAlive() before commitPark");

            String staged = pendingWarmSlot.getAndSet(null);
            boolean published = pool.commitPark(staged, pool.nowNs(), 15_000,
                    null, null, s -> releasedCount.incrementAndGet());
            assertTrue(published, "commitPark published slot after audioWorker exited");
            assertEquals(0, pool.pendingParks(), "pendingParks decremented atomically on commitPark");

            assertTrue(clientFinished.await(1, java.util.concurrent.TimeUnit.SECONDS),
                    "arriving client unblocked promptly after commitPark");
            arrivingClient.join(1_000L);
            assertEquals("warm-slot-1", clientAcquired.get(),
                    "arriving client acquired committed slot after audioWorker exited");
            assertEquals(0, releasedCount.get(), "committed slot was not prematurely released");

            // Case 2: If audioWorker fails to exit cleanly -> abortPark(slot) releases slot cleanly,
            // never publishes it, decrements pendingParks, and arriving client gets null.
            java.util.concurrent.CountDownLatch client2Started = new java.util.concurrent.CountDownLatch(1);
            java.util.concurrent.CountDownLatch client2Finished = new java.util.concurrent.CountDownLatch(1);
            java.util.concurrent.atomic.AtomicReference<String> client2Acquired =
                    new java.util.concurrent.atomic.AtomicReference<>("sentinel");
            java.util.concurrent.atomic.AtomicInteger abortReleased =
                    new java.util.concurrent.atomic.AtomicInteger();

            pool.beginPark();
            String stagedAbort = "warm-slot-abort";
            Thread arrivingClient2 = new Thread(() -> {
                client2Started.countDown();
                client2Acquired.set(pool.takeOrEvict(null));
                client2Finished.countDown();
            }, "test-b5-arriving-client-abort");
            arrivingClient2.start();
            assertTrue(client2Started.await(1, java.util.concurrent.TimeUnit.SECONDS),
                    "second arriving client entered takeOrEvict");
            assertFalse(client2Finished.await(40, java.util.concurrent.TimeUnit.MILLISECONDS),
                    "second arriving client blocked while pendingParks > 0");

            pool.abortPark(stagedAbort, s -> abortReleased.incrementAndGet());
            assertEquals(0, pool.pendingParks(), "pendingParks decremented on abortPark");
            assertEquals(1, abortReleased.get(), "aborted slot released cleanly once");

            assertTrue(client2Finished.await(1, java.util.concurrent.TimeUnit.SECONDS),
                    "second arriving client unblocked promptly after abortPark");
            arrivingClient2.join(1_000L);
            assertNull(client2Acquired.get(), "arriving client gets null after abortPark");
            assertNull(pool.peekRawLocked(), "pool holds no slot after abortPark");

            // Case 3: takeOrEvict() waits unconditionally while pendingParks > 0 even when a
            // pre-existing slot is already present, and never steals it if wait times out.
            ShimLogic.WarmSlotCoordinator<String> shortPool =
                    new ShimLogic.WarmSlotCoordinator<>(System::nanoTime, 30L);
            java.util.concurrent.atomic.AtomicInteger displacedCount =
                    new java.util.concurrent.atomic.AtomicInteger();
            shortPool.beginPark();
            assertTrue(shortPool.commitPark("stale-slot", shortPool.nowNs(), 15_000,
                    null, null, s -> displacedCount.incrementAndGet()), "install pre-existing slot");
            shortPool.beginPark(); // pendingParks == 1 while slot != null!
            long t0 = System.nanoTime();
            String stolen = shortPool.takeOrEvict(null);
            long elapsedMs = (System.nanoTime() - t0) / ShimLogic.WarmEncoderPolicy.NS_PER_MS;
            assertNull(stolen, "takeOrEvict must NEVER steal pre-existing slot while pendingParks > 0");
            assertTrue(elapsedMs >= 20L, "takeOrEvict waited unconditionally even though slot != null");
            assertTrue(shortPool.commitPark("fresh-slot", shortPool.nowNs(), 15_000,
                    null, null, s -> displacedCount.incrementAndGet()), "commit fresh slot");
            assertEquals(1, displacedCount.get(), "old slot displaced and released once on commitPark");
            assertEquals("fresh-slot", shortPool.takeOrEvict(null), "subsequent takeOrEvict gets fresh slot");

            // Case 4 (B5 delayed-detach race): DaemonMain times out waiting for videoThread and calls
            // takeAndFinalize() before the delayed video worker stages its candidate. The late stage()
            // must reject and immediately release the candidate with zero stranded slots.
            ShimLogic.WarmSlotStaging<String> staging = new ShimLogic.WarmSlotStaging<>();
            java.util.concurrent.atomic.AtomicInteger lateReleased =
                    new java.util.concurrent.atomic.AtomicInteger();
            assertNull(staging.takeAndFinalize(), "finalize before stage yields null");
            assertTrue(staging.isFinalized(), "staging is finalized");
            assertTrue(!staging.stage("late-candidate", s -> lateReleased.incrementAndGet()),
                    "late candidate rejected after finalize");
            assertEquals(1, lateReleased.get(), "late candidate released immediately once");
            assertNull(staging.takeAndFinalize(), "subsequent finalize still yields null");

            // Also verify normal staging: replacement releases previous candidate once,
            // takeAndFinalize returns latest candidate and blocks subsequent stages.
            ShimLogic.WarmSlotStaging<String> normalStaging = new ShimLogic.WarmSlotStaging<>();
            java.util.concurrent.atomic.AtomicInteger replacedReleased =
                    new java.util.concurrent.atomic.AtomicInteger();
            assertTrue(normalStaging.stage("cand-1", s -> replacedReleased.incrementAndGet()), "stage cand-1");
            assertTrue(normalStaging.stage("cand-2", s -> replacedReleased.incrementAndGet()), "replace with cand-2");
            assertEquals(1, replacedReleased.get(), "replaced cand-1 released once");
            assertEquals("cand-2", normalStaging.takeAndFinalize(), "takeAndFinalize returns cand-2");
            assertTrue(!normalStaging.stage("cand-3", s -> replacedReleased.incrementAndGet()), "post-finalize rejected");
            assertEquals(2, replacedReleased.get(), "post-finalize cand-3 released immediately once");
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            throw new AssertionError("Interrupted during B5 two-phase park regression test", e);
        }
    }

    private static void testAudioCaptureGuardWarmDisconnect() {
        java.util.concurrent.atomic.AtomicBoolean videoStopped = new java.util.concurrent.atomic.AtomicBoolean(false);
        java.util.concurrent.atomic.AtomicInteger stopAndReleaseCount = new java.util.concurrent.atomic.AtomicInteger(0);
        ShimLogic.AudioCaptureGuard<String> guard = new ShimLogic.AudioCaptureGuard<>();
        assertTrue(guard.shouldContinue(videoStopped.get()), "audio continues initially");
        assertTrue(guard.register("rec-1", r -> stopAndReleaseCount.incrementAndGet()), "initial recorder registered");

        java.util.concurrent.CountDownLatch enteredLoop = new java.util.concurrent.CountDownLatch(1);
        java.util.concurrent.atomic.AtomicInteger zeroByteReads = new java.util.concurrent.atomic.AtomicInteger(0);
        java.util.concurrent.atomic.AtomicBoolean exitedCleanly = new java.util.concurrent.atomic.AtomicBoolean(false);
        Thread audioWorker = new Thread(() -> {
            try {
                while (guard.shouldContinue(videoStopped.get())) {
                    enteredLoop.countDown();
                    // Simulate AudioRecord.read(...) returning 0 bytes repeatedly.
                    int n = 0;
                    zeroByteReads.incrementAndGet();
                    if (!guard.shouldContinue(videoStopped.get())) {
                        exitedCleanly.set(true);
                        return;
                    }
                    if (n == 0) {
                        Thread.yield();
                    }
                }
                exitedCleanly.set(true);
            } finally {
                guard.releaseIfActive("rec-1", r -> stopAndReleaseCount.incrementAndGet());
            }
        }, "test-audio-warm-disconnect");
        audioWorker.start();
        try {
            assertTrue(enteredLoop.await(1, java.util.concurrent.TimeUnit.SECONDS), "audio worker entered zero-byte loop");
            // Simulate detachForWarm(): stops audio WITHOUT setting videoStopped!
            guard.stopActive(r -> stopAndReleaseCount.incrementAndGet());
            assertFalse(videoStopped.get(), "warm disconnect must NOT set video stopped");
            assertTrue(guard.isAudioStopped(), "warm disconnect sets audioStopped=true");
            audioWorker.join(1_000L);
            assertFalse(audioWorker.isAlive(), "audio worker exits promptly on warm disconnect");
            assertTrue(exitedCleanly.get(), "audio worker exited cleanly");
            assertEquals(1, stopAndReleaseCount.get(), "active AudioRecord stopped/released exactly once");
            assertTrue(zeroByteReads.get() > 0, "audio worker ran at least one zero-byte read");
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            throw new AssertionError("Interrupted during B5 regression test", e);
        }

        // Late registration after warm disconnect must immediately stop+release and return false.
        java.util.concurrent.atomic.AtomicInteger lateReleaseCount = new java.util.concurrent.atomic.AtomicInteger(0);
        assertFalse(guard.register("rec-late", r -> lateReleaseCount.incrementAndGet()),
                "late AudioRecord registration rejected after audioStopped");
        assertEquals(1, lateReleaseCount.get(), "late AudioRecord immediately stopped/released once");
        assertFalse(guard.shouldContinue(false), "shouldContinue stays false after warm disconnect");
    }

    // ---------- Phase 4 tests ----------

    private static void testPhase4PrewarmSnapPoolAndEventStream() {
        // Locked HYD1 Phase 4 constants
        assertEquals(0x22, ShimLogic.HYD1_FRAME_EVENT, "HYD1_FRAME_EVENT == 0x22");
        assertEquals(21, ShimLogic.HYD1_RPC_STREAM_EVENTS, "HYD1_RPC_STREAM_EVENTS == 21");

        testUiAutoPrewarmCoordinator();
        testSnapPoolPolicyAndRowPack();
        testEventStreamHelpers();
    }

    private static void testUiAutoPrewarmCoordinator() {
        try {
            // 1. Concurrent foreground join of in-flight pre-warm invokes connect exactly once,
            //    and idle disconnect is suppressed while activeUsers > 0.
            Object lock = new Object();
            ShimLogic.UiAutoCoordinator<String> coord =
                    new ShimLogic.UiAutoCoordinator<>(lock, 2, 100L);
            assertTrue(coord.beginPrewarmStart(), "first prewarm start allowed");
            assertFalse(coord.beginPrewarmStart(), "second prewarm start is idempotent no-op");

            java.util.concurrent.atomic.AtomicInteger connectCalls =
                    new java.util.concurrent.atomic.AtomicInteger();
            java.util.concurrent.atomic.AtomicInteger disconnectCalls =
                    new java.util.concurrent.atomic.AtomicInteger();
            java.util.concurrent.atomic.AtomicInteger idleSchedules =
                    new java.util.concurrent.atomic.AtomicInteger();
            java.util.concurrent.CountDownLatch connectEntered =
                    new java.util.concurrent.CountDownLatch(1);
            java.util.concurrent.CountDownLatch releaseConnect =
                    new java.util.concurrent.CountDownLatch(1);
            java.util.concurrent.atomic.AtomicBoolean prewarmOk =
                    new java.util.concurrent.atomic.AtomicBoolean();

            Thread prewarm = new Thread(() -> prewarmOk.set(coord.runPrewarm(() -> {
                connectCalls.incrementAndGet();
                connectEntered.countDown();
                releaseConnect.await();
                return "uia-1";
            }, s -> disconnectCalls.incrementAndGet(), idleSchedules::incrementAndGet)), "test-prewarm");
            prewarm.start();
            assertTrue(connectEntered.await(1, java.util.concurrent.TimeUnit.SECONDS), "prewarm entered connect");

            java.util.concurrent.atomic.AtomicReference<ShimLogic.UiAutoCoordinator.Lease<String>> fg1 =
                    new java.util.concurrent.atomic.AtomicReference<>();
            java.util.concurrent.atomic.AtomicReference<ShimLogic.UiAutoCoordinator.Lease<String>> fg2 =
                    new java.util.concurrent.atomic.AtomicReference<>();
            java.util.concurrent.CountDownLatch fgDone = new java.util.concurrent.CountDownLatch(2);
            Runnable fgTask1 = () -> {
                fg1.set(coord.acquire(() -> {
                    connectCalls.incrementAndGet();
                    return "uia-unexpected";
                }, s -> disconnectCalls.incrementAndGet(), null));
                fgDone.countDown();
            };
            Runnable fgTask2 = () -> {
                fg2.set(coord.acquire(() -> {
                    connectCalls.incrementAndGet();
                    return "uia-unexpected";
                }, s -> disconnectCalls.incrementAndGet(), null));
                fgDone.countDown();
            };
            Thread t1 = new Thread(fgTask1, "test-fg-1");
            Thread t2 = new Thread(fgTask2, "test-fg-2");
            t1.start();
            t2.start();
            assertFalse(fgDone.await(40, java.util.concurrent.TimeUnit.MILLISECONDS),
                    "foreground callers wait for in-flight prewarm");
            assertEquals(1, connectCalls.get(), "only one connect in flight");

            releaseConnect.countDown();
            assertTrue(fgDone.await(1, java.util.concurrent.TimeUnit.SECONDS), "foreground callers unblocked");
            prewarm.join(1_000L);
            t1.join(1_000L);
            t2.join(1_000L);
            assertTrue(prewarmOk.get(), "prewarm succeeded");
            assertEquals(1, connectCalls.get(), "single connect shared across prewarm + 2 foreground callers");
            assertEquals("uia-1", fg1.get().instance, "fg1 joined prewarmed instance");
            assertEquals("uia-1", fg2.get().instance, "fg2 joined prewarmed instance");
            // M2(b): connected does NOT mean treeReady; joiners before warm-up completes MUST see fresh=true.
            assertTrue(fg1.get().fresh, "fg1 sees fresh=true before treeReady");
            assertTrue(fg2.get().fresh, "fg2 sees fresh=true before treeReady");
            assertEquals(2, coord.activeUsersLocked(), "two active users");

            // Once initial tree warm-up completes, subsequent callers see fresh=false.
            coord.markTreeReady("uia-1");
            ShimLogic.UiAutoCoordinator.Lease<String> fgReady = coord.acquire(() -> {
                connectCalls.incrementAndGet();
                return "uia-unexpected";
            }, s -> disconnectCalls.incrementAndGet(), null);
            assertFalse(fgReady.fresh, "caller after markTreeReady sees fresh=false");
            coord.release(idleSchedules::incrementAndGet);

            synchronized (lock) {
                assertFalse(coord.runIdleDisconnectLocked(s -> disconnectCalls.incrementAndGet()),
                        "idle disconnect suppressed with 2 active users");
            }
            coord.release(idleSchedules::incrementAndGet);
            synchronized (lock) {
                assertEquals(1, coord.activeUsersLocked(), "one active user remaining");
                assertFalse(coord.runIdleDisconnectLocked(s -> disconnectCalls.incrementAndGet()),
                        "idle disconnect suppressed with 1 active user");
            }
            assertEquals(0, disconnectCalls.get(), "no premature disconnect");
            coord.release(idleSchedules::incrementAndGet);
            assertTrue(idleSchedules.get() >= 1, "idle disconnect scheduled when active users reach 0");
            synchronized (lock) {
                assertTrue(coord.runIdleDisconnectLocked(s -> disconnectCalls.incrementAndGet()),
                        "idle disconnect runs when active users == 0");
            }
            assertEquals(1, disconnectCalls.get(), "disconnected once");

            // 2. Bounded retry on transient failure (fails attempt 1, succeeds attempt 2).
            ShimLogic.UiAutoCoordinator<String> retryCoord =
                    new ShimLogic.UiAutoCoordinator<>(new Object(), 2, 10L);
            java.util.concurrent.atomic.AtomicInteger retryAttempts =
                    new java.util.concurrent.atomic.AtomicInteger();
            assertTrue(retryCoord.runPrewarm(() -> {
                if (retryAttempts.incrementAndGet() == 1) {
                    throw new IllegalStateException("transient failure");
                }
                return "uia-retry-ok";
            }, null, null), "prewarm succeeds on second attempt");
            assertEquals(2, retryAttempts.get(), "bounded retry invoked connect twice");

            // 3. Persistent failure stops after maxAttempts (2).
            ShimLogic.UiAutoCoordinator<String> failCoord =
                    new ShimLogic.UiAutoCoordinator<>(new Object(), 2, 5L);
            java.util.concurrent.atomic.AtomicInteger failAttempts =
                    new java.util.concurrent.atomic.AtomicInteger();
            assertFalse(failCoord.runPrewarm(() -> {
                failAttempts.incrementAndGet();
                throw new IllegalStateException("persistent failure");
            }, null, null), "prewarm returns false after max attempts");
            assertEquals(2, failAttempts.get(), "stopped at max attempts");

            // 4. Immediate cancellation during backoff wait on shutdown.
            Object shutdownLock = new Object();
            ShimLogic.UiAutoCoordinator<String> cancelCoord =
                    new ShimLogic.UiAutoCoordinator<>(shutdownLock, 2, 5_000L);
            java.util.concurrent.CountDownLatch firstFailed = new java.util.concurrent.CountDownLatch(1);
            java.util.concurrent.atomic.AtomicBoolean cancelResult =
                    new java.util.concurrent.atomic.AtomicBoolean(true);
            java.util.concurrent.atomic.AtomicInteger cancelAttempts =
                    new java.util.concurrent.atomic.AtomicInteger();
            Thread cancelThread = new Thread(() -> cancelResult.set(cancelCoord.runPrewarm(() -> {
                cancelAttempts.incrementAndGet();
                firstFailed.countDown();
                throw new IllegalStateException("transient");
            }, null, null)), "test-cancel-prewarm");
            long t0 = System.nanoTime();
            cancelThread.start();
            assertTrue(firstFailed.await(1, java.util.concurrent.TimeUnit.SECONDS), "first attempt ran");
            Thread.sleep(20L);
            synchronized (shutdownLock) {
                cancelCoord.signalShutdownLocked();
            }
            cancelThread.join(500L);
            long cancelElapsedMs = (System.nanoTime() - t0) / 1_000_000L;
            assertFalse(cancelThread.isAlive(), "prewarm cancelled promptly on shutdown");
            assertFalse(cancelResult.get(), "cancelled prewarm returned false");
            assertEquals(1, cancelAttempts.get(), "did not retry after shutdown");
            assertTrue(cancelElapsedMs < 1_000L, "backoff wait aborted immediately");

            // 5. Late connect completing after shutdown disconnects immediately and never installs.
            Object lateLock = new Object();
            ShimLogic.UiAutoCoordinator<String> lateCoord =
                    new ShimLogic.UiAutoCoordinator<>(lateLock, 1, 0L);
            java.util.concurrent.CountDownLatch lateEntered = new java.util.concurrent.CountDownLatch(1);
            java.util.concurrent.CountDownLatch lateRelease = new java.util.concurrent.CountDownLatch(1);
            java.util.concurrent.atomic.AtomicInteger lateDisconnected =
                    new java.util.concurrent.atomic.AtomicInteger();
            Thread lateThread = new Thread(() -> lateCoord.runPrewarm(() -> {
                lateEntered.countDown();
                lateRelease.await();
                return "uia-late";
            }, s -> lateDisconnected.incrementAndGet(), null), "test-late-prewarm");
            lateThread.start();
            assertTrue(lateEntered.await(1, java.util.concurrent.TimeUnit.SECONDS), "late connect entered");
            synchronized (lateLock) {
                lateCoord.signalShutdownLocked();
            }
            lateRelease.countDown();
            lateThread.join(1_000L);
            assertEquals(1, lateDisconnected.get(), "late instance disconnected immediately");
            synchronized (lateLock) {
                assertNull(lateCoord.getLocked(), "late instance never installed");
            }

            // 6. M2(a): interrupt-insensitive 650ms getWindows() outside uiAutoLock still lets
            //    close() return well under 500ms, and late completion discards without setting treeReady.
            Object slowLock = new Object();
            ShimLogic.UiAutoCoordinator<String> slowCoord =
                    new ShimLogic.UiAutoCoordinator<>(slowLock, 1, 0L);
            java.util.concurrent.CountDownLatch getWindowsEntered =
                    new java.util.concurrent.CountDownLatch(1);
            java.util.concurrent.CountDownLatch lateWorkerDone =
                    new java.util.concurrent.CountDownLatch(1);
            java.util.concurrent.atomic.AtomicBoolean slowClosed =
                    new java.util.concurrent.atomic.AtomicBoolean();
            java.util.concurrent.atomic.AtomicBoolean slowTreeReady =
                    new java.util.concurrent.atomic.AtomicBoolean();
            java.util.concurrent.atomic.AtomicInteger slowDisconnects =
                    new java.util.concurrent.atomic.AtomicInteger();
            Thread slowPrewarm = new Thread(() -> {
                try {
                    boolean ok = slowCoord.runPrewarm(() -> "uia-slow",
                            s -> slowDisconnects.incrementAndGet(), null);
                    if (!ok) {
                        return;
                    }
                    String cur;
                    synchronized (slowLock) {
                        if (slowClosed.get()) {
                            return;
                        }
                        cur = slowCoord.getLocked();
                    }
                    if (cur != null) {
                        getWindowsEntered.countDown();
                        // Swallow InterruptedException to mimic an uninterruptible Binder query.
                        long finishNs = System.nanoTime() + 650_000_000L;
                        while (true) {
                            long remNs = finishNs - System.nanoTime();
                            if (remNs <= 0L) {
                                break;
                            }
                            try {
                                Thread.sleep(Math.max(1L, (remNs + 999_999L) / 1_000_000L));
                            } catch (InterruptedException ignored) {
                                // Intentionally ignore interrupt until 650ms elapses.
                            }
                        }
                        if (!slowClosed.get() && !Thread.currentThread().isInterrupted()) {
                            slowCoord.markTreeReady(cur);
                            slowTreeReady.set(true);
                        }
                    }
                } finally {
                    lateWorkerDone.countDown();
                }
            }, "test-slow-prewarm");
            slowPrewarm.setDaemon(true);
            slowPrewarm.start();
            assertTrue(getWindowsEntered.await(1, java.util.concurrent.TimeUnit.SECONDS),
                    "prewarm entered interrupt-insensitive slow getWindows()");
            // Confirm foreground joiner sees fresh=true while getWindows() has not finished.
            ShimLogic.UiAutoCoordinator.Lease<String> duringWarm = slowCoord.acquire(
                    () -> "uia-unexpected", null, null);
            assertTrue(duringWarm.fresh, "foreground joiner during unready prewarm sees fresh=true");
            slowCoord.release(null);
            long sdStartNs = System.nanoTime();
            slowClosed.set(true);
            String toDisconnect;
            synchronized (slowLock) {
                slowCoord.signalShutdownLocked();
                toDisconnect = slowCoord.clearLocked();
            }
            if (toDisconnect != null) {
                slowDisconnects.incrementAndGet();
            }
            slowPrewarm.interrupt();
            slowPrewarm.join(ShimLogic.UI_AUTO_PREWARM_JOIN_MS);
            long sdElapsedMs = (System.nanoTime() - sdStartNs) / 1_000_000L;
            assertTrue(sdElapsedMs < 450L,
                    "M2(a): close() returned well under 500ms despite uninterruptible 650ms call (actual="
                            + sdElapsedMs + "ms)");
            assertTrue(lateWorkerDone.await(1_500L, java.util.concurrent.TimeUnit.MILLISECONDS),
                    "late uninterruptible worker eventually exited");
            assertFalse(slowTreeReady.get(), "treeReady not set after late completion");
            assertEquals(1, slowDisconnects.get(), "UiAutomation disconnected once outside lock");
            synchronized (slowLock) {
                assertNull(slowCoord.getLocked(), "cleared UiAutomation not reinstalled");
                assertFalse(slowCoord.isTreeReadyLocked(), "isTreeReadyLocked remains false");
            }
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            throw new AssertionError("Interrupted in testUiAutoPrewarmCoordinator", e);
        }
    }

    private static void testSnapPoolPolicyAndRowPack() {
        assertTrue(ShimLogic.SnapPoolPolicy.isPoolEligible(false, true, 1080, 2400, 1080, 2400),
                "pool eligible for uncropped screen-on shot");
        assertFalse(ShimLogic.SnapPoolPolicy.isPoolEligible(true, true, 1080, 2400, 500, 500),
                "pool ineligible when cropped");
        assertFalse(ShimLogic.SnapPoolPolicy.isPoolEligible(false, false, 1080, 2400, 1080, 2400),
                "pool ineligible when screen off");
        assertFalse(ShimLogic.SnapPoolPolicy.isPoolEligible(false, true, 0, 2400, 1080, 2400),
                "pool ineligible with zero displayW");
        assertFalse(ShimLogic.SnapPoolPolicy.isPoolEligible(false, true, 1080, 2400, 0, 2400),
                "pool ineligible with zero targetW");

        ShimLogic.SnapPoolSpec base = new ShimLogic.SnapPoolSpec(0, 1080, 2400, 0, 1080, 2400);
        assertFalse(ShimLogic.SnapPoolPolicy.shouldInvalidate(base,
                new ShimLogic.SnapPoolSpec(0, 1080, 2400, 0, 1080, 2400), false, true),
                "matching spec stays valid");
        assertTrue(ShimLogic.SnapPoolPolicy.shouldInvalidate(base,
                new ShimLogic.SnapPoolSpec(0, 1080, 2400, 1, 1080, 2400), false, true),
                "rotation change invalidates");
        assertTrue(ShimLogic.SnapPoolPolicy.shouldInvalidate(base,
                new ShimLogic.SnapPoolSpec(0, 2400, 1080, 0, 2400, 1080), false, true),
                "size change invalidates");
        assertTrue(ShimLogic.SnapPoolPolicy.shouldInvalidate(base,
                new ShimLogic.SnapPoolSpec(0, 1080, 2400, 0, 540, 1200), false, true),
                "target size change invalidates");
        assertTrue(ShimLogic.SnapPoolPolicy.shouldInvalidate(base,
                new ShimLogic.SnapPoolSpec(2, 1080, 2400, 0, 1080, 2400), false, true),
                "displayId change invalidates");
        assertTrue(ShimLogic.SnapPoolPolicy.shouldInvalidate(base, base, true, true),
                "listener invalidation invalidates");
        assertTrue(ShimLogic.SnapPoolPolicy.shouldInvalidate(base, base, false, false),
                "screen off invalidates");
        assertFalse(ShimLogic.SnapPoolPolicy.shouldInvalidate(null, base, true, false),
                "null active never invalidates");

        assertFalse(ShimLogic.SnapPoolPolicy.isIdleExpired(10_999L, 1_000L, ShimLogic.SNAP_POOL_IDLE_TTL_MS),
                "not expired at 9999ms");
        assertTrue(ShimLogic.SnapPoolPolicy.isIdleExpired(11_000L, 1_000L, ShimLogic.SNAP_POOL_IDLE_TTL_MS),
                "expired at 10000ms");
        assertTrue(ShimLogic.SnapPoolPolicy.isIdleExpired(20_000L, 1_000L, ShimLogic.SNAP_POOL_IDLE_TTL_MS),
                "expired after 10000ms");

        assertTrue(ShimLogic.SnapPoolPolicy.needsMutationWait(0L, 0L, 0L), "cold frame needs wait");
        assertFalse(ShimLogic.SnapPoolPolicy.needsMutationWait(1L, 100L, 0L), "no mutation yet -> fresh");
        assertTrue(ShimLogic.SnapPoolPolicy.needsMutationWait(5L, 100L, 101L), "mutation after frame -> wait");
        assertFalse(ShimLogic.SnapPoolPolicy.needsMutationWait(5L, 101L, 101L), "frame at mutation time -> fresh");
        assertFalse(ShimLogic.SnapPoolPolicy.needsMutationWait(5L, 120L, 101L), "frame after mutation -> fresh");

        // Tight pack (pixelStride=4, rowStride=w*4)
        byte[] tightIn = new byte[]{
            1, 2, 3, (byte) 255,   4, 5, 6, (byte) 255,
            7, 8, 9, (byte) 200,  10, 11, 12, (byte) 128,
        };
        byte[] tightOut = new byte[16];
        ShimLogic.SnapPoolPolicy.packRgbaRows(
                java.nio.ByteBuffer.wrap(tightIn), 2, 2, 2, 2, 4, 8, tightOut);
        assertTrue(java.util.Arrays.equals(tightIn, tightOut), "tight row pack exact match");

        // Padded row stride compaction (pixelStride=4, rowStride=w*4+8)
        byte[] paddedIn = new byte[]{
            11, 12, 13, 14,  21, 22, 23, 24,  (byte) 0xAA, (byte) 0xBB, (byte) 0xCC, (byte) 0xDD, (byte) 0xEE, (byte) 0xFF, 0x01, 0x02,
            31, 32, 33, 34,  41, 42, 43, 44,  (byte) 0x99, (byte) 0x88, (byte) 0x77, (byte) 0x66, (byte) 0x55, (byte) 0x44, 0x03, 0x04,
        };
        byte[] paddedOut = new byte[16];
        ShimLogic.SnapPoolPolicy.packRgbaRows(
                java.nio.ByteBuffer.wrap(paddedIn), 2, 2, 2, 2, 4, 16, paddedOut);
        byte[] expectedPadded = new byte[]{
            11, 12, 13, 14,  21, 22, 23, 24,
            31, 32, 33, 34,  41, 42, 43, 44,
        };
        assertTrue(java.util.Arrays.equals(expectedPadded, paddedOut), "padded stride compaction drops trailing padding");

        // Sub-region with pixelStride=4
        byte[] subOut = new byte[8];
        ShimLogic.SnapPoolPolicy.packRgbaRows(
                java.nio.ByteBuffer.wrap(paddedIn), 2, 2, 1, 2, 4, 16, subOut);
        byte[] expectedSub = new byte[]{
            11, 12, 13, 14,
            31, 32, 33, 34,
        };
        assertTrue(java.util.Arrays.equals(expectedSub, subOut), "sub-region row pack exact match");

        // Exotic pixelStride=8 fallback
        byte[] widePixelIn = new byte[]{
            1, 2, 3, 4, 99, 99, 99, 99,   5, 6, 7, 8, 99, 99, 99, 99,
        };
        byte[] widePixelOut = new byte[8];
        ShimLogic.SnapPoolPolicy.packRgbaRows(
                java.nio.ByteBuffer.wrap(widePixelIn), 2, 1, 2, 1, 8, 16, widePixelOut);
        byte[] expectedWide = new byte[]{1, 2, 3, 4, 5, 6, 7, 8};
        assertTrue(java.util.Arrays.equals(expectedWide, widePixelOut), "pixelStride=8 pack exact match");

        // Truncated buffer throws IllegalStateException
        boolean threwTrunc = false;
        try {
            ShimLogic.SnapPoolPolicy.packRgbaRows(
                    java.nio.ByteBuffer.wrap(new byte[12]), 2, 2, 2, 2, 4, 8, new byte[16]);
        } catch (IllegalStateException expected) {
            threwTrunc = true;
            passed++;
        }
        assertTrue(threwTrunc, "truncated RGBA buffer rejected");
        expectThrows(() -> ShimLogic.SnapPoolPolicy.packRgbaRows(
                java.nio.ByteBuffer.wrap(tightIn), 2, 2, 2, 2, 4, 8, new byte[8]),
                "undersized destination buffer rejected");

        testSnapPoolFreshnessLockOrderAndIdleRearm();
    }

    private static ShimLogic.SnapPoolSlotState.Frame fakeFrame(int w, int h, long tsNs, byte fill) {
        return new ShimLogic.SnapPoolSlotState.Frame() {
            @Override public int width() { return w; }
            @Override public int height() { return h; }
            @Override public long imageTsNs() { return tsNs; }
            @Override public void copyInto(byte[] dst) { java.util.Arrays.fill(dst, fill); }
            @Override public void close() {}
        };
    }

    private static void testSnapPoolFreshnessLockOrderAndIdleRearm() {
        // B1(a): capture -> record mutation -> no new image arrives -> returns null (never stale pixels).
        Object poolLock = new Object();
        ShimLogic.SnapFreshnessTracker freshness = new ShimLogic.SnapFreshnessTracker();
        java.util.function.LongSupplier realMs = () -> System.nanoTime() / 1_000_000L;
        java.util.concurrent.atomic.AtomicLong clockNs = new java.util.concurrent.atomic.AtomicLong(1_000L);
        java.util.concurrent.atomic.AtomicReference<ShimLogic.SnapPoolSlotState.Frame> nextFrame =
                new java.util.concurrent.atomic.AtomicReference<>(fakeFrame(2, 2, 900L, (byte) 0x11));
        java.util.concurrent.atomic.AtomicInteger teardowns = new java.util.concurrent.atomic.AtomicInteger();
        java.util.concurrent.atomic.AtomicLong lastScheduledDelay =
                new java.util.concurrent.atomic.AtomicLong(-1L);

        ShimLogic.SnapPoolSlotState slot = new ShimLogic.SnapPoolSlotState(
                freshness, freshness.displayGen(), 16, realMs.getAsLong());
        byte[] first;
        synchronized (poolLock) {
            first = slot.captureLocked(
                    () -> nextFrame.getAndSet(null),
                    2, 2, 100L, 40L, ShimLogic.SNAP_POOL_IDLE_TTL_MS,
                    () -> false, realMs, clockNs::get,
                    lastScheduledDelay::set,
                    rgba -> rgba.clone(),
                    () -> { teardowns.incrementAndGet(); slot.teardownLocked(null); });
        }
        assertTrue(first != null && first[0] == (byte) 0x11, "initial capture succeeded");
        assertEquals(Long.valueOf(ShimLogic.SNAP_POOL_IDLE_TTL_MS), Long.valueOf(lastScheduledDelay.get()),
                "initial capture scheduled 10s idle TTL");

        // Record mutation after frame 1; no new frame arrives -> MUST return null.
        freshness.recordMutation(2_000L, 2_000L);
        clockNs.set(2_500L);
        byte[] afterMutNoFrame;
        synchronized (poolLock) {
            afterMutNoFrame = slot.captureLocked(
                    () -> nextFrame.getAndSet(null),
                    2, 2, 100L, 40L, ShimLogic.SNAP_POOL_IDLE_TTL_MS,
                    () -> false, realMs, clockNs::get,
                    lastScheduledDelay::set,
                    rgba -> rgba.clone(),
                    () -> { teardowns.incrementAndGet(); slot.teardownLocked(null); });
        }
        assertNull(afterMutNoFrame, "B1(a): no new image after mutation returns null, never stale");
        assertEquals(0, teardowns.get(), "B1(a): timeout keeps healthy slot alive for future frames");

        // Stale buffered image with timestamp <= mutation time is rejected even if acquired after mutation.
        nextFrame.set(fakeFrame(2, 2, 1_999L, (byte) 0x22));
        clockNs.set(3_000L);
        byte[] afterMutStaleImg;
        synchronized (poolLock) {
            afterMutStaleImg = slot.captureLocked(
                    () -> nextFrame.getAndSet(null),
                    2, 2, 100L, 40L, ShimLogic.SNAP_POOL_IDLE_TTL_MS,
                    () -> false, realMs, clockNs::get,
                    lastScheduledDelay::set,
                    rgba -> rgba.clone(),
                    () -> { teardowns.incrementAndGet(); slot.teardownLocked(null); });
        }
        assertNull(afterMutStaleImg, "B1(a): pre-mutation image timestamp rejected");

        // Fresh image strictly after mutation is accepted.
        nextFrame.set(fakeFrame(2, 2, 2_001L, (byte) 0x33));
        clockNs.set(3_100L);
        byte[] afterMutFreshImg;
        synchronized (poolLock) {
            afterMutFreshImg = slot.captureLocked(
                    () -> nextFrame.getAndSet(null),
                    2, 2, 100L, 40L, ShimLogic.SNAP_POOL_IDLE_TTL_MS,
                    () -> false, realMs, clockNs::get,
                    lastScheduledDelay::set,
                    rgba -> rgba.clone(),
                    () -> { teardowns.incrementAndGet(); slot.teardownLocked(null); });
        }
        assertTrue(afterMutFreshImg != null && afterMutFreshImg[0] == (byte) 0x33,
                "post-mutation frame accepted");

        // M1: early idle expiry callback rearms for exact remaining TTL, then tears down after remaining elapses.
        assertEquals(Long.valueOf(500L),
                Long.valueOf(ShimLogic.SnapPoolPolicy.remainingIdleMs(10_500L, 1_000L, 10_000L)),
                "remainingIdleMs exact at 9500ms elapsed");
        assertEquals(Long.valueOf(0L),
                Long.valueOf(ShimLogic.SnapPoolPolicy.remainingIdleMs(11_000L, 1_000L, 10_000L)),
                "remainingIdleMs zero at 10000ms elapsed");
        java.util.concurrent.atomic.AtomicLong clockMs = new java.util.concurrent.atomic.AtomicLong(1_500L);
        nextFrame.set(fakeFrame(2, 2, 4_000L, (byte) 0x44));
        clockNs.set(4_100L);
        synchronized (poolLock) {
            byte[] captured = slot.captureLocked(
                    () -> nextFrame.getAndSet(null),
                    2, 2, 100L, 40L, ShimLogic.SNAP_POOL_IDLE_TTL_MS,
                    () -> false, clockMs::get, clockNs::get,
                    lastScheduledDelay::set,
                    rgba -> rgba.clone(),
                    () -> { teardowns.incrementAndGet(); slot.teardownLocked(null); });
            assertTrue(captured != null, "M1 capture succeeded");
        }
        assertEquals(Long.valueOf(1_500L), Long.valueOf(slot.lastUsedMonoMs()), "lastUsed updated");
        lastScheduledDelay.set(-1L);
        synchronized (poolLock) {
            boolean tornDownEarly = slot.onIdleTimerLocked(
                    11_000L, ShimLogic.SNAP_POOL_IDLE_TTL_MS, lastScheduledDelay::set,
                    () -> { teardowns.incrementAndGet(); slot.teardownLocked(null); });
            assertFalse(tornDownEarly, "M1: early idle callback does not tear down");
        }
        assertEquals(Long.valueOf(500L), Long.valueOf(lastScheduledDelay.get()),
                "M1: early idle callback rearms for exact remaining 500ms");
        assertEquals(0, teardowns.get(), "M1: no teardown yet");
        synchronized (poolLock) {
            boolean tornDownAtTtl = slot.onIdleTimerLocked(
                    11_500L, ShimLogic.SNAP_POOL_IDLE_TTL_MS, lastScheduledDelay::set,
                    () -> { teardowns.incrementAndGet(); slot.teardownLocked(null); });
            assertTrue(tornDownAtTtl, "M1: rearmed callback tears down after remaining TTL elapses");
        }
        assertEquals(1, teardowns.get(), "M1: torn down exactly once");

        // B1: null DisplayListener refuses pool creation and cleans up partial resources.
        java.util.concurrent.atomic.AtomicInteger cleanedPartial =
                new java.util.concurrent.atomic.AtomicInteger();
        assertFalse(ShimLogic.SnapPoolPolicy.acceptDisplayListenerOrCleanup(null,
                cleanedPartial::incrementAndGet),
                "B1: null DisplayListener refuses pool slot creation");
        assertEquals(1, cleanedPartial.get(), "B1: partial VirtualDisplay/ImageReader cleaned up");
        assertTrue(ShimLogic.SnapPoolPolicy.acceptDisplayListenerOrCleanup(new Object(),
                cleanedPartial::incrementAndGet),
                "B1: non-null DisplayListener allows pool slot creation");
        assertEquals(1, cleanedPartial.get(), "B1: cleanup not invoked when listener present");

        // M1: exception on very first capture still arms idle expiry timer and closes slot at TTL.
        ShimLogic.SnapFreshnessTracker errFresh = new ShimLogic.SnapFreshnessTracker();
        ShimLogic.SnapPoolSlotState errSlot = new ShimLogic.SnapPoolSlotState(
                errFresh, errFresh.displayGen(), 16, 2_000L);
        java.util.concurrent.atomic.AtomicLong errScheduled =
                new java.util.concurrent.atomic.AtomicLong(-1L);
        java.util.concurrent.atomic.AtomicInteger errTeardowns =
                new java.util.concurrent.atomic.AtomicInteger();
        java.util.concurrent.atomic.AtomicBoolean threwOnFirst =
                new java.util.concurrent.atomic.AtomicBoolean();
        ShimLogic.SnapPoolSlotState.Frame errFrame = fakeFrame(2, 2, 2_000L, (byte) 0x66);
        try {
            synchronized (poolLock) {
                errSlot.captureLocked(
                        () -> errFrame,
                        2, 2, 100L, 40L, ShimLogic.SNAP_POOL_IDLE_TTL_MS,
                        () -> false, () -> 2_100L, () -> 2_500L,
                        errScheduled::set,
                        rgba -> { throw new IllegalStateException("first encode failed"); },
                        () -> { errTeardowns.incrementAndGet(); errSlot.teardownLocked(null); });
            }
        } catch (IllegalStateException expected) {
            threwOnFirst.set(true);
            passed++;
        }
        assertTrue(threwOnFirst.get(), "M1: first-capture encoder exception propagated");
        assertEquals(Long.valueOf(ShimLogic.SNAP_POOL_IDLE_TTL_MS), Long.valueOf(errScheduled.get()),
                "M1: idle timer armed even when first capture throws");
        assertEquals(0, errTeardowns.get(), "M1: live slot not prematurely torn down");
        synchronized (poolLock) {
            assertTrue(errSlot.onIdleTimerLocked(
                    2_100L + ShimLogic.SNAP_POOL_IDLE_TTL_MS,
                    ShimLogic.SNAP_POOL_IDLE_TTL_MS,
                    errScheduled::set,
                    () -> { errTeardowns.incrementAndGet(); errSlot.teardownLocked(null); }),
                    "M1: slot torn down once TTL elapses after first-capture exception");
        }
        assertEquals(1, errTeardowns.get(), "M1: torn down exactly once after exception TTL");

        // B1(b): display invalidation during warm capture/copy returns null and tears down.
        ShimLogic.SnapFreshnessTracker invFresh = new ShimLogic.SnapFreshnessTracker();
        ShimLogic.SnapPoolSlotState invSlot = new ShimLogic.SnapPoolSlotState(
                invFresh, invFresh.displayGen(), 16, 100L);
        java.util.concurrent.atomic.AtomicBoolean invTorn = new java.util.concurrent.atomic.AtomicBoolean();
        ShimLogic.SnapPoolSlotState.Frame invalidatingCopyFrame = new ShimLogic.SnapPoolSlotState.Frame() {
            @Override public int width() { return 2; }
            @Override public int height() { return 2; }
            @Override public long imageTsNs() { return 100L; }
            @Override public void copyInto(byte[] dst) {
                java.util.Arrays.fill(dst, (byte) 0x55);
                invFresh.invalidateDisplay();
                invSlot.markInvalidatedAndNotify();
            }
            @Override public void close() {}
        };
        java.util.concurrent.atomic.AtomicBoolean gaveInvFrame = new java.util.concurrent.atomic.AtomicBoolean();
        byte[] invResult;
        synchronized (poolLock) {
            invResult = invSlot.captureLocked(
                    () -> gaveInvFrame.compareAndSet(false, true) ? invalidatingCopyFrame : null,
                    2, 2, 40L, 40L, ShimLogic.SNAP_POOL_IDLE_TTL_MS,
                    () -> false, realMs, () -> 200L,
                    d -> {}, rgba -> rgba.clone(),
                    () -> { invTorn.set(true); invSlot.teardownLocked(null); });
        }
        assertNull(invResult, "B1(b): display invalidation during copy returns null");
        assertTrue(invTorn.get(), "B1(b): invalidated slot torn down");

        // B2: concurrent capture + drain + invalidation + teardown completes without deadlock.
        try {
            final int iterations = 200;
            for (int i = 0; i < iterations; i++) {
                Object lck = new Object();
                ShimLogic.SnapFreshnessTracker f = new ShimLogic.SnapFreshnessTracker();
                ShimLogic.SnapPoolSlotState s = new ShimLogic.SnapPoolSlotState(f, f.displayGen(), 16, 1L);
                java.util.concurrent.atomic.AtomicBoolean done = new java.util.concurrent.atomic.AtomicBoolean();
                ShimLogic.SnapPoolSlotState.Frame fr = fakeFrame(2, 2, 10L + i, (byte) 0x77);
                Thread drainer = new Thread(() -> {
                    while (!done.get() && !s.isSlotClosed()) {
                        s.drainLatestImage(() -> fr, 2, 2, () -> 20L);
                    }
                }, "test-b2-drain");
                Thread capturer = new Thread(() -> {
                    synchronized (lck) {
                        s.captureLocked(() -> fr, 2, 2, 20L, 20L, 10_000L,
                                () -> false, realMs, () -> 20L,
                                d -> {}, rgba -> rgba.clone(),
                                () -> s.teardownLocked(null));
                    }
                }, "test-b2-capture");
                Thread killer = new Thread(() -> {
                    f.invalidateDisplay();
                    s.markInvalidatedAndNotify();
                    synchronized (lck) {
                        s.teardownLocked(null);
                    }
                }, "test-b2-killer");
                drainer.start();
                capturer.start();
                killer.start();
                capturer.join(2_000L);
                killer.join(2_000L);
                done.set(true);
                drainer.join(2_000L);
                assertFalse(capturer.isAlive() || killer.isAlive() || drainer.isAlive(),
                        "B2: no deadlock on iteration " + i);
            }
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            throw new AssertionError("Interrupted in B2 deadlock test", e);
        }
    }

    private static void testEventStreamHelpers() {
        // Request parsing defaults
        ShimLogic.StreamEventsReq def1 = ShimLogic.parseStreamEventsReq(new byte[0]);
        assertEquals(ShimLogic.ALL_EVENT_KINDS, def1.kinds, "empty body subscribes all 5 kinds");
        assertEquals(64, def1.maxQueue, "default max_queue == 64");
        assertTrue(def1.needsUiAutomation(), "all kinds needs UiAutomation");

        ShimLogic.StreamEventsReq def2 = ShimLogic.parseStreamEventsReq(utf8("{\"kinds\":[]}"));
        assertEquals(ShimLogic.ALL_EVENT_KINDS, def2.kinds, "empty kinds array subscribes all 5 kinds");

        ShimLogic.StreamEventsReq sub = ShimLogic.parseStreamEventsReq(
                utf8("{\"kinds\":[\"display\",\"crash\",\"display\"],\"max_queue\":128}"));
        assertEquals(java.util.Arrays.asList("crash", "display"), sub.kinds, "deduped canonical order");
        assertEquals(128, sub.maxQueue, "explicit max_queue == 128");
        assertFalse(sub.needsUiAutomation(), "crash+display does not need UiAutomation");
        assertTrue(sub.wants("crash") && sub.wants("display") && !sub.wants("toast"), "wants() exact match");

        assertEquals(1, ShimLogic.parseStreamEventsReq(utf8("{\"max_queue\":1}")).maxQueue, "max_queue min 1");
        assertEquals(256, ShimLogic.parseStreamEventsReq(utf8("{\"max_queue\":256}")).maxQueue, "max_queue max 256");

        expectThrows(() -> ShimLogic.parseStreamEventsReq(utf8("{\"kinds\":[\"battery\"]}")),
                "reject unknown event kind");
        expectThrows(() -> ShimLogic.parseStreamEventsReq(utf8("{\"kinds\":\"activity\"}")),
                "reject non-array kinds");
        expectThrows(() -> ShimLogic.parseStreamEventsReq(utf8("{\"kinds\":[\"activity\",1]}")),
                "reject non-string kind entry");
        expectThrows(() -> ShimLogic.parseStreamEventsReq(utf8("{\"max_queue\":0}")),
                "reject max_queue 0");
        expectThrows(() -> ShimLogic.parseStreamEventsReq(utf8("{\"max_queue\":257}")),
                "reject max_queue 257");
        expectThrows(() -> ShimLogic.parseStreamEventsReq(utf8("{\"max_queue\":10.5}")),
                "reject float max_queue");
        expectThrows(() -> ShimLogic.parseStreamEventsReq(utf8("{\"unknown\":true}")),
                "reject unknown field");
        expectThrows(() -> ShimLogic.parseStreamEventsReq(utf8("{\"max_queue\":1,\"max_queue\":2}")),
                "reject duplicate key");
        expectThrows(() -> ShimLogic.parseStreamEventsReq(utf8("{} trailing")),
                "reject trailing tokens");

        // Ack & event JSON formatting
        assertEquals("{\"ok\":true,\"subscribed\":true,\"kinds\":[\"activity\",\"crash\"]}",
                ShimLogic.formatStreamEventsAckJson(java.util.Arrays.asList("activity", "crash")),
                "ack JSON exact format");

        String evJson = ShimLogic.formatStreamEventJson(
                7L, 1735300000000L, "activity", "com.example.app", ".MainActivity",
                "Bearer secret-tok-123\nline2\thttps://example.com/cb?code=xyz", 2L);
        assertFalse(evJson.contains("\n") || evJson.contains("\r"), "event JSON is single-line");
        assertTrue(evJson.startsWith("{\"seq\":7,\"ts_ms\":1735300000000,\"kind\":\"activity\","), "event prefix");
        assertFalse(evJson.contains("secret-tok-123"), "bearer secret redacted in event summary");
        assertFalse(evJson.contains("code=xyz"), "query secret redacted in event summary");
        assertTrue(evJson.endsWith(",\"dropped\":2}"), "event dropped suffix");

        String hbJson = ShimLogic.formatStreamEventJson(8L, 1735300015000L, "heartbeat", "", "", "", 0L);
        assertTrue(hbJson.contains("\"kind\":\"heartbeat\""), "heartbeat wire kind accepted");
        expectThrows(() -> ShimLogic.formatStreamEventJson(1L, 0L, "bogus", "", "", "", 0L),
                "invalid wire kind rejected");

        String longSummary = ShimLogic.sanitizeEventSummary(repeatChar('x', 800));
        assertEquals(512, longSummary.length(), "summary truncated to 512 chars");

        // Surrogate pair truncation boundary check (511 'a' + emoji pair => keeps 511 'a' without lone high surrogate)
        String emojiInput = repeatChar('a', 511) + "\uD83D\uDE00";
        String emojiTrunc = ShimLogic.sanitizeEventSummary(emojiInput);
        assertEquals(511, emojiTrunc.length(), "surrogate pair not split at 512 char cap");

        // Bounded FIFO queue overflow, drop counter, and close wakeup
        ShimLogic.EventStreamQueue q = new ShimLogic.EventStreamQueue(3);
        assertTrue(q.offer(1L, "activity", "p", "a", "e1"), "offer e1");
        assertTrue(q.offer(2L, "activity", "p", "a", "e2"), "offer e2");
        assertTrue(q.offer(3L, "activity", "p", "a", "e3"), "offer e3");
        assertTrue(q.offer(4L, "activity", "p", "a", "e4"), "offer e4 drops e1");
        assertTrue(q.offer(5L, "activity", "p", "a", "e5"), "offer e5 drops e2");
        assertEquals(3, q.size(), "queue stays bounded at 3");
        assertEquals(Long.valueOf(2L), Long.valueOf(q.droppedCount()), "dropped oldest count == 2");
        assertEquals("e3", q.pollWait(10L).summary, "FIFO kept e3");
        assertEquals("e4", q.pollWait(10L).summary, "FIFO kept e4");
        assertEquals("e5", q.pollWait(10L).summary, "FIFO kept e5");
        assertNull(q.pollWait(15L), "empty queue returns null after timeout");

        try {
            java.util.concurrent.atomic.AtomicReference<ShimLogic.StreamEventItem> woken =
                    new java.util.concurrent.atomic.AtomicReference<>(new ShimLogic.StreamEventItem(0L, "activity", "", "", "s"));
            Thread waiter = new Thread(() -> woken.set(q.pollWait(5_000L)), "test-eq-waiter");
            long t0 = System.nanoTime();
            waiter.start();
            Thread.sleep(20L);
            q.close();
            waiter.join(500L);
            long elapsedMs = (System.nanoTime() - t0) / 1_000_000L;
            assertFalse(waiter.isAlive(), "close wakes blocked pollWait");
            assertNull(woken.get(), "closed pollWait returns null");
            assertTrue(elapsedMs < 1_000L, "close wakeup was prompt");
            assertFalse(q.offer(6L, "activity", "p", "a", "after-close"), "offer after close returns false");
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            throw new AssertionError("Interrupted in queue close test", e);
        }

        // Crash logcat parser
        assertNull(ShimLogic.parseCrashLogcatLine(null), "null crash line ignored");
        assertNull(ShimLogic.parseCrashLogcatLine("   "), "blank crash line ignored");
        assertNull(ShimLogic.parseCrashLogcatLine("--------- beginning of crash"), "crash banner ignored");
        assertNull(ShimLogic.parseCrashLogcatLine("E/AndroidRuntime( 1234): \tat com.example.Foo.bar(Foo.java:42)"),
                "stack frame noise ignored");
        assertNull(ShimLogic.parseCrashLogcatLine("E/AndroidRuntime( 1234): \t... 12 more"),
                "truncated stack frame noise ignored");

        String[] procLine = ShimLogic.parseCrashLogcatLine(
                "E/AndroidRuntime( 1234): Process: com.example.app, PID: 1234");
        assertTrue(procLine != null, "Process line parsed");
        assertEquals("com.example.app", procLine[0], "Process pkg extracted");

        String[] anrLine = ShimLogic.parseCrashLogcatLine(
                "E/ActivityManager(  800): ANR in com.example.anr (com.example.anr/.MainActivity)");
        assertTrue(anrLine != null, "ANR line parsed");
        assertEquals("com.example.anr", anrLine[0], "ANR pkg extracted");

        String[] cmdLine = ShimLogic.parseCrashLogcatLine(
                "F/DEBUG   ( 2000): Cmdline: com.example.nativecrash");
        assertTrue(cmdLine != null, "Cmdline parsed");
        assertEquals("com.example.nativecrash", cmdLine[0], "Cmdline pkg extracted");

        String[] fatalLine = ShimLogic.parseCrashLogcatLine(
                "E/AndroidRuntime( 1234): java.lang.RuntimeException: failed token=supersecret123");
        assertTrue(fatalLine != null, "fatal exception line parsed");
        assertEquals("", fatalLine[0], "fatal line has empty pkg");
        assertFalse(fatalLine[1].contains("supersecret123"), "secret redacted in crash summary");

        // M3-android: crash monitor restart/backoff & terminal failure policy
        ShimLogic.CrashMonitorDecision r1 = ShimLogic.decideCrashMonitorRestart(
                false, 1, true, false, 100L, 0, 5, 250L, 4_000L, 30_000L);
        assertTrue(r1.shouldRestart && !r1.terminalFailure, "unexpected exit restarts monitor");
        assertEquals(Long.valueOf(250L), Long.valueOf(r1.backoffMs), "attempt 1 backoff == 250ms");
        assertEquals(1, r1.nextConsecutiveFailures, "failure count == 1");

        ShimLogic.CrashMonitorDecision r2 = ShimLogic.decideCrashMonitorRestart(
                false, 1, true, false, 100L, r1.nextConsecutiveFailures, 5, 250L, 4_000L, 30_000L);
        assertTrue(r2.shouldRestart && r2.backoffMs == 500L && r2.nextConsecutiveFailures == 2,
                "attempt 2 exponential backoff == 500ms");

        ShimLogic.CrashMonitorDecision rHealthyReset = ShimLogic.decideCrashMonitorRestart(
                false, 1, true, false, 35_000L, 4, 5, 250L, 4_000L, 30_000L);
        assertTrue(rHealthyReset.shouldRestart && rHealthyReset.backoffMs == 250L
                && rHealthyReset.nextConsecutiveFailures == 1, "healthy run resets backoff counter");

        ShimLogic.CrashMonitorDecision rTerm = ShimLogic.decideCrashMonitorRestart(
                false, 1, true, false, 50L, 5, 5, 250L, 4_000L, 30_000L);
        assertFalse(rTerm.shouldRestart, "exceeding maxRestarts stops restarting");
        assertTrue(rTerm.terminalFailure, "exceeding maxRestarts flags terminalFailure");

        ShimLogic.CrashMonitorDecision rNoSub = ShimLogic.decideCrashMonitorRestart(
                false, 0, true, false, 50L, 0, 5, 250L, 4_000L, 30_000L);
        assertFalse(rNoSub.shouldRestart || rNoSub.terminalFailure, "clean exit when subscribers == 0");
        ShimLogic.CrashMonitorDecision rShutdown = ShimLogic.decideCrashMonitorRestart(
                true, 2, true, false, 50L, 0, 5, 250L, 4_000L, 30_000L);
        assertFalse(rShutdown.shouldRestart || rShutdown.terminalFailure, "clean exit on shutdown");
        ShimLogic.CrashMonitorDecision rStaleGen = ShimLogic.decideCrashMonitorRestart(
                false, 2, false, false, 50L, 0, 5, 250L, 4_000L, 30_000L);
        assertFalse(rStaleGen.shouldRestart || rStaleGen.terminalFailure, "clean exit on stale generation");

        // M4(a): null display listener fails cleanly
        boolean threwNullListener = false;
        try {
            ShimLogic.requireDisplayListener(null);
        } catch (IllegalStateException expected) {
            threwNullListener = true;
            passed++;
        }
        assertTrue(threwNullListener, "M4(a): null DisplayListener throws IllegalStateException");
        Object dummyListener = new Object();
        assertTrue(ShimLogic.requireDisplayListener(dummyListener) == dummyListener,
                "M4(a): non-null DisplayListener passes");

        // M4(b): accessibility disconnect handling for UI-auto event streams
        java.util.concurrent.atomic.AtomicInteger closedStreams =
                new java.util.concurrent.atomic.AtomicInteger();
        assertTrue(ShimLogic.handleUiAutoDisconnectForStreams(false, true, () -> true,
                closedStreams::incrementAndGet), "M4(b): successful reconnect keeps streams open");
        assertEquals(0, closedStreams.get(), "M4(b): no stream closed on successful reconnect");
        assertFalse(ShimLogic.handleUiAutoDisconnectForStreams(false, true, () -> false,
                closedStreams::incrementAndGet), "M4(b): failed reconnect returns false");
        assertEquals(1, closedStreams.get(), "M4(b): affected streams closed on failed reconnect");
        assertFalse(ShimLogic.handleUiAutoDisconnectForStreams(false, true, () -> {
            throw new IllegalStateException("binder dead");
        }, closedStreams::incrementAndGet), "M4(b): throwing reconnect returns false");
        assertEquals(2, closedStreams.get(), "M4(b): affected streams closed on throwing reconnect");
        assertTrue(ShimLogic.handleUiAutoDisconnectForStreams(false, false, () -> false,
                closedStreams::incrementAndGet), "M4(b): no UI-auto subscribers skips reconnect");
        assertEquals(2, closedStreams.get(), "M4(b): non-UI-auto streams untouched");

        // M4(c): toast vs Notification classification (exact class match, never substring)
        assertTrue(ShimLogic.isToastEvent(true, "android.widget.Toast$TN", false),
                "M4(c): real Toast$TN event accepted");
        assertTrue(ShimLogic.isToastEvent(true, "android.widget.Toast", false),
                "M4(c): android.widget.Toast accepted");
        assertTrue(ShimLogic.isToastEvent(true, "Toast", false),
                "M4(c): exact simple Toast accepted");
        assertTrue(ShimLogic.isToastEvent(true, "Toast$TN", false),
                "M4(c): exact simple Toast$TN accepted");
        assertFalse(ShimLogic.isToastEvent(true, "android.widget.Toast", true),
                "M4(c): android.widget.Toast rejected when parcelable is Notification");
        assertFalse(ShimLogic.isToastEvent(true, "android.widget.Toast$TN", true),
                "M4(c): android.widget.Toast$TN rejected when parcelable is Notification");
        assertFalse(ShimLogic.isToastEvent(true, "android.app.Notification", true),
                "M4(c): Notification with parcelable Notification rejected");
        assertFalse(ShimLogic.isToastEvent(true, "android.app.Notification", false),
                "M4(c): arbitrary non-Toast className rejected even with text");
        assertFalse(ShimLogic.isToastEvent(true, "com.example.NotAToast", false),
                "M4(c): substring NotAToast rejected");
        assertFalse(ShimLogic.isToastEvent(true, "com.example.MyToast", false),
                "M4(c): substring MyToast rejected");
        assertFalse(ShimLogic.isToastEvent(true, "com.example.Foo$NotAToast", false),
                "M4(c): inner substring NotAToast rejected");
        assertFalse(ShimLogic.isToastEvent(true, "com.example.ToastNotification", true),
                "M4(c): parcelable Notification rejected even if className contains Toast");
        assertFalse(ShimLogic.isToastEvent(false, "android.widget.Toast$TN", false),
                "M4(c): non-notification event type rejected");

        // M4(d): password suppression
        assertEquals("", ShimLogic.extractSafeEventSummary(true, "hunter2", "Password field"),
                "M4(d): password event suppresses text and contentDescription");
        assertEquals("Sign in", ShimLogic.extractSafeEventSummary(false, "Sign in", "Button"),
                "M4(d): non-password event prefers joinedText");
        assertEquals("Close", ShimLogic.extractSafeEventSummary(false, "", "Close"),
                "M4(d): non-password event falls back to contentDescription");
    }

    private static String repeatChar(char c, int count) {
        StringBuilder sb = new StringBuilder(count);
        for (int i = 0; i < count; i++) {
            sb.append(c);
        }
        return sb.toString();
    }

    private static void testV5DisplayRpcAndFnv1a() {
        assertEquals(22, ShimLogic.HYD1_RPC_DISPLAY, "HYD1_RPC_DISPLAY opcode must be 22");
        assertEquals("cbf29ce484222325",
                ShimLogic.fnv1a64Hex(new byte[0]), "fnv1a64 empty vector");
        assertEquals("af63dc4c8601ec8c",
                ShimLogic.fnv1a64Hex("a".getBytes(java.nio.charset.StandardCharsets.UTF_8)), "fnv1a64 'a'");
        assertEquals("85944171f73967e8",
                ShimLogic.fnv1a64Hex("foobar".getBytes(java.nio.charset.StandardCharsets.UTF_8)), "fnv1a64 'foobar'");

        ShimLogic.DisplayRpcReq createReq = ShimLogic.parseDisplayRpcReq(
                "{\"action\":\"create\",\"name\":\"agent-1\",\"width\":720,\"height\":1280,\"dpi\":320}"
                        .getBytes(java.nio.charset.StandardCharsets.UTF_8));
        assertEquals("create", createReq.action, "display create action");
        assertEquals("agent-1", createReq.name, "display create name");
        assertEquals(720, createReq.width, "display create width");
        assertEquals(1280, createReq.height, "display create height");
        assertEquals(320, createReq.dpi, "display create dpi");

        ShimLogic.DisplayRpcReq listReq = ShimLogic.parseDisplayRpcReq(
                "{\"action\":\"list\"}".getBytes(java.nio.charset.StandardCharsets.UTF_8));
        assertEquals("list", listReq.action, "display list action");

        ShimLogic.DisplayRpcReq destroyReq = ShimLogic.parseDisplayRpcReq(
                "{\"action\":\"destroy\",\"display_id\":7}".getBytes(java.nio.charset.StandardCharsets.UTF_8));
        assertEquals("destroy", destroyReq.action, "display destroy action");
        assertEquals(7, destroyReq.displayId, "display destroy id");

        expectThrows(() -> ShimLogic.parseDisplayRpcReq(
                "{\"action\":\"create\",\"name\":\"bad name!\"}".getBytes(java.nio.charset.StandardCharsets.UTF_8)),
                "invalid display name rejected");
        expectThrows(() -> ShimLogic.parseDisplayRpcReq(
                "{\"action\":\"create\",\"width\":319}".getBytes(java.nio.charset.StandardCharsets.UTF_8)),
                "width below min rejected");
        expectThrows(() -> ShimLogic.parseDisplayRpcReq(
                "{\"action\":\"create\",\"height\":2561}".getBytes(java.nio.charset.StandardCharsets.UTF_8)),
                "height above max rejected");
        expectThrows(() -> ShimLogic.parseDisplayRpcReq(
                "{\"action\":\"create\",\"dpi\":119}".getBytes(java.nio.charset.StandardCharsets.UTF_8)),
                "dpi below min rejected");
        expectThrows(() -> ShimLogic.parseDisplayRpcReq(
                "{\"action\":\"destroy\",\"display_id\":0}".getBytes(java.nio.charset.StandardCharsets.UTF_8)),
                "destroy display_id 0 rejected");
        expectThrows(() -> ShimLogic.parseDisplayRpcReq(
                "{\"action\":\"list\",\"extra\":true}".getBytes(java.nio.charset.StandardCharsets.UTF_8)),
                "unknown display RPC key rejected");
        expectThrows(() -> ShimLogic.parseDisplayRpcReq(
                "{\"action\":\"list\",\"action\":\"create\"}".getBytes(java.nio.charset.StandardCharsets.UTF_8)),
                "duplicate display RPC key rejected");
        expectThrows(() -> ShimLogic.parseDisplayRpcReq(
                "{\"action\":\"create\",\"name\":\"a\",\"ttl_ms\":0}".getBytes(java.nio.charset.StandardCharsets.UTF_8)),
                "display ttl_ms 0 rejected");
        expectThrows(() -> ShimLogic.parseDisplayRpcReq(
                "{\"action\":\"create\",\"name\":\"a\",\"ttl_ms\":3600001}".getBytes(java.nio.charset.StandardCharsets.UTF_8)),
                "display ttl_ms above max rejected");
        expectThrows(() -> ShimLogic.parseDisplayRpcReq(
                "{\"action\":\"list\",\"width\":720}".getBytes(java.nio.charset.StandardCharsets.UTF_8)),
                "stray width on display list rejected");
        expectThrows(() -> ShimLogic.parseDisplayRpcReq(
                "{\"action\":\"destroy\",\"display_id\":7,\"name\":\"x\"}".getBytes(java.nio.charset.StandardCharsets.UTF_8)),
                "stray name on display destroy rejected");

        ShimLogic.DisplayRpcReq ttlReq = ShimLogic.parseDisplayRpcReq(
                "{\"action\":\"create\",\"name\":\"agent-2\",\"ttl_ms\":60000}"
                        .getBytes(java.nio.charset.StandardCharsets.UTF_8));
        assertEquals(60000, (int) ttlReq.ttlMs, "display create ttl_ms parsed");

        // HYD1_RPC_CLIPBOARD = 23 and exact whitespace preservation.
        assertEquals(23, ShimLogic.HYD1_RPC_CLIPBOARD, "HYD1_RPC_CLIPBOARD opcode must be 23");
        ShimLogic.ClipboardRpcReq clipGet = ShimLogic.parseClipboardRpcReq(
                "{\"op\":\"get\"}".getBytes(java.nio.charset.StandardCharsets.UTF_8));
        assertEquals("get", clipGet.op, "clipboard get op");
        ShimLogic.ClipboardRpcReq clipSet = ShimLogic.parseClipboardRpcReq(
                "{\"op\":\"set\",\"text\":\"  lead\\nmid\\ttrail  \"}"
                        .getBytes(java.nio.charset.StandardCharsets.UTF_8));
        assertEquals("  lead\nmid\ttrail  ", clipSet.text, "clipboard set preserves exact whitespace");
        expectThrows(() -> ShimLogic.parseClipboardRpcReq(
                "{\"op\":\"get\",\"text\":\"x\"}".getBytes(java.nio.charset.StandardCharsets.UTF_8)),
                "clipboard get rejects text");
        expectThrows(() -> ShimLogic.parseClipboardRpcReq(
                "{\"op\":\"set\",\"text\":\"a\\u0000b\"}".getBytes(java.nio.charset.StandardCharsets.UTF_8)),
                "clipboard set rejects NUL");
        expectThrows(() -> ShimLogic.parseClipboardRpcReq(
                "{\"op\":\"set\",\"text\":\"x\",\"extra\":1}".getBytes(java.nio.charset.StandardCharsets.UTF_8)),
                "clipboard set rejects extra field");

        // UiTreeReq peek flag must NOT clobber SnapshotCache.
        ShimLogic.UiTreeReq defaultUi = ShimLogic.parseUiTreeReq(
                "{}".getBytes(java.nio.charset.StandardCharsets.UTF_8));
        assertFalse(defaultUi.peek, "ui peek defaults false");
        ShimLogic.UiTreeReq peekUi = ShimLogic.parseUiTreeReq(
                "{\"compact\":true,\"peek\":true}".getBytes(java.nio.charset.StandardCharsets.UTF_8));
        assertTrue(peekUi.peek, "ui peek true parsed");

        ShimLogic.SnapshotCache cache = new ShimLogic.SnapshotCache(4, "g00000001-");
        String s1 = cache.record(0, java.util.Collections.emptyMap());
        String peeked = cache.recordOrPeek(0, java.util.Collections.emptyMap(), true);
        assertEquals(s1, peeked, "peek returns existing latest snapshot_id");
        assertEquals(s1, cache.latestSnapshotId(0), "peek does not advance SnapshotCache");
        assertTrue(cache.isLatest(0, s1), "s1 remains valid after peek read");
        String s2 = cache.recordOrPeek(0, java.util.Collections.emptyMap(), false);
        assertFalse(s1.equals(s2), "non-peek record advances SnapshotCache");
        assertFalse(cache.isLatest(0, s1), "s1 invalidated only by non-peek record");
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
