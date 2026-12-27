// SPDX-License-Identifier: Apache-2.0
package com.hydraulics.server;

import android.content.*;
import android.graphics.Rect;
import android.hardware.display.VirtualDisplay;
import android.media.*;
import android.os.*;
import android.view.Surface;
import java.io.IOException;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;
import java.util.*;
import java.util.concurrent.atomic.*;
import java.util.function.BooleanSupplier;
import java.util.function.LongSupplier;

/**
 * Wires Android virtual displays, Camera2, optional GLES 2.0 affine filters, and
 * {@code AudioRecord} into Blood's native {@code AMediaCodec} encoder loop and
 * zero-copy {@code writev()} packet framing.
 */
final class VideoAudioBridge {

    static final class VideoConfig {
        final int codecId;
        final int videoSource;
        final int displayId;
        final int maxSize;
        final int minSizeAlignment;
        final boolean ignoreVideoEncoderConstraints;
        final int bitRate;
        final float maxFps;
        final float angleDeg;
        final int captureOrientOrd;
        final boolean captureOrientLocked;
        final boolean captureOrientInitial;
        final boolean downsizeOnError;
        final boolean vdDestroyContent;
        final boolean vdSystemDecorations;
        final boolean vdDesktopMode;
        final boolean flexDisplay;
        final int displayImePolicy;
        final boolean sendStreamMeta;
        final boolean sendFrameMeta;
        final String encoderName;
        final String codecOptions;
        final String cropSpec;
        final String newDisplaySpec;
        final String vdName;
        final String cameraId;
        final int cameraFacing;
        final String cameraSize;
        final String cameraAr;
        final int cameraFps;
        final boolean cameraHighSpeed;
        final boolean cameraTorch;
        final float cameraZoom;

        VideoConfig(long[] p, String[] s, boolean sendStreamMeta, boolean sendFrameMeta) {
            this.codecId = (int) p[NativeBridge.P_VIDEO_CODEC_ID];
            this.videoSource = (int) p[NativeBridge.P_VIDEO_SOURCE];
            this.displayId = (int) p[NativeBridge.P_DISPLAY_ID];
            this.maxSize = (int) p[NativeBridge.P_MAX_SIZE];
            int align = (int) p[NativeBridge.P_MIN_SIZE_ALIGNMENT];
            this.minSizeAlignment = (align >= 1 && (align & (align - 1)) == 0) ? align : 1;
            this.ignoreVideoEncoderConstraints = p[NativeBridge.P_IGNORE_VIDEO_ENCODER_CONSTRAINTS] != 0;
            this.bitRate = (int) p[NativeBridge.P_VIDEO_BIT_RATE];
            this.maxFps = p[NativeBridge.P_MAX_FPS_MILLI] / 1000.0f;
            this.angleDeg = p[NativeBridge.P_ANGLE_MILLI] / 1000.0f;
            this.captureOrientOrd = (int) p[NativeBridge.P_CAPTURE_ORIENT_ORD];
            this.captureOrientLocked = p[NativeBridge.P_CAPTURE_ORIENT_LOCKED] != 0;
            this.captureOrientInitial = p[NativeBridge.P_CAPTURE_ORIENT_INITIAL] != 0;
            this.downsizeOnError = p[NativeBridge.P_DOWNSIZE_ON_ERROR] != 0;
            this.vdDestroyContent = p[NativeBridge.P_VD_DESTROY_CONTENT] != 0;
            this.vdSystemDecorations = p[NativeBridge.P_VD_SYSTEM_DECORATIONS] != 0;
            this.vdDesktopMode = p[NativeBridge.P_VD_DESKTOP_MODE] != 0;
            this.flexDisplay = p[NativeBridge.P_FLEX_DISPLAY] != 0;
            this.displayImePolicy = (int) p[NativeBridge.P_DISPLAY_IME_POLICY];
            this.sendStreamMeta = sendStreamMeta;
            this.sendFrameMeta = sendFrameMeta;
            this.encoderName = s[NativeBridge.S_VIDEO_ENCODER];
            this.codecOptions = s[NativeBridge.S_VIDEO_CODEC_OPTIONS];
            this.cropSpec = s[NativeBridge.S_CROP];
            this.newDisplaySpec = s[NativeBridge.S_NEW_DISPLAY];
            this.vdName = s[NativeBridge.S_VD_NAME];
            this.cameraId = s[NativeBridge.S_CAMERA_ID];
            this.cameraFacing = (int) p[NativeBridge.P_CAMERA_FACING];
            this.cameraSize = s[NativeBridge.S_CAMERA_SIZE];
            this.cameraAr = s[NativeBridge.S_CAMERA_AR];
            this.cameraFps = (int) p[NativeBridge.P_CAMERA_FPS];
            this.cameraHighSpeed = p[NativeBridge.P_CAMERA_HIGH_SPEED] != 0;
            this.cameraTorch = p[NativeBridge.P_CAMERA_TORCH] != 0;
            long zoomMilli = p[NativeBridge.P_CAMERA_ZOOM_MILLI];
            this.cameraZoom = zoomMilli > 0 ? zoomMilli / 1000.0f : 1.0f;
        }
    }

    private static final int SAMPLE_RATE = 48000, CHANNELS = 2, BYTES_PER_SAMPLE = 2;
    private static final int AUDIO_ENCODING = AudioFormat.ENCODING_PCM_16BIT;
    private static final int CHANNEL_CONFIG = AudioFormat.CHANNEL_IN_STEREO;
    private static final int MAX_AUDIO_READ = 1024 * CHANNELS * BYTES_PER_SAMPLE;
    private static final int DEFAULT_IFRAME_INTERVAL_SEC = 10;
    private static final long REPEAT_PREV_FRAME_US = 100_000L;
    private static final int[] MAX_SIZE_FALLBACK = { 2560, 1920, 1600, 1280, 1024, 800 };
    private static final int MAX_CONSECUTIVE_ERRORS = 3;
    private static final int FLEX_DEFAULT_WIDTH = 1280, FLEX_DEFAULT_HEIGHT = 960, FLEX_DEFAULT_DPI = 160;
    private static final long WARM_SCREEN_CHECK_INTERVAL_MS = 2_000L;
    private static final int WARM_REATTACH_DRAIN_LIMIT = 64;
    private static final int WARM_REATTACH_SYNC_RETRIES = 8;

    private static final ShimLogic.CodecAlignmentRegistry CODEC_ALIGNMENT_REGISTRY =
            new ShimLogic.CodecAlignmentRegistry();
    private static final Object CODEC_LIST_LOCK = new Object();
    private static volatile MediaCodecInfo[] cachedRegularCodecs;
    private static volatile MediaCodecInfo[] cachedAllCodecs;

    static final class WarmSlot {
        final ShimLogic.WarmEncoderKey key;
        final long vencHandle;
        final Surface encoderSurface;
        final VirtualDisplay vd;
        final IBinder sc;
        final MediaCodec fallbackCodec;
        final byte[] fallbackCsd;
        final int appliedBitRate;
        final long parkedAtNs;
        final long expiresAtNs;
        final int ttlMs;
        final Handler handler;
        Object displayListener;
        Runnable expiryTask;
        Runnable screenCheckTask;
        boolean closed;

        WarmSlot(ShimLogic.WarmEncoderKey key, long vencHandle, Surface encoderSurface,
                 VirtualDisplay vd, IBinder sc, MediaCodec fallbackCodec, byte[] fallbackCsd,
                 int appliedBitRate, long parkedAtNs, int ttlMs, Handler handler) {
            this.key = key;
            this.vencHandle = vencHandle;
            this.encoderSurface = encoderSurface;
            this.vd = vd;
            this.sc = sc;
            this.fallbackCodec = fallbackCodec;
            this.fallbackCsd = fallbackCsd;
            this.appliedBitRate = appliedBitRate;
            this.parkedAtNs = parkedAtNs;
            this.ttlMs = ShimLogic.WarmEncoderPolicy.clampWarmEncoderTtlMs(ttlMs);
            this.expiresAtNs = ShimLogic.WarmEncoderPolicy.computeExpiresAtNs(parkedAtNs, this.ttlMs);
            this.handler = handler;
        }

        void detachListenersLocked() {
            if (handler != null) {
                if (expiryTask != null) { handler.removeCallbacks(expiryTask); expiryTask = null; }
                if (screenCheckTask != null) { handler.removeCallbacks(screenCheckTask); screenCheckTask = null; }
            }
            if (displayListener != null) {
                Object listener = displayListener;
                displayListener = null;
                try { BinderShim.displayManager().unregisterDisplayListener(listener); }
                catch (Throwable ignored) {}
            }
        }

        void closeResources() {
            synchronized (this) {
                if (closed) { return; }
                closed = true;
                detachListenersLocked();
            }
            if (vd != null) { try { vd.release(); } catch (Throwable ignored) {} }
            if (sc != null) { try { BinderShim.SurfaceControl.destroyDisplay(sc); } catch (Throwable ignored) {} }
            if (vencHandle != 0L) { NativeBridge.nativeVencClose(vencHandle); }
            if (fallbackCodec != null) {
                try { fallbackCodec.stop(); } catch (IllegalStateException ignored) {}
                try { fallbackCodec.release(); } catch (Throwable ignored) {}
            }
            if (encoderSurface != null) { try { encoderSurface.release(); } catch (Throwable ignored) {} }
        }
    }

    static final class WarmEncoderPool implements AutoCloseable {
        private static final long PARK_WAIT_MS = ShimLogic.WarmSlotCoordinator.DEFAULT_PARK_WAIT_MS;
        private final ShimLogic.WarmSlotCoordinator<WarmSlot> coordinator;

        WarmEncoderPool() {
            this(System::nanoTime);
        }

        WarmEncoderPool(LongSupplier clockNs) {
            this.coordinator = new ShimLogic.WarmSlotCoordinator<>(clockNs, PARK_WAIT_MS);
        }

        long nowNs() {
            return coordinator.nowNs();
        }

        boolean isActive() {
            WarmSlot expired;
            boolean active;
            synchronized (coordinator.lock()) {
                expired = coordinator.evictIfExpiredLocked();
                if (expired != null) {
                    expired.detachListenersLocked();
                    active = false;
                } else {
                    WarmSlot cur = coordinator.peekRawLocked();
                    active = cur != null && !cur.closed && coordinator.pendingParks() == 0;
                }
            }
            if (expired != null) {
                Log.i("warm_encoder: evict (reason=expired)");
                expired.closeResources();
            }
            return active;
        }

        void beginPark() {
            coordinator.beginPark();
        }

        void abortPark(WarmSlot candidate) {
            coordinator.abortPark(candidate, WarmSlot::closeResources);
        }

        void commitPark(WarmSlot candidate) {
            if (candidate == null) {
                coordinator.abortPark(null, null);
                return;
            }
            int effTtl = ShimLogic.WarmEncoderPolicy.clampWarmEncoderTtlMs(candidate.ttlMs);
            Handler h = candidate.handler;
            if (h == null || candidate.closed || coordinator.isClosed()) {
                coordinator.abortPark(candidate, WarmSlot::closeResources);
                return;
            }

            Runnable expiry = () -> evictIfSame(candidate, "expired");
            final Runnable[] checkHolder = new Runnable[1];
            checkHolder[0] = () -> {
                if (!safeIsScreenOn(candidate.key.displayId)) {
                    evictIfSame(candidate, "screen_off");
                    return;
                }
                long remainingNs = candidate.expiresAtNs - coordinator.nowNs();
                if (remainingNs <= 0L) {
                    evictIfSame(candidate, "expired");
                    return;
                }
                long remainingMs = Math.max(1L,
                        (remainingNs + ShimLogic.WarmEncoderPolicy.NS_PER_MS - 1L) / ShimLogic.WarmEncoderPolicy.NS_PER_MS);
                synchronized (coordinator.lock()) {
                    if (!coordinator.isClosedLocked()
                            && coordinator.peekRawLocked() == candidate
                            && !candidate.closed) {
                        h.postDelayed(checkHolder[0], Math.min(WARM_SCREEN_CHECK_INTERVAL_MS, remainingMs));
                    }
                }
            };

            Object listener = null;
            try {
                listener = BinderShim.displayManager().registerDisplayListener(candidate.key.displayId, () -> {
                    if (!safeIsScreenOn(candidate.key.displayId)) {
                        evictIfSame(candidate, "screen_off");
                        return;
                    }
                    BinderShim.DisplayInfo cur = BinderShim.displayManager().getDisplayInfo(candidate.key.displayId);
                    if (cur == null
                            || cur.width != candidate.key.displayWidth
                            || cur.height != candidate.key.displayHeight
                            || cur.rotation != candidate.key.displayRotation) {
                        evictIfSame(candidate, "display_changed");
                    }
                }, h);
            } catch (Throwable t) {
                Log.w("warm_encoder: abort commitPark (registerDisplayListener failed: " + t.getMessage() + ")");
                coordinator.abortPark(candidate, WarmSlot::closeResources);
                return;
            }

            final Object registeredListener = listener;
            boolean published = coordinator.commitPark(
                    candidate,
                    candidate.parkedAtNs,
                    effTtl,
                    WarmSlot::detachListenersLocked,
                    slot -> {
                        slot.displayListener = registeredListener;
                        slot.expiryTask = expiry;
                        slot.screenCheckTask = checkHolder[0];
                        h.postDelayed(expiry, effTtl);
                        h.postDelayed(checkHolder[0], Math.min(WARM_SCREEN_CHECK_INTERVAL_MS, effTtl));
                    },
                    WarmSlot::closeResources);
            if (!published) {
                if (registeredListener != null) {
                    try { BinderShim.displayManager().unregisterDisplayListener(registeredListener); }
                    catch (Throwable ignored) {}
                }
                return;
            }
            Log.i("warm_encoder: parked (display=" + candidate.key.displayId + ", " + candidate.key.encW
                    + "x" + candidate.key.encH + ", ttl=" + effTtl + "ms)");
        }

        WarmSlot takeOrEvict(ShimLogic.WarmEncoderKey expectedKey, boolean warmEligible, int displayId) {
            WarmSlot taken = coordinator.takeOrEvict(WarmSlot::detachListenersLocked);
            if (taken == null) {
                return null;
            }
            long nowNs = coordinator.nowNs();
            boolean expired = ShimLogic.WarmEncoderPolicy.isExpiredNs(nowNs, taken.expiresAtNs);
            boolean screenOn = !expired && warmEligible && safeIsScreenOn(displayId);
            if (!taken.closed && ShimLogic.WarmEncoderPolicy.shouldReuseWarmSlot(
                    taken.key, expectedKey, warmEligible, screenOn, nowNs, taken.expiresAtNs)) {
                long ageMs = Math.max(0L, (nowNs - taken.parkedAtNs) / ShimLogic.WarmEncoderPolicy.NS_PER_MS);
                Log.i("warm_encoder: hit (display=" + displayId + ", " + taken.key.encW + "x"
                        + taken.key.encH + ", age=" + ageMs + "ms)");
                return taken;
            }
            String reason = expired ? "expired" : (!warmEligible ? "ineligible" : (!screenOn ? "screen_off" : "key_mismatch"));
            Log.i("warm_encoder: evict (reason=" + reason + ")");
            taken.closeResources();
            return null;
        }

        void evictAll(String reason) {
            WarmSlot old = coordinator.clear(WarmSlot::detachListenersLocked);
            if (old != null) {
                Log.i("warm_encoder: evict (reason=" + reason + ")");
                old.closeResources();
            }
        }

        void evictIfSame(WarmSlot target, String reason) {
            WarmSlot evicted = coordinator.takeIfSame(target, WarmSlot::detachListenersLocked);
            if (evicted != null) {
                Log.i("warm_encoder: evict (reason=" + reason + ")");
                evicted.closeResources();
            }
        }

        @Override
        public void close() {
            WarmSlot old = coordinator.close(WarmSlot::detachListenersLocked);
            if (old != null) {
                Log.i("warm_encoder: evict (reason=pool_closed)");
                old.closeResources();
            }
        }
    }

    private static boolean safeIsScreenOn(int displayId) {
        try {
            return BinderShim.powerManager().isScreenOn(displayId);
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static final int VD_FLAG_SUPPORTS_TOUCH = 1 << 6;
    private static final int VD_FLAG_ROTATES_WITH_CONTENT = 1 << 7;
    private static final int VD_FLAG_DESTROY_CONTENT_ON_REMOVAL = 1 << 8;
    private static final int VD_FLAG_SHOULD_SHOW_SYSTEM_DECORATIONS = 1 << 9;
    private static final int VD_FLAG_TRUSTED = 1 << 10;
    private static final int VD_FLAG_OWN_DISPLAY_GROUP = 1 << 11;
    private static final int VD_FLAG_ALWAYS_UNLOCKED = 1 << 12;
    private static final int VD_FLAG_TOUCH_FEEDBACK_DISABLED = 1 << 13;
    private static final int VD_FLAG_OWN_FOCUS = 1 << 14;
    private static final int VD_FLAG_DEVICE_DISPLAY_GROUP = 1 << 15;
    private static final int VD_FLAG_ALLOWS_CONTENT_MODE_SWITCH = 1 << 17;
    private static final int API_37_ANDROID_17 = 37;

    private final AtomicBoolean stopped = new AtomicBoolean();
    private volatile boolean audioStopped;
    private final AtomicBoolean warmDetachRequested = new AtomicBoolean();
    private final AtomicBoolean paused = new AtomicBoolean();
    private final AtomicBoolean keyframePending = new AtomicBoolean();
    private final AtomicBoolean resetRequested = new AtomicBoolean();
    private final AtomicReference<int[]> pendingResize = new AtomicReference<>();
    private final ShimLogic.WarmSlotStaging<WarmSlot> pendingWarmSlot = new ShimLogic.WarmSlotStaging<>();
    private final Object vencLock = new Object(), audioLock = new Object();
    private final ShimLogic.AudioCaptureGuard<AudioRecord> audioGuard = new ShimLogic.AudioCaptureGuard<>(audioLock);
    private long activeVenc;
    private MediaCodec activeFallbackVideoCodec;
    private volatile int overrideBitRate;
    private volatile int appliedBitRate;
    private volatile float overrideMaxFps = -1f;
    private volatile float activeConfigMaxFps = -1f;
    private volatile CameraCaptureBridge activeCamera;
    private volatile BinderShim.DisplayInfo activeDisplayInfo;
    private boolean initialOrientCaptured;
    private int initialOrientOrd;

    private boolean shouldContinueAudio() {
        return !audioStopped && audioGuard.shouldContinue(stopped.get());
    }

    private void stageWarmSlotForPark(WarmSlot candidate) {
        if (candidate == null) { return; }
        if (candidate.handler == null) {
            candidate.closeResources();
            return;
        }
        if (pendingWarmSlot.isFinalized()) {
            candidate.closeResources();
            return;
        }
        // Detach VirtualDisplay surface immediately while staged so SurfaceFlinger does zero work
        // during disconnect teardown. Abort and release cleanly if no VirtualDisplay exists or
        // setSurface(null) throws. Do NOT publish into WarmEncoderPool here; DaemonMain publishes
        // via commitPark() only after both video and audio workers are confirmed !isAlive().
        boolean hasVd = candidate.vd != null;
        boolean detachOk = false;
        if (hasVd) {
            try {
                candidate.vd.setSurface(null);
                detachOk = true;
            } catch (Throwable t) {
                Log.w("warm_encoder: abort park (setSurface(null) failed: " + t.getMessage() + ")");
            }
        } else {
            Log.w("warm_encoder: abort park (no VirtualDisplay)");
        }
        if (!ShimLogic.WarmEncoderPolicy.canParkAfterSurfaceDetach(hasVd, detachOk)) {
            candidate.closeResources();
            return;
        }
        pendingWarmSlot.stage(candidate, WarmSlot::closeResources);
    }

    WarmSlot takeAndFinalizePendingWarmSlot() {
        return pendingWarmSlot.takeAndFinalize();
    }

    private static void safeStopAndReleaseAudioRecord(AudioRecord rec) {
        if (rec == null) { return; }
        try { rec.stop(); } catch (IllegalStateException ignored) {}
        try { rec.release(); } catch (Throwable ignored) {}
    }

    void stop() {
        stopped.set(true);
        audioStopped = true;
        signalStop();
        audioGuard.stopActive(VideoAudioBridge::safeStopAndReleaseAudioRecord);
    }

    void detachForWarm() {
        audioStopped = true;
        warmDetachRequested.set(true);
        synchronized (vencLock) {
            if (activeVenc != 0) {
                NativeBridge.nativeVencDetach(activeVenc);
            } else if (activeFallbackVideoCodec != null) {
                try {
                    Bundle b = new Bundle();
                    b.putInt(MediaCodec.PARAMETER_KEY_SUSPEND, 1);
                    activeFallbackVideoCodec.setParameters(b);
                } catch (IllegalStateException ignored) {}
            }
        }
        audioGuard.stopActive(VideoAudioBridge::safeStopAndReleaseAudioRecord);
    }

    void requestReset() { resetRequested.set(true); signalStop(); }

    void setVideoBitrate(int bps) {
        if (bps <= 0) { return; }
        overrideBitRate = bps;
        synchronized (vencLock) {
            if (activeVenc != 0) {
                int rc = NativeBridge.nativeVencSetBitrate(activeVenc, bps);
                if (rc == 0) {
                    appliedBitRate = bps;
                } else {
                    Log.w("nativeVencSetBitrate(" + bps + ") failed: " + rc);
                }
            } else if (activeFallbackVideoCodec != null) {
                try {
                    Bundle b = new Bundle();
                    b.putInt(MediaCodec.PARAMETER_KEY_VIDEO_BITRATE, bps);
                    activeFallbackVideoCodec.setParameters(b);
                    appliedBitRate = bps;
                } catch (IllegalStateException e) {
                    Log.w("fallback setVideoBitrate(" + bps + ") failed: " + e.getMessage());
                }
            }
        }
    }

    void requestKeyframe() {
        synchronized (vencLock) {
            if (activeVenc != 0) {
                int rc = NativeBridge.nativeVencRequestKeyframe(activeVenc);
                if (rc != 0) { Log.w("nativeVencRequestKeyframe failed: " + rc); }
            } else if (activeFallbackVideoCodec != null) {
                try {
                    Bundle b = new Bundle();
                    b.putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0);
                    activeFallbackVideoCodec.setParameters(b);
                } catch (IllegalStateException ignored) {}
            }
        }
    }

    void setPaused(boolean pause) {
        boolean wasPaused = paused.getAndSet(pause);
        synchronized (vencLock) {
            if (activeVenc != 0) {
                NativeBridge.nativeVencSetPaused(activeVenc, pause);
            } else if (activeFallbackVideoCodec != null) {
                try {
                    if (pause) {
                        Bundle b = new Bundle();
                        b.putInt(MediaCodec.PARAMETER_KEY_SUSPEND, 1);
                        activeFallbackVideoCodec.setParameters(b);
                    } else if (wasPaused) {
                        keyframePending.set(true);
                        Bundle b = new Bundle();
                        b.putInt(MediaCodec.PARAMETER_KEY_SUSPEND, 0);
                        b.putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0);
                        activeFallbackVideoCodec.setParameters(b);
                    }
                } catch (IllegalStateException ignored) {}
            }
        }
        if (wasPaused && !pause) {
            keyframePending.set(true);
        }
    }

    void setMaxFps(float fps) {
        if (fps < 0f || Float.isNaN(fps) || Float.isInfinite(fps)) { return; }
        float normalized = fps == 0f ? 0f : fps;
        boolean changed;
        synchronized (vencLock) {
            float prevEff = overrideMaxFps >= 0f ? overrideMaxFps : activeConfigMaxFps;
            overrideMaxFps = normalized;
            changed = Float.compare(prevEff, normalized) != 0
                    && (activeVenc != 0 || activeFallbackVideoCodec != null);
        }
        if (changed) {
            requestReset();
        }
    }

    private int effectiveBitRate(VideoConfig cfg) {
        int ov = overrideBitRate;
        if (ov > 0) { return ov; }
        return cfg.bitRate > 0 ? cfg.bitRate : 8_000_000;
    }

    private float effectiveMaxFps(VideoConfig cfg) {
        float ov = overrideMaxFps;
        return ov >= 0f ? ov : cfg.maxFps;
    }

    void onCameraTorch(int mode) {
        CameraCaptureBridge cam = activeCamera;
        if (cam != null) { cam.setTorch(mode); }
        else { Log.w("Camera torch ignored: camera capture not active (mode=" + mode + ")"); }
    }

    void onCameraZoom(boolean zoomIn) {
        CameraCaptureBridge cam = activeCamera;
        if (cam != null) { cam.zoom(zoomIn); }
        else { Log.w("Camera zoom ignored: camera capture not active (zoomIn=" + zoomIn + ")"); }
    }

    private void signalStop() {
        synchronized (vencLock) {
            if (activeVenc != 0) { NativeBridge.nativeVencStop(activeVenc); }
            if (activeFallbackVideoCodec != null) {
                try { activeFallbackVideoCodec.signalEndOfInputStream(); } catch (IllegalStateException ignored) {}
            }
        }
    }

    void requestResize(int width, int height) {
        if (width <= 0 || height <= 0) { return; }
        pendingResize.set(new int[]{width, height});
        requestReset();
    }

    int[] computeInitialSize(VideoConfig cfg) {
        if (cfg.videoSource == NativeBridge.VIDEO_SOURCE_CAMERA) {
            return new int[]{0, 0};
        }
        int align = resolveVideoAlignment(cfg);
        if (cfg.displayId == BinderShim.DISPLAY_ID_NONE) {
            int[] p = parseNewDisplay(cfg.newDisplaySpec);
            int w, h;
            if (p[0] > 0 && p[1] > 0) { w = p[0]; h = p[1]; }
            else if (cfg.flexDisplay) { w = FLEX_DEFAULT_WIDTH; h = FLEX_DEFAULT_HEIGHT; }
            else {
                BinderShim.DisplayInfo main = BinderShim.displayManager().getDisplayInfo(0);
                if (main != null) {
                    w = (main.rotation & 1) != 0 ? main.height : main.width;
                    h = (main.rotation & 1) != 0 ? main.width : main.height;
                } else { w = 1920; h = 1080; }
            }
            if (!cfg.flexDisplay && cfg.cropSpec != null && !cfg.cropSpec.isEmpty()) {
                Rect crop = parseCrop(cfg.cropSpec);
                if (crop != null) { w = crop.width(); h = crop.height(); }
            }
            return constrainSize(w, h, cfg.maxSize, align);
        }
        BinderShim.DisplayInfo info = BinderShim.displayManager().getDisplayInfo(cfg.displayId);
        if (info == null) { return null; }
        int w = info.width, h = info.height;
        if (cfg.cropSpec != null && !cfg.cropSpec.isEmpty()) {
            Rect crop = parseCrop(cfg.cropSpec);
            if (crop != null) {
                boolean transposed = (info.rotation & 1) != 0;
                w = transposed ? crop.height() : crop.width();
                h = transposed ? crop.width() : crop.height();
            }
        }
        return constrainSize(w, h, cfg.maxSize, align);
    }

    void runVideo(int videoFd, VideoConfig cfg, BinderCallbacks callbacks) throws IOException {
        Looper.prepare();
        if (cfg.videoSource == NativeBridge.VIDEO_SOURCE_CAMERA) {
            runCameraVideo(videoFd, 0L, cfg);
            return;
        }
        runDisplayVideo(videoFd, 0L, cfg, callbacks, null, false, ShimLogic.DEFAULT_WARM_ENCODER_TTL_MS, () -> false);
    }

    void runVideoHyd1(long hyd1Conn, VideoConfig cfg, BinderCallbacks callbacks) throws IOException {
        runVideoHyd1(hyd1Conn, cfg, callbacks, null, false, ShimLogic.DEFAULT_WARM_ENCODER_TTL_MS, () -> false);
    }

    void runVideoHyd1(long hyd1Conn, VideoConfig cfg, BinderCallbacks callbacks,
                      WarmEncoderPool warmPool, boolean warmRequested, int warmTtlMs,
                      BooleanSupplier isShuttingDown) throws IOException {
        Looper.prepare();
        if (cfg.videoSource == NativeBridge.VIDEO_SOURCE_CAMERA) {
            if (warmPool != null) { warmPool.evictAll("camera_session"); }
            runCameraVideo(-1, hyd1Conn, cfg);
            return;
        }
        runDisplayVideo(-1, hyd1Conn, cfg, callbacks, warmPool, warmRequested, warmTtlMs,
                isShuttingDown != null ? isShuttingDown : () -> false);
    }

    private void runCameraVideo(int videoFd, long hyd1Conn, VideoConfig cfg) throws IOException {
        int effCodec = cfg.codecId == 0 ? NativeBridge.CODEC_ID_H264 : cfg.codecId;
        int effAlign = resolveVideoAlignment(cfg);
        int effMaxSize = cfg.maxSize;
        boolean sentCodecHeader = false;
        boolean firstFrameSent = false;
        int consecutiveErrors = 0;
        int[] vencStatus = new int[1];

        synchronized (vencLock) {
            activeConfigMaxFps = cfg.maxFps;
        }
        CameraCaptureBridge cam = new CameraCaptureBridge(cfg, this::requestReset);
        cam.open(effMaxSize);
        activeCamera = cam;
        try {
            while (!stopped.get() && !cam.isClosed()) {
                resetRequested.set(false);
                int effBitRate = effectiveBitRate(cfg);
                float effMaxFps = effectiveMaxFps(cfg);
                int[] size = cam.prepare(effMaxSize, effAlign);
                int w = size[0], h = size[1];

                Object[] surfaceBox = new Object[1];
                long venc = NativeBridge.nativeVencOpen(effCodec, w, h, effBitRate, effMaxFps,
                        DEFAULT_IFRAME_INTERVAL_SEC, REPEAT_PREV_FRAME_US, cfg.encoderName, cfg.codecOptions, surfaceBox);
                Surface surface = (venc != 0 && surfaceBox[0] instanceof Surface) ? (Surface) surfaceBox[0] : null;
                if (venc != 0 && surface == null) { NativeBridge.nativeVencClose(venc); venc = 0; }
                if (venc == 0) {
                    int next = handleEncoderError(firstFrameSent, cfg.downsizeOnError, consecutiveErrors, w, h);
                    if (next > 0 && cam.applyNewMaxSize(next)) {
                        Log.i("Retrying native camera encoder with -m" + next + "...");
                        effMaxSize = next;
                        continue;
                    }
                    if (next == 0) {
                        consecutiveErrors++;
                        SystemClock.sleep(50);
                        Log.i("Retrying native camera encoder after transient open failure...");
                        continue;
                    }
                }
                int loopCodecId = sentCodecHeader ? 0 : effCodec;
                if (venc != 0) {
                    int rc = 0;
                    boolean camStarted = false;
                    vencStatus[0] = 0;
                    try {
                        cam.start(surface);
                        camStarted = true;
                        boolean shouldRun;
                        synchronized (vencLock) {
                            shouldRun = !stopped.get() && !resetRequested.get() && !cam.isClosed();
                            if (shouldRun) {
                                activeConfigMaxFps = effMaxFps;
                                if (Float.compare(effMaxFps, effectiveMaxFps(cfg)) != 0) {
                                    shouldRun = false;
                                    resetRequested.set(true);
                                } else {
                                    activeVenc = venc;
                                    if (paused.get()) { NativeBridge.nativeVencSetPaused(venc, true); }
                                }
                            }
                        }
                        if (shouldRun) {
                            rc = hyd1Conn != 0L
                                    ? NativeBridge.nativeVencRunLoopHyd1(venc, hyd1Conn, loopCodecId, w, h, false, vencStatus)
                                    : NativeBridge.nativeVencRunLoop(venc, videoFd, loopCodecId, cfg.sendStreamMeta, cfg.sendFrameMeta, w, h, false, vencStatus);
                        }
                    } finally {
                        if ((vencStatus[0] & NativeBridge.VENC_STATUS_HEADER_SENT) != 0) { sentCodecHeader = true; }
                        if ((vencStatus[0] & NativeBridge.VENC_STATUS_FRAME_SENT) != 0) { firstFrameSent = true; consecutiveErrors = 0; }
                        if (camStarted) { cam.stopCapture(); }
                        synchronized (vencLock) {
                            if (activeVenc == venc) { activeVenc = 0; }
                            NativeBridge.nativeVencClose(venc);
                        }
                        if (camStarted) { cam.closeGlFilter(); }
                        surface.release();
                    }
                    if ((rc == -5 || rc == -19) && !resetRequested.get() && !stopped.get() && !cam.isClosed()) {
                        int next = handleEncoderError(firstFrameSent, cfg.downsizeOnError, consecutiveErrors, w, h);
                        if (next > 0 && cam.applyNewMaxSize(next)) {
                            Log.i("Retrying camera with -m" + next + "...");
                            effMaxSize = next;
                            continue;
                        }
                        if (next == 0) {
                            consecutiveErrors++;
                            SystemClock.sleep(50);
                            Log.i("Retrying native camera encoder after transient codec error...");
                            continue;
                        }
                    }
                    if (rc != 0 && !resetRequested.get() && !stopped.get() && !cam.isClosed()) {
                        throw new IOException("nativeVencRunLoop failed (camera): " + rc);
                    }
                } else {
                    Log.w("nativeVencOpen returned 0; using Java MediaCodec camera fallback");
                    vencStatus[0] = 0;
                    try {
                        runFallbackCameraVideo(videoFd, hyd1Conn, effCodec, !sentCodecHeader, cam, w, h, effBitRate, effMaxFps, cfg, vencStatus);
                    } finally {
                        if ((vencStatus[0] & NativeBridge.VENC_STATUS_HEADER_SENT) != 0) { sentCodecHeader = true; }
                        if ((vencStatus[0] & NativeBridge.VENC_STATUS_FRAME_SENT) != 0) { firstFrameSent = true; consecutiveErrors = 0; }
                    }
                }
                if (!resetRequested.get() || cam.isClosed()) { break; }
            }
        } finally {
            activeCamera = null;
            cam.close();
        }
    }

    private void runFallbackCameraVideo(int videoFd, long hyd1Conn, int codecId, boolean writeCodecHdr, CameraCaptureBridge cam,
                                        int w, int h, int bitRate, float maxFps, VideoConfig cfg, int[] outStatus) throws IOException {
        String mime = videoMime(codecId);
        MediaCodec codec = (cfg.encoderName != null && !cfg.encoderName.isEmpty())
                ? MediaCodec.createByCodecName(cfg.encoderName) : MediaCodec.createEncoderByType(mime);
        Surface surface = null;
        boolean started = false;
        boolean camStarted = false;
        ByteBuffer[] scratch = new ByteBuffer[1];
        try {
            MediaFormat fmt = createVideoFormat(mime, w, h, bitRate, maxFps, cfg.codecOptions);
            codec.configure(fmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
            surface = codec.createInputSurface();
            cam.start(surface);
            camStarted = true;
            codec.start();
            started = true;
            synchronized (vencLock) {
                if (stopped.get() || resetRequested.get() || cam.isClosed()) { return; }
                activeConfigMaxFps = maxFps;
                if (Float.compare(maxFps, effectiveMaxFps(cfg)) != 0) {
                    resetRequested.set(true);
                    return;
                }
                activeFallbackVideoCodec = codec;
                if (paused.get()) {
                    try {
                        Bundle b = new Bundle();
                        b.putInt(MediaCodec.PARAMETER_KEY_SUSPEND, 1);
                        codec.setParameters(b);
                    } catch (IllegalStateException ignored) {}
                }
            }
            if (hyd1Conn == 0L && cfg.sendStreamMeta) {
                if (writeCodecHdr) {
                    checkRc(NativeBridge.nativeWriteCodecHeader(videoFd, codecId), "nativeWriteCodecHeader(camera)");
                    outStatus[0] |= NativeBridge.VENC_STATUS_HEADER_SENT;
                }
                checkRc(NativeBridge.nativeWriteSessionHeader(videoFd, false, w, h), "nativeWriteSessionHeader(camera)");
            }
            if (hyd1Conn != 0L) {
                checkRc(NativeBridge.nativeHyd1WriteVideoReset(hyd1Conn, w, h, 0),
                        "nativeHyd1WriteVideoReset(camera)");
                outStatus[0] |= NativeBridge.VENC_STATUS_HEADER_SENT;
                drainFallbackEncoderHyd1(codec, hyd1Conn, scratch, outStatus, null, false);
            } else {
                drainFallbackEncoder(codec, videoFd, cfg.sendFrameMeta, scratch, outStatus);
            }
        } finally {
            if (camStarted) { cam.stopCapture(); }
            synchronized (vencLock) {
                if (activeFallbackVideoCodec == codec) { activeFallbackVideoCodec = null; }
                if (started) { try { codec.stop(); } catch (IllegalStateException ignored) {} }
                codec.release();
            }
            if (camStarted) { cam.closeGlFilter(); }
            if (surface != null) { surface.release(); }
        }
    }

    private void runDisplayVideo(int videoFd, long hyd1Conn, VideoConfig cfg, BinderCallbacks callbacks,
                                 WarmEncoderPool warmPool, boolean warmRequested, int warmTtlMs,
                                 BooleanSupplier isShuttingDown) throws IOException {
        String displayName = (cfg.vdName == null || cfg.vdName.isEmpty()) ? "scrcpy" : cfg.vdName;
        int effCodec = cfg.codecId == 0 ? NativeBridge.CODEC_ID_H264 : cfg.codecId;
        int effAlign = resolveVideoAlignment(cfg);
        int effWarmTtlMs = ShimLogic.WarmEncoderPolicy.clampWarmEncoderTtlMs(warmTtlMs);
        boolean isNew = cfg.displayId == BinderShim.DISPLAY_ID_NONE;
        if (isNew && cfg.flexDisplay && cfg.cropSpec != null && !cfg.cropSpec.isEmpty()) {
            throw new IOException("Flex display does not support cropping");
        }
        if (isNew && warmPool != null) {
            warmPool.evictAll("new_display");
        }
        int[] ndSpec = isNew ? parseNewDisplay(cfg.newDisplaySpec) : null;
        int mainDpi = cfg.flexDisplay ? FLEX_DEFAULT_DPI : 240;
        int mainW = cfg.flexDisplay ? FLEX_DEFAULT_WIDTH : 1920;
        int mainH = cfg.flexDisplay ? FLEX_DEFAULT_HEIGHT : 1080;
        if (isNew && !cfg.flexDisplay && (ndSpec[0] <= 0 || ndSpec[1] <= 0 || ndSpec[2] <= 0)) {
            BinderShim.DisplayInfo main = BinderShim.displayManager().getDisplayInfo(0);
            if (main != null) {
                mainW = (main.rotation & 1) != 0 ? main.height : main.width;
                mainH = (main.rotation & 1) != 0 ? main.width : main.height;
                if (main.dpi > 1) { mainDpi = main.dpi; }
            }
        }
        if (cfg.vdDesktopMode && Build.VERSION.SDK_INT < API_37_ANDROID_17) {
            Log.w("Virtual display desktop mode requires Android 17 (API 37+); ignored");
        }

        VirtualDisplay vd = null;
        IBinder sc = null;
        boolean sentCodecHeader = false;
        boolean firstFrameSent = false;
        boolean retainedClientResized = false;
        boolean triedWarmReuse = false;
        int retainedResizeW = 0, retainedResizeH = 0;
        int effMaxSize = cfg.maxSize;
        int consecutiveErrors = 0;
        int[] vencStatus = new int[1];
        synchronized (vencLock) {
            activeConfigMaxFps = cfg.maxFps;
        }
        int activeVdDisplayId = BinderShim.DISPLAY_ID_NONE;
        Looper mainLooper = Looper.getMainLooper();
        Handler mainHandler = mainLooper != null ? new Handler(mainLooper) : null;
        Object listener = (isNew || mainLooper == null) ? null : registerDisplayChangeListener(cfg.displayId, mainLooper);
        try {
            while (!stopped.get() && !warmDetachRequested.get()) {
                resetRequested.set(false);
                int[] req = pendingResize.getAndSet(null);
                boolean isResized = (req != null) || retainedClientResized;
                int rw = req != null ? req[0] : retainedResizeW;
                int rh = req != null ? req[1] : retainedResizeH;
                retainedClientResized = false;
                retainedResizeW = 0;
                retainedResizeH = 0;
                if (isResized && !(isNew && cfg.flexDisplay)) {
                    Log.w("Ignoring client resize request for non-flex display");
                    isResized = false;
                    rw = 0;
                    rh = 0;
                }

                DisplayPlan plan;
                BinderShim.DisplayInfo info = null;
                if (isNew) {
                    int dispW, dispH, dispDpi, dispRot;
                    if (vd != null) {
                        int vdId = vd.getDisplay().getDisplayId();
                        info = BinderShim.displayManager().getDisplayInfo(vdId);
                        dispRot = info != null ? (info.rotation & 3) : 0;
                        dispDpi = (info != null && info.dpi > 1) ? info.dpi
                                : (ndSpec[2] > 0 ? ndSpec[2] : (cfg.flexDisplay ? FLEX_DEFAULT_DPI : mainDpi));
                        if (rw > 0 && rh > 0) {
                            int reqW = ((cfg.captureOrientOrd & 1) != 0) ? rh : rw;
                            int reqH = ((cfg.captureOrientOrd & 1) != 0) ? rw : rh;
                            if (cfg.flexDisplay) {
                                int[] c = constrainSize(reqW, reqH, effMaxSize, effAlign);
                                dispW = c[0]; dispH = c[1];
                            } else {
                                dispW = alignDown(reqW, effAlign); dispH = alignDown(reqH, effAlign);
                            }
                        } else if (info != null && info.width > 0 && info.height > 0) {
                            if (cfg.flexDisplay) {
                                int[] c = constrainSize(info.width, info.height, effMaxSize, effAlign);
                                dispW = c[0]; dispH = c[1];
                            } else {
                                dispW = alignDown(info.width, effAlign); dispH = alignDown(info.height, effAlign);
                            }
                        } else {
                            int rawW = ndSpec[0] > 0 ? ndSpec[0] : mainW;
                            int rawH = ndSpec[1] > 0 ? ndSpec[1] : mainH;
                            if (cfg.flexDisplay) {
                                int[] c = constrainSize(rawW, rawH, effMaxSize, effAlign);
                                dispW = c[0]; dispH = c[1];
                            } else {
                                dispW = alignDown(rawW, effAlign); dispH = alignDown(rawH, effAlign);
                            }
                        }
                    } else {
                        dispRot = 0;
                        int rawW = rw > 0 ? rw : (ndSpec[0] > 0 ? ndSpec[0] : mainW);
                        int rawH = rh > 0 ? rh : (ndSpec[1] > 0 ? ndSpec[1] : mainH);
                        if (cfg.flexDisplay) {
                            int[] c = constrainSize(rawW, rawH, effMaxSize, effAlign);
                            dispW = c[0]; dispH = c[1];
                        } else {
                            dispW = alignDown(rawW, effAlign); dispH = alignDown(rawH, effAlign);
                        }
                        dispDpi = ndSpec[2] > 0 ? ndSpec[2]
                                : (cfg.flexDisplay ? FLEX_DEFAULT_DPI : scaleDpi(mainW, mainH, mainDpi, dispW, dispH));
                    }
                    plan = buildNewDisplayPlan(cfg, dispW, dispH, dispDpi, dispRot, effMaxSize, effAlign);
                } else {
                    info = BinderShim.displayManager().getDisplayInfo(cfg.displayId);
                    if (info == null) { throw new IOException("Display " + cfg.displayId + " not found"); }
                    activeDisplayInfo = info;
                    plan = buildDisplayPlan(cfg, info, effMaxSize, effAlign);
                }

                int effBitRate = effectiveBitRate(cfg);
                float effMaxFps = effectiveMaxFps(cfg);
                boolean warmEligible = warmPool != null && hyd1Conn != 0L
                        && ShimLogic.WarmEncoderPolicy.isEligibleForWarmEncoder(
                                warmRequested, false, isNew, plan.needsGl, cfg.displayId);
                ShimLogic.WarmEncoderKey warmKey = (!isNew && info != null)
                        ? new ShimLogic.WarmEncoderKey(
                                cfg.displayId, effCodec, plan.encW, plan.encH, effBitRate,
                                Math.round(effMaxFps * 1000.0f), cfg.encoderName, cfg.codecOptions,
                                info.width, info.height, info.rotation)
                        : null;

                WarmSlot reused = null;
                if (warmPool != null) {
                    if (!triedWarmReuse && !isResized && warmEligible && warmKey != null) {
                        triedWarmReuse = true;
                        reused = warmPool.takeOrEvict(warmKey, true, cfg.displayId);
                    } else if (!warmEligible) {
                        warmPool.evictAll("ineligible");
                    }
                }

                long venc;
                Surface encoderSurface;
                boolean usingReusedNative = reused != null && reused.vencHandle != 0L;
                boolean usingReusedFallback = reused != null && reused.fallbackCodec != null;
                if (usingReusedNative) {
                    venc = reused.vencHandle;
                    encoderSurface = reused.encoderSurface;
                    vd = reused.vd;
                    sc = reused.sc;
                } else if (usingReusedFallback) {
                    venc = 0L;
                    encoderSurface = reused.encoderSurface;
                    vd = reused.vd;
                    sc = reused.sc;
                } else {
                    Object[] surfaceBox = new Object[1];
                    venc = NativeBridge.nativeVencOpen(effCodec, plan.encW, plan.encH, effBitRate, effMaxFps,
                            DEFAULT_IFRAME_INTERVAL_SEC, REPEAT_PREV_FRAME_US, cfg.encoderName, cfg.codecOptions, surfaceBox);
                    encoderSurface = (venc != 0 && surfaceBox[0] instanceof Surface) ? (Surface) surfaceBox[0] : null;
                    if (venc != 0 && encoderSurface == null) { NativeBridge.nativeVencClose(venc); venc = 0; }
                    if (venc == 0) {
                        if (!firstFrameSent && cfg.downsizeOnError) {
                            int nextMax = chooseMaxSizeFallback(plan.encW, plan.encH);
                            if (nextMax > 0) {
                                Log.i("Retrying native encoder with -m" + nextMax + "...");
                                effMaxSize = nextMax;
                                retainedClientResized = isResized;
                                retainedResizeW = rw;
                                retainedResizeH = rh;
                                continue;
                            }
                        } else if (firstFrameSent && consecutiveErrors < MAX_CONSECUTIVE_ERRORS) {
                            consecutiveErrors++;
                            retainedClientResized = isResized;
                            retainedResizeW = rw;
                            retainedResizeH = rh;
                            SystemClock.sleep(50);
                            Log.i("Retrying native encoder after transient open failure...");
                            continue;
                        }
                    }
                }
                int loopCodecId = sentCodecHeader ? 0 : effCodec;
                if (venc != 0) {
                    int rc = 0;
                    GlSurfaceFilter glFilter = null;
                    boolean parked = false;
                    boolean reusedBitRateFailed = false;
                    vencStatus[0] = 0;
                    try {
                        if (!usingReusedNative) {
                            Surface captureSurface = encoderSurface;
                            if (plan.needsGl) {
                                glFilter = new GlSurfaceFilter(encoderSurface, plan.inputW, plan.inputH,
                                        plan.encW, plan.encH, plan.userMat, null);
                                captureSurface = glFilter.getInputSurface();
                            }
                            DisplayAtt att = attachSurface(displayName, plan.inputW, plan.inputH, plan.dpi,
                                    cfg.displayId, isNew, info, captureSurface, vd, sc, cfg);
                            vd = att.vd;
                            sc = att.sc;
                            if (isNew && vd != null) {
                                activeVdDisplayId = vd.getDisplay().getDisplayId();
                                BinderShim.DisplayInfo vdInfo = BinderShim.displayManager().getDisplayInfo(activeVdDisplayId);
                                if (vdInfo != null) { activeDisplayInfo = vdInfo; }
                                if (mainLooper != null && listener == null) {
                                    listener = registerDisplayChangeListener(activeVdDisplayId, mainLooper);
                                }
                            }
                        } else {
                            final long reusedVenc = venc;
                            boolean bitRateOk = ShimLogic.WarmEncoderPolicy.ensureWarmBitRate(
                                    reused.appliedBitRate, effBitRate,
                                    bps -> {
                                        int brc = NativeBridge.nativeVencSetBitrate(reusedVenc, bps);
                                        if (brc != 0) {
                                            Log.w("warm_encoder: failed to restore bitrate " + bps + " (rc=" + brc + ")");
                                            return false;
                                        }
                                        return true;
                                    });
                            if (!bitRateOk) {
                                Log.w("warm_encoder: evict (reason=bitrate_restore_failed)");
                                reusedBitRateFailed = true;
                            } else {
                                // Unpause encoder input and latch a sync frame BEFORE reattaching
                                // VirtualDisplay so SurfaceFlinger's first frame is never dropped
                                // by drop-input-frames=1 or encoded as a discarded P-frame.
                                NativeBridge.nativeVencSetPaused(venc, false);
                                NativeBridge.nativeVencRequestKeyframe(venc);
                                if (vd != null && encoderSurface != null) {
                                    vd.setSurface(encoderSurface);
                                }
                            }
                        }
                        if (!reusedBitRateFailed) {
                            notifyTarget(callbacks, cfg.displayId, isNew, vd, info, plan);
                            boolean shouldRun;
                            synchronized (vencLock) {
                                shouldRun = !stopped.get() && !resetRequested.get() && !warmDetachRequested.get();
                                if (shouldRun) {
                                    activeConfigMaxFps = effMaxFps;
                                    if (Float.compare(effMaxFps, effectiveMaxFps(cfg)) != 0) {
                                        shouldRun = false;
                                        resetRequested.set(true);
                                    } else {
                                        activeVenc = venc;
                                        appliedBitRate = effBitRate;
                                        if (paused.get()) { NativeBridge.nativeVencSetPaused(venc, true); }
                                    }
                                }
                            }
                            if (shouldRun) {
                                rc = hyd1Conn != 0L
                                        ? NativeBridge.nativeVencRunLoopHyd1(venc, hyd1Conn, loopCodecId, plan.encW, plan.encH, isResized, vencStatus)
                                        : NativeBridge.nativeVencRunLoop(venc, videoFd, loopCodecId, cfg.sendStreamMeta, cfg.sendFrameMeta,
                                                plan.encW, plan.encH, isResized, vencStatus);
                            }
                            boolean detachedCleanly = (vencStatus[0] & NativeBridge.VENC_STATUS_DETACHED) != 0;
                            boolean encoderErrored = (rc != 0);
                            if (warmPool != null && warmKey != null && vd != null
                                    && ShimLogic.WarmEncoderPolicy.shouldParkWarmSlot(
                                            warmEligible, detachedCleanly, encoderErrored, resetRequested.get(),
                                            isShuttingDown.getAsBoolean() || stopped.get(),
                                            safeIsScreenOn(cfg.displayId))) {
                                int parkedBitRate;
                                synchronized (vencLock) {
                                    if (activeVenc == venc) { activeVenc = 0; }
                                    parkedBitRate = appliedBitRate > 0 ? appliedBitRate : effBitRate;
                                    appliedBitRate = 0;
                                }
                                WarmSlot toPark = new WarmSlot(
                                        warmKey, venc, encoderSurface, vd, sc, null, null,
                                        parkedBitRate, warmPool.nowNs(), effWarmTtlMs, mainHandler);
                                vd = null;
                                sc = null;
                                encoderSurface = null;
                                venc = 0L;
                                parked = true;
                                stageWarmSlotForPark(toPark);
                            }
                        }
                    } finally {
                        if ((vencStatus[0] & NativeBridge.VENC_STATUS_HEADER_SENT) != 0) { sentCodecHeader = true; }
                        if ((vencStatus[0] & NativeBridge.VENC_STATUS_FRAME_SENT) != 0) { firstFrameSent = true; consecutiveErrors = 0; }
                        if (!parked) {
                            if (glFilter != null) {
                                if (isNew) {
                                    if (vd != null) { vd.setSurface(null); }
                                } else {
                                    if (vd != null) { vd.release(); vd = null; }
                                    if (sc != null) { BinderShim.SurfaceControl.destroyDisplay(sc); sc = null; }
                                }
                            }
                            synchronized (vencLock) {
                                if (activeVenc == venc && venc != 0L) {
                                    activeVenc = 0;
                                    appliedBitRate = 0;
                                }
                                if (venc != 0L) { NativeBridge.nativeVencClose(venc); }
                            }
                            if (glFilter != null) { glFilter.close(); }
                            if (encoderSurface != null) { encoderSurface.release(); }
                            if (usingReusedNative) {
                                if (vd != null) { vd.release(); vd = null; }
                                if (sc != null) { BinderShim.SurfaceControl.destroyDisplay(sc); sc = null; }
                            }
                        }
                    }
                    if (reusedBitRateFailed && !resetRequested.get() && !stopped.get() && !warmDetachRequested.get()) {
                        Log.w("warm_encoder: falling back to cold open after bitrate restore failure");
                        continue;
                    }
                    boolean frameSentThisAttempt = (vencStatus[0] & NativeBridge.VENC_STATUS_FRAME_SENT) != 0;
                    if (rc != 0 && ShimLogic.WarmEncoderPolicy.shouldRecoverReattachToColdOpen(
                            usingReusedNative, frameSentThisAttempt,
                            resetRequested.get(), stopped.get(), warmDetachRequested.get())) {
                        Log.w("warm_encoder: reattach failed (rc=" + rc + "); falling back to cold open");
                        continue;
                    }
                    if ((rc == -5 || rc == -19) && !resetRequested.get() && !stopped.get() && !warmDetachRequested.get()) {
                        int next = handleEncoderError(firstFrameSent, cfg.downsizeOnError, consecutiveErrors, plan.encW, plan.encH);
                        if (next > 0) {
                            Log.i("Retrying with -m" + next + "...");
                            effMaxSize = next;
                            retainedClientResized = isResized;
                            retainedResizeW = rw;
                            retainedResizeH = rh;
                            continue;
                        }
                        if (next == 0) {
                            consecutiveErrors++;
                            retainedClientResized = isResized;
                            retainedResizeW = rw;
                            retainedResizeH = rh;
                            SystemClock.sleep(50);
                            Log.i("Retrying native encoder after transient codec error...");
                            continue;
                        }
                    }
                    if (rc != 0 && !resetRequested.get() && !stopped.get() && !warmDetachRequested.get()) {
                        throw new IOException("nativeVencRunLoop failed: " + rc);
                    }
                } else {
                    if (!usingReusedFallback) {
                        Log.w("nativeVencOpen returned 0; using Java MediaCodec + direct Blood writev fallback");
                    }
                    vencStatus[0] = 0;
                    boolean fallbackErrored = false;
                    FallbackResult fbRes = null;
                    try {
                        fbRes = runFallbackVideo(videoFd, hyd1Conn, effCodec, !sentCodecHeader, displayName, plan, cfg,
                                info, isNew, effBitRate, effMaxFps, isResized, vd, sc, callbacks, vencStatus,
                                usingReusedFallback ? reused : null, warmEligible, warmPool, warmKey,
                                effWarmTtlMs, mainHandler, isShuttingDown);
                    } catch (IOException | RuntimeException e) {
                        fallbackErrored = true;
                        boolean frameSentThisAttempt = (vencStatus[0] & NativeBridge.VENC_STATUS_FRAME_SENT) != 0;
                        if (ShimLogic.WarmEncoderPolicy.shouldRecoverReattachToColdOpen(
                                usingReusedFallback, frameSentThisAttempt,
                                resetRequested.get(), stopped.get(), warmDetachRequested.get())) {
                            Log.w("warm_encoder: fallback reattach failed (" + e.getMessage() + "); falling back to cold open");
                            vd = null;
                            sc = null;
                            continue;
                        }
                        throw e;
                    } finally {
                        if ((vencStatus[0] & NativeBridge.VENC_STATUS_HEADER_SENT) != 0) { sentCodecHeader = true; }
                        if ((vencStatus[0] & NativeBridge.VENC_STATUS_FRAME_SENT) != 0) { firstFrameSent = true; consecutiveErrors = 0; }
                    }
                    if (usingReusedFallback) {
                        vd = null;
                        sc = null;
                    } else if (fbRes != null && !fallbackErrored) {
                        vd = fbRes.vd;
                        sc = fbRes.sc;
                    }
                    if (isNew && vd != null) {
                        activeVdDisplayId = vd.getDisplay().getDisplayId();
                        BinderShim.DisplayInfo vdInfo = BinderShim.displayManager().getDisplayInfo(activeVdDisplayId);
                        if (vdInfo != null) { activeDisplayInfo = vdInfo; }
                        if (mainLooper != null && listener == null) {
                            listener = registerDisplayChangeListener(activeVdDisplayId, mainLooper);
                        }
                    }
                }
                if (!resetRequested.get() || warmDetachRequested.get()) { break; }
            }
        } finally {
            if (listener != null) { BinderShim.displayManager().unregisterDisplayListener(listener); }
            if (vd != null) { vd.release(); }
            if (sc != null) { BinderShim.SurfaceControl.destroyDisplay(sc); }
        }
    }

    private Object registerDisplayChangeListener(int displayId, Looper looper) {
        return BinderShim.displayManager().registerDisplayListener(displayId, () -> {
            if (stopped.get()) { return; }
            BinderShim.DisplayInfo cur = BinderShim.displayManager().getDisplayInfo(displayId);
            BinderShim.DisplayInfo prev = activeDisplayInfo;
            if (cur != null && prev != null && prev.width > 0 && prev.height > 0
                    && (cur.width != prev.width || cur.height != prev.height || cur.rotation != prev.rotation)) {
                requestReset();
            }
        }, new Handler(looper));
    }

    private static final class DisplayPlan {
        final int inputW, inputH, targetW, targetH, encW, encH, dpi;
        final boolean needsGl;
        final float[] userMat;
        final float[] touchMat;
        DisplayPlan(int inputW, int inputH, int targetW, int targetH, int encW, int encH,
                    int dpi, boolean needsGl, float[] userMat, float[] touchMat) {
            this.inputW = inputW; this.inputH = inputH;
            this.targetW = targetW; this.targetH = targetH;
            this.encW = encW; this.encH = encH;
            this.dpi = dpi; this.needsGl = needsGl;
            this.userMat = userMat; this.touchMat = touchMat;
        }
    }

    private static float[] orthoRotateMat4(int ccwTurns) {
        switch (ccwTurns & 3) {
            case 1: return new float[]{0f, 1f, 0f, 0f, -1f, 0f, 0f, 0f, 0f, 0f, 1f, 0f, 1f, 0f, 0f, 1f};
            case 2: return new float[]{-1f, 0f, 0f, 0f, 0f, -1f, 0f, 0f, 0f, 0f, 1f, 0f, 1f, 1f, 0f, 1f};
            case 3: return new float[]{0f, -1f, 0f, 0f, 1f, 0f, 0f, 0f, 0f, 0f, 1f, 0f, 0f, 1f, 0f, 1f};
            default: return new float[]{1f, 0f, 0f, 0f, 0f, 1f, 0f, 0f, 0f, 0f, 1f, 0f, 0f, 0f, 0f, 1f};
        }
    }

    private static float[] multiplyMat4(float[] a, float[] b) {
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

    private DisplayPlan buildDisplayPlan(VideoConfig cfg, BinderShim.DisplayInfo info, int maxSize, int align) throws IOException {
        int dispRot = info.rotation & 3;
        boolean locked;
        int orientOrd;
        if (cfg.captureOrientInitial) {
            if (!initialOrientCaptured) {
                initialOrientOrd = (4 - dispRot) & 3;
                initialOrientCaptured = true;
            }
            locked = true;
            orientOrd = initialOrientOrd;
        } else {
            locked = cfg.captureOrientLocked;
            orientOrd = (cfg.captureOrientOrd >= 0 && cfg.captureOrientOrd <= 7) ? cfg.captureOrientOrd : 0;
        }
        int cRot = orientOrd & 3;
        boolean cFlip = (orientOrd & 4) != 0;
        // VideoFilter applies reverse display rotation first, then hflip, then capture rotation.
        // Because hflip * R_cw(d) = R_cw(-d) * hflip, fold display rotation into CW turns before nativeComputeAffineMatrix.
        int effCw = locked ? (cFlip ? ((4 - dispRot + cRot) & 3) : ((dispRot + cRot) & 3)) : cRot;
        int matOrientOrd = (cFlip ? 4 : 0) | effCw;

        int inW = info.width, inH = info.height;
        int cropX = 0, cropY = 0, cropW = 0, cropH = 0;
        int curW = inW, curH = inH;
        boolean hasCrop = cfg.cropSpec != null && !cfg.cropSpec.isEmpty();
        if (hasCrop) {
            Rect crop = parseAndValidateCrop(cfg.cropSpec, inW, inH, (dispRot & 1) != 0);
            cropX = crop.left; cropY = crop.top; cropW = crop.width(); cropH = crop.height();
            curW = cropW; curH = cropH;
        }
        if ((effCw & 1) != 0) {
            int tmp = curW; curW = curH; curH = tmp;
        }
        int[] enc = constrainSize(curW, curH, maxSize, align);
        int dpi = info.dpi > 1 ? info.dpi : 240;
        boolean needsGl = hasCrop || cfg.angleDeg != 0f || matOrientOrd != 0;
        if (!needsGl) {
            return new DisplayPlan(enc[0], enc[1], enc[0], enc[1], enc[0], enc[1], dpi, false, null, null);
        }
        float[] mat = new float[16];
        int rc = NativeBridge.nativeComputeAffineMatrix(inW, inH, matOrientOrd, false, cfg.angleDeg,
                cropX, cropY, cropW, cropH, mat);
        if (rc != 0) {
            throw new IOException("nativeComputeAffineMatrix failed: " + rc);
        }
        return new DisplayPlan(inW, inH, inW, inH, enc[0], enc[1], dpi, true, mat, mat);
    }

    private DisplayPlan buildNewDisplayPlan(VideoConfig cfg, int logicalW, int logicalH, int dpi,
                                            int dispRot, int maxSize, int align) throws IOException {
        boolean locked = cfg.captureOrientLocked || cfg.captureOrientInitial;
        int orientOrd = (cfg.captureOrientOrd >= 0 && cfg.captureOrientOrd <= 7) ? cfg.captureOrientOrd : 0;
        int cRot = orientOrd & 3;
        boolean cFlip = (orientOrd & 4) != 0;
        // Match upstream NewDisplayCapture: filter/crop operate in logical display space; touch uses eventTransform.
        int eventEffCw = locked ? (cFlip ? ((4 - dispRot + cRot) & 3) : ((dispRot + cRot) & 3)) : cRot;
        int eventOrientOrd = (cFlip ? 4 : 0) | eventEffCw;

        int cropX = 0, cropY = 0, cropW = 0, cropH = 0;
        int curW = logicalW, curH = logicalH;
        boolean hasCrop = cfg.cropSpec != null && !cfg.cropSpec.isEmpty();
        if (hasCrop) {
            Rect crop = parseAndValidateCrop(cfg.cropSpec, logicalW, logicalH, (dispRot & 1) != 0);
            cropX = crop.left; cropY = crop.top; cropW = crop.width(); cropH = crop.height();
            curW = cropW; curH = cropH;
        }
        if ((eventEffCw & 1) != 0) {
            int tmp = curW; curW = curH; curH = tmp;
        }
        int[] enc = constrainSize(curW, curH, maxSize, align);

        float[] eventMat = null;
        if (hasCrop || cfg.angleDeg != 0f || eventOrientOrd != 0) {
            eventMat = new float[16];
            int rc = NativeBridge.nativeComputeAffineMatrix(logicalW, logicalH, eventOrientOrd, false, cfg.angleDeg,
                    cropX, cropY, cropW, cropH, eventMat);
            if (rc != 0) {
                throw new IOException("nativeComputeAffineMatrix failed (new display): " + rc);
            }
        }

        // VirtualDisplay buffers stay in physical orientation (rotation 0).
        // Compose displayRotationMatrix on the left for GL sampling only, leaving eventMat in logical display coords.
        int physW = (dispRot & 1) != 0 ? logicalH : logicalW;
        int physH = (dispRot & 1) != 0 ? logicalW : logicalH;
        float[] glMat;
        if (dispRot != 0) {
            float[] dispRotMat = orthoRotateMat4((4 - dispRot) & 3);
            glMat = eventMat != null ? multiplyMat4(dispRotMat, eventMat) : dispRotMat;
        } else {
            glMat = eventMat;
        }
        boolean needsGl = glMat != null || enc[0] != physW || enc[1] != physH;
        if (needsGl && glMat == null) {
            glMat = orthoRotateMat4(0);
        }
        return new DisplayPlan(physW, physH, logicalW, logicalH, enc[0], enc[1], dpi, needsGl, glMat, eventMat);
    }

    /**
     * Returns {@code > 0} for a downsized {@code maxSize} retry, {@code 0} for a same-size transient retry,
     * or {@code -1} when the caller must fail immediately.
     */
    private static int handleEncoderError(boolean firstFrameSent, boolean downsizeOnError,
                                          int consecutiveErrors, int w, int h) {
        if (!firstFrameSent) {
            if (!downsizeOnError) { return -1; }
            int nextMax = chooseMaxSizeFallback(w, h);
            return nextMax > 0 ? nextMax : -1;
        }
        return consecutiveErrors < MAX_CONSECUTIVE_ERRORS ? 0 : -1;
    }

    private static int chooseMaxSizeFallback(int w, int h) {
        int cur = Math.max(w, h);
        for (int candidate : MAX_SIZE_FALLBACK) {
            if (candidate < cur) { return candidate; }
        }
        return 0;
    }

    private static MediaFormat createVideoFormat(String mime, int w, int h, int bitRate, float maxFps, String codecOptions) {
        MediaFormat fmt = MediaFormat.createVideoFormat(mime, w, h);
        fmt.setInteger(MediaFormat.KEY_BIT_RATE, bitRate);
        fmt.setInteger(MediaFormat.KEY_FRAME_RATE, 60);
        fmt.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
        fmt.setInteger(MediaFormat.KEY_COLOR_RANGE, MediaFormat.COLOR_RANGE_LIMITED);
        fmt.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, DEFAULT_IFRAME_INTERVAL_SEC);
        fmt.setLong(MediaFormat.KEY_REPEAT_PREVIOUS_FRAME_AFTER, REPEAT_PREV_FRAME_US);
        fmt.setInteger(MediaFormat.KEY_PRIORITY, 0);
        fmt.setInteger(MediaFormat.KEY_LATENCY, 1);
        if (maxFps > 0f) { fmt.setFloat("max-fps-to-encoder", maxFps); }
        applyCodecOptions(fmt, codecOptions);
        return fmt;
    }

    private void drainFallbackEncoder(MediaCodec codec, int videoFd, boolean sendFrameMeta, ByteBuffer[] scratch,
                                      int[] outStatus) throws IOException {
        MediaCodec.BufferInfo bi = new MediaCodec.BufferInfo();
        while (!stopped.get() && !resetRequested.get()) {
            int idx = codec.dequeueOutputBuffer(bi, 10_000L);
            if (idx < 0) { continue; }
            try {
                ByteBuffer buf = bi.size > 0 ? codec.getOutputBuffer(idx) : null;
                if (buf != null) {
                    boolean isCfg = (bi.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0;
                    boolean isKey = (bi.flags & MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0;
                    writeMediaBuffer(videoFd, buf, bi.offset, bi.size, bi.presentationTimeUs, isCfg, isKey, sendFrameMeta, scratch, 262144);
                    if (!isCfg && outStatus != null) {
                        outStatus[0] |= NativeBridge.VENC_STATUS_FRAME_SENT;
                    }
                }
                if ((bi.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) { break; }
            } finally { codec.releaseOutputBuffer(idx, false); }
        }
    }

    private void drainFallbackEncoderHyd1(MediaCodec codec, long hyd1Conn, ByteBuffer[] scratch,
                                          int[] outStatus, byte[][] csdRef, boolean waitForKeyframe) throws IOException {
        MediaCodec.BufferInfo bi = new MediaCodec.BufferInfo();
        boolean waitingKey = waitForKeyframe;
        int syncRetries = 0;
        long keyframeDeadlineMs = waitForKeyframe
                ? (SystemClock.elapsedRealtime() + ShimLogic.WarmEncoderPolicy.REATTACH_KEYFRAME_TIMEOUT_MS) : 0L;
        while (!stopped.get() && !resetRequested.get() && !warmDetachRequested.get()) {
            if (waitingKey && keyframeDeadlineMs > 0L && SystemClock.elapsedRealtime() >= keyframeDeadlineMs) {
                throw new IOException("warm fallback encoder timed out waiting for sync frame");
            }
            if (keyframePending.getAndSet(false)) {
                try {
                    Bundle b = new Bundle();
                    b.putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0);
                    codec.setParameters(b);
                } catch (IllegalStateException ignored) {}
            }
            int idx = codec.dequeueOutputBuffer(bi, 5_000L);
            if (idx < 0) { continue; }
            try {
                boolean isCfg = (bi.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0;
                boolean isKey = (bi.flags & MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0;
                boolean isEos = (bi.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0;
                if (bi.size > 0 && (!paused.get() || isCfg)) {
                    boolean shouldEmit = false;
                    if (waitingKey && !isCfg) {
                        if (!isKey) {
                            if (syncRetries < WARM_REATTACH_SYNC_RETRIES) {
                                syncRetries++;
                                try {
                                    Bundle b = new Bundle();
                                    b.putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0);
                                    codec.setParameters(b);
                                } catch (IllegalStateException ignored) {}
                            }
                        } else {
                            shouldEmit = true;
                        }
                    } else if (!(isEos && ShimLogic.WarmEncoderPolicy.isUnexpectedEarlyReattachEos(
                            waitingKey, stopped.get(), resetRequested.get(), warmDetachRequested.get()))) {
                        shouldEmit = true;
                    }
                    if (shouldEmit) {
                        ByteBuffer buf = codec.getOutputBuffer(idx);
                        if (buf != null) {
                            if (isCfg && csdRef != null) {
                                ByteBuffer dup = buf.duplicate();
                                dup.position(bi.offset).limit(bi.offset + bi.size);
                                byte[] copy = new byte[bi.size];
                                dup.get(copy);
                                csdRef[0] = copy;
                            }
                            if (waitingKey && !isCfg && isKey) {
                                waitingKey = false;
                            }
                            int hflags = (isCfg ? ShimLogic.HYD1_FLAG_CONFIG : 0)
                                    | (isKey ? ShimLogic.HYD1_FLAG_KEY_FRAME : 0);
                            long encDoneUs = NativeBridge.nativeHyd1MonoUs();
                            long ptsUs = Math.max(0L, bi.presentationTimeUs);
                            long captureUs = (ptsUs > 0L && ptsUs <= encDoneUs) ? ptsUs : encDoneUs;
                            writeMediaBufferHyd1Video(hyd1Conn, hflags, ptsUs, captureUs, encDoneUs,
                                    buf, bi.offset, bi.size, scratch, 262144);
                            if (!isCfg && outStatus != null) {
                                outStatus[0] |= NativeBridge.VENC_STATUS_FRAME_SENT;
                            }
                        }
                    }
                }
                if (isEos) {
                    if (ShimLogic.WarmEncoderPolicy.isUnexpectedEarlyReattachEos(
                            waitingKey, stopped.get(), resetRequested.get(), warmDetachRequested.get())) {
                        throw new IOException("warm fallback encoder hit unexpected early EOS before first keyframe");
                    }
                    break;
                }
            } finally { codec.releaseOutputBuffer(idx, false); }
        }
        if (warmDetachRequested.get() && !stopped.get() && !resetRequested.get() && outStatus != null) {
            outStatus[0] |= NativeBridge.VENC_STATUS_DETACHED;
        }
    }

    private static final class FallbackResult {
        final VirtualDisplay vd;
        final IBinder sc;
        FallbackResult(VirtualDisplay vd, IBinder sc) { this.vd = vd; this.sc = sc; }
    }

    private FallbackResult runFallbackVideo(int videoFd, long hyd1Conn, int codecId, boolean writeCodecHdr, String displayName,
                                            DisplayPlan plan, VideoConfig cfg, BinderShim.DisplayInfo info,
                                            boolean isNew, int bitRate, float maxFps, boolean isResized,
                                            VirtualDisplay prevVd, IBinder prevSc, BinderCallbacks callbacks,
                                            int[] outStatus, WarmSlot reused, boolean warmEligible,
                                            WarmEncoderPool warmPool, ShimLogic.WarmEncoderKey warmKey,
                                            int effWarmTtlMs, Handler mainHandler, BooleanSupplier isShuttingDown) throws IOException {
        boolean isReattach = reused != null && reused.fallbackCodec != null;
        String mime = videoMime(codecId);
        MediaCodec codec = isReattach ? reused.fallbackCodec
                : ((cfg.encoderName != null && !cfg.encoderName.isEmpty())
                        ? MediaCodec.createByCodecName(cfg.encoderName) : MediaCodec.createEncoderByType(mime));
        Surface encoderSurface = isReattach ? reused.encoderSurface : null;
        GlSurfaceFilter glFilter = null;
        VirtualDisplay curVd = isReattach ? reused.vd : prevVd;
        IBinder curSc = isReattach ? reused.sc : prevSc;
        boolean started = isReattach;
        boolean parked = false;
        boolean errored = false;
        byte[][] csdRef = new byte[][]{ isReattach ? reused.fallbackCsd : null };
        ByteBuffer[] scratch = new ByteBuffer[1];
        try {
            if (!isReattach) {
                MediaFormat fmt = createVideoFormat(mime, plan.encW, plan.encH, bitRate, maxFps, cfg.codecOptions);
                codec.configure(fmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
                encoderSurface = codec.createInputSurface();
                Surface captureSurface = encoderSurface;
                if (plan.needsGl) {
                    glFilter = new GlSurfaceFilter(encoderSurface, plan.inputW, plan.inputH,
                            plan.encW, plan.encH, plan.userMat, null);
                    captureSurface = glFilter.getInputSurface();
                }
                DisplayAtt att = attachSurface(displayName, plan.inputW, plan.inputH, plan.dpi,
                        cfg.displayId, isNew, info, captureSurface, prevVd, prevSc, cfg);
                curVd = att.vd;
                curSc = att.sc;
                codec.start();
                started = true;
            }
            if (isReattach && hyd1Conn != 0L) {
                MediaCodec.BufferInfo dbi = new MediaCodec.BufferInfo();
                for (int i = 0; i < WARM_REATTACH_DRAIN_LIMIT; i++) {
                    int didx = codec.dequeueOutputBuffer(dbi, 0L);
                    if (didx == MediaCodec.INFO_TRY_AGAIN_LATER) { break; }
                    if (didx < 0) { continue; }
                    boolean sawEos = (dbi.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0;
                    try {
                        if (dbi.size > 0 && (dbi.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0) {
                            ByteBuffer dbuf = codec.getOutputBuffer(didx);
                            if (dbuf != null) {
                                ByteBuffer dup = dbuf.duplicate();
                                dup.position(dbi.offset).limit(dbi.offset + dbi.size);
                                byte[] copy = new byte[dbi.size];
                                dup.get(copy);
                                csdRef[0] = copy;
                            }
                        }
                    } finally {
                        codec.releaseOutputBuffer(didx, false);
                    }
                    if (sawEos) { throw new IOException("warm fallback encoder hit EOS"); }
                }
            }
            if (isReattach) {
                boolean bitRateOk = ShimLogic.WarmEncoderPolicy.ensureWarmBitRate(
                        reused.appliedBitRate, bitRate,
                        bps -> {
                            try {
                                Bundle b = new Bundle();
                                b.putInt(MediaCodec.PARAMETER_KEY_VIDEO_BITRATE, bps);
                                codec.setParameters(b);
                                return true;
                            } catch (RuntimeException ex) {
                                Log.w("warm_encoder: fallback failed to restore bitrate " + bps + ": " + ex.getMessage());
                                return false;
                            }
                        });
                if (!bitRateOk) {
                    throw new IOException("warm fallback encoder failed to restore bitrate to " + bitRate);
                }
            }
            notifyTarget(callbacks, cfg.displayId, isNew, curVd, info, plan);
            synchronized (vencLock) {
                if (stopped.get() || resetRequested.get() || warmDetachRequested.get()) {
                    return new FallbackResult(curVd, curSc);
                }
                activeConfigMaxFps = maxFps;
                if (Float.compare(maxFps, effectiveMaxFps(cfg)) != 0) {
                    resetRequested.set(true);
                    return new FallbackResult(curVd, curSc);
                }
                activeFallbackVideoCodec = codec;
                appliedBitRate = bitRate;
                if (!isReattach && paused.get()) {
                    try {
                        Bundle b = new Bundle();
                        b.putInt(MediaCodec.PARAMETER_KEY_SUSPEND, 1);
                        codec.setParameters(b);
                    } catch (IllegalStateException ignored) {}
                }
            }
            if (hyd1Conn == 0L && cfg.sendStreamMeta) {
                if (writeCodecHdr) {
                    checkRc(NativeBridge.nativeWriteCodecHeader(videoFd, codecId), "nativeWriteCodecHeader(video)");
                    outStatus[0] |= NativeBridge.VENC_STATUS_HEADER_SENT;
                }
                checkRc(NativeBridge.nativeWriteSessionHeader(videoFd, isResized, plan.encW, plan.encH), "nativeWriteSessionHeader");
            }
            if (hyd1Conn != 0L) {
                checkRc(NativeBridge.nativeHyd1WriteVideoReset(hyd1Conn, plan.encW, plan.encH, isResized ? 1 : 0),
                        "nativeHyd1WriteVideoReset");
                outStatus[0] |= NativeBridge.VENC_STATUS_HEADER_SENT;
                if (isReattach) {
                    if (csdRef[0] != null && csdRef[0].length > 0) {
                        long nowUs = NativeBridge.nativeHyd1MonoUs();
                        ByteBuffer csdBuf = ByteBuffer.wrap(csdRef[0]);
                        writeMediaBufferHyd1Video(hyd1Conn, ShimLogic.HYD1_FLAG_CONFIG, 0L, nowUs, nowUs,
                                csdBuf, 0, csdRef[0].length, scratch, 4096);
                    }
                    Bundle b = new Bundle();
                    b.putInt(MediaCodec.PARAMETER_KEY_SUSPEND, 0);
                    b.putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0);
                    codec.setParameters(b);
                    if (curVd != null && encoderSurface != null) {
                        curVd.setSurface(encoderSurface);
                    }
                }
                drainFallbackEncoderHyd1(codec, hyd1Conn, scratch, outStatus, csdRef, isReattach);
            } else {
                drainFallbackEncoder(codec, videoFd, cfg.sendFrameMeta, scratch, outStatus);
            }
            boolean detachedCleanly = (outStatus[0] & NativeBridge.VENC_STATUS_DETACHED) != 0;
            if (warmPool != null && warmKey != null && curVd != null
                    && ShimLogic.WarmEncoderPolicy.shouldParkWarmSlot(
                            warmEligible, detachedCleanly, errored, resetRequested.get(),
                            isShuttingDown.getAsBoolean() || stopped.get(),
                            safeIsScreenOn(cfg.displayId))) {
                int parkedBitRate;
                synchronized (vencLock) {
                    if (activeFallbackVideoCodec == codec) { activeFallbackVideoCodec = null; }
                    parkedBitRate = appliedBitRate > 0 ? appliedBitRate : bitRate;
                    appliedBitRate = 0;
                }
                WarmSlot toPark = new WarmSlot(
                        warmKey, 0L, encoderSurface, curVd, curSc, codec, csdRef[0],
                        parkedBitRate, warmPool.nowNs(), effWarmTtlMs, mainHandler);
                parked = true;
                curVd = null;
                curSc = null;
                encoderSurface = null;
                stageWarmSlotForPark(toPark);
            }
            return new FallbackResult(curVd, curSc);
        } catch (IOException | RuntimeException e) {
            errored = true;
            throw e;
        } finally {
            if (!parked) {
                if (glFilter != null) {
                    if (curVd != null && isNew) {
                        curVd.setSurface(null);
                    } else {
                        if (curVd != null) { curVd.release(); curVd = null; }
                        if (curSc != null) { BinderShim.SurfaceControl.destroyDisplay(curSc); curSc = null; }
                    }
                }
                synchronized (vencLock) {
                    if (activeFallbackVideoCodec == codec) {
                        activeFallbackVideoCodec = null;
                        appliedBitRate = 0;
                    }
                    if (started) { try { codec.stop(); } catch (IllegalStateException ignored) {} }
                    try { codec.release(); } catch (Throwable ignored) {}
                }
                if (glFilter != null) { glFilter.close(); }
                if (encoderSurface != null) { encoderSurface.release(); }
                if (isReattach) {
                    if (curVd != null) { try { curVd.release(); } catch (Throwable ignored) {} }
                    if (curSc != null) { try { BinderShim.SurfaceControl.destroyDisplay(curSc); } catch (Throwable ignored) {} }
                }
            }
        }
    }

    private static void writeMediaBufferHyd1Video(long hyd1Conn, int flags, long ptsUs, long captureUs, long encodeDoneUs,
                                                  ByteBuffer buf, int off, int len, ByteBuffer[] scratch, int minScratch) throws IOException {
        int rc;
        if (buf.isDirect()) {
            rc = NativeBridge.nativeHyd1WriteVideoPacketDirect(hyd1Conn, flags, ptsUs, captureUs, encodeDoneUs, buf, off, len);
        } else {
            if (scratch[0] == null || scratch[0].capacity() < len) {
                scratch[0] = ByteBuffer.allocateDirect(Math.max(len, minScratch));
            }
            scratch[0].clear();
            buf.position(off).limit(off + len);
            scratch[0].put(buf).flip();
            rc = NativeBridge.nativeHyd1WriteVideoPacketDirect(hyd1Conn, flags, ptsUs, captureUs, encodeDoneUs, scratch[0], 0, len);
        }
        checkRc(rc, "nativeHyd1WriteVideoPacketDirect");
    }

    private static void writeMediaBufferHyd1Audio(long hyd1Conn, int flags, long ptsUs, long captureUs,
                                                  ByteBuffer buf, int off, int len, ByteBuffer[] scratch, int minScratch) throws IOException {
        int rc;
        if (buf.isDirect()) {
            rc = NativeBridge.nativeHyd1WriteAudioPacketDirect(hyd1Conn, flags, ptsUs, captureUs, buf, off, len);
        } else {
            if (scratch[0] == null || scratch[0].capacity() < len) {
                scratch[0] = ByteBuffer.allocateDirect(Math.max(len, minScratch));
            }
            scratch[0].clear();
            buf.position(off).limit(off + len);
            scratch[0].put(buf).flip();
            rc = NativeBridge.nativeHyd1WriteAudioPacketDirect(hyd1Conn, flags, ptsUs, captureUs, scratch[0], 0, len);
        }
        checkRc(rc, "nativeHyd1WriteAudioPacketDirect");
    }

    private static void writeMediaBuffer(int fd, ByteBuffer buf, int off, int len, long pts,
                                         boolean cfg, boolean key, boolean meta, ByteBuffer[] scratch, int minScratch) throws IOException {
        int rc;
        if (buf.isDirect()) {
            rc = NativeBridge.nativeWritePacketDirect(fd, buf, off, len, pts, cfg, key, meta);
        } else {
            if (scratch[0] == null || scratch[0].capacity() < len) {
                scratch[0] = ByteBuffer.allocateDirect(Math.max(len, minScratch));
            }
            scratch[0].clear();
            buf.position(off).limit(off + len);
            scratch[0].put(buf).flip();
            rc = NativeBridge.nativeWritePacketDirect(fd, scratch[0], 0, len, pts, cfg, key, meta);
        }
        checkRc(rc, "nativeWritePacketDirect");
    }

    private static final class DisplayAtt {
        final VirtualDisplay vd; final IBinder sc;
        DisplayAtt(VirtualDisplay vd, IBinder sc) { this.vd = vd; this.sc = sc; }
    }

    private static DisplayAtt attachSurface(String name, int w, int h, int dpi, int displayId, boolean isNew,
                                            BinderShim.DisplayInfo info, Surface surface, VirtualDisplay prevVd,
                                            IBinder prevSc, VideoConfig cfg) throws IOException {
        if (prevVd != null && isNew) { prevVd.resize(w, h, dpi); prevVd.setSurface(surface); return new DisplayAtt(prevVd, null); }
        if (prevVd != null) { prevVd.release(); }
        if (prevSc != null) { BinderShim.SurfaceControl.destroyDisplay(prevSc); }
        if (isNew) {
            int flags = android.hardware.display.DisplayManager.VIRTUAL_DISPLAY_FLAG_PUBLIC
                    | android.hardware.display.DisplayManager.VIRTUAL_DISPLAY_FLAG_PRESENTATION
                    | VD_FLAG_SUPPORTS_TOUCH
                    | VD_FLAG_ROTATES_WITH_CONTENT;
            if (Build.VERSION.SDK_INT >= API_37_ANDROID_17 && cfg.vdDesktopMode) {
                flags |= VD_FLAG_ALLOWS_CONTENT_MODE_SWITCH;
            } else {
                flags |= android.hardware.display.DisplayManager.VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY;
                if (cfg.vdSystemDecorations) {
                    flags |= VD_FLAG_SHOULD_SHOW_SYSTEM_DECORATIONS;
                }
            }
            if (cfg.vdDestroyContent) {
                flags |= VD_FLAG_DESTROY_CONTENT_ON_REMOVAL;
            }
            if (Build.VERSION.SDK_INT >= 33) {
                flags |= VD_FLAG_TRUSTED | VD_FLAG_OWN_DISPLAY_GROUP
                        | VD_FLAG_ALWAYS_UNLOCKED | VD_FLAG_TOUCH_FEEDBACK_DISABLED;
                if (Build.VERSION.SDK_INT >= 34) {
                    flags |= VD_FLAG_OWN_FOCUS | VD_FLAG_DEVICE_DISPLAY_GROUP;
                }
            }
            try {
                VirtualDisplay vd = BinderShim.displayManager().createNewVirtualDisplay(name, w, h, dpi, surface, flags);
                int vdId = vd.getDisplay().getDisplayId();
                Log.i("New display: " + w + "x" + h + "/" + dpi + " (id=" + vdId + ")");
                if (cfg.displayImePolicy >= 0) {
                    BinderShim.windowManager().setDisplayImePolicy(vdId, cfg.displayImePolicy);
                }
                return new DisplayAtt(vd, null);
            } catch (Exception e) {
                throw new IOException("createNewVirtualDisplay failed", e);
            }
        }
        try {
            return new DisplayAtt(BinderShim.displayManager().createVirtualDisplay(name, w, h, displayId, surface), null);
        } catch (Exception dmErr) {
            try {
                boolean secure = Build.VERSION.SDK_INT < 30 || (Build.VERSION.SDK_INT == 30 && !"S".equals(Build.VERSION.CODENAME));
                IBinder tok = BinderShim.SurfaceControl.createDisplay(name, secure);
                BinderShim.SurfaceControl.setDisplaySurface(tok, surface,
                        new Rect(0, 0, info != null ? info.width : w, info != null ? info.height : h),
                        new Rect(0, 0, w, h), info != null ? info.layerStack : 0);
                return new DisplayAtt(null, tok);
            } catch (Exception scErr) {
                Log.e("DisplayManager.createVirtualDisplay failed", dmErr);
                throw new IOException("SurfaceControl display fallback failed", scErr);
            }
        }
    }

    private static void notifyTarget(BinderCallbacks cb, int displayId, boolean isNew, VirtualDisplay vd,
                                     BinderShim.DisplayInfo info, DisplayPlan plan) {
        if (cb == null) { return; }
        int targetId = (vd != null && (isNew || displayId != 0)) ? vd.getDisplay().getDisplayId() : displayId;
        boolean phys = !isNew && (vd == null || displayId == 0) && info != null && info.width > 0 && info.height > 0;
        cb.setTargetDisplay(targetId, phys ? info.width : plan.targetW, phys ? info.height : plan.targetH,
                plan.encW, plan.encH, plan.touchMat);
    }

    void runAudio(int audioFd, int codecId, int bitRate, boolean sendStreamMeta, boolean sendFrameMeta,
                  String encoderName, String codecOptions, String audioSource, boolean audioDup) throws IOException {
        runAudioImpl(audioFd, 0L, codecId, bitRate, sendStreamMeta, sendFrameMeta, encoderName, codecOptions, audioSource, audioDup);
    }

    private static void sendHyd1AudioError(long hyd1Conn, String reason) {
        if (hyd1Conn != 0L) {
            NativeBridge.nativeHyd1WriteError(hyd1Conn, ShimLogic.HYD1_STREAM_AUDIO,
                    ShimLogic.HYD1_ERR_ENCODER_FAILED, reason);
        }
    }

    void runAudioHyd1(long hyd1Conn, int codecId, int bitRate,
                      String encoderName, String codecOptions, String audioSource, boolean audioDup) throws IOException {
        try {
            runAudioImpl(-1, hyd1Conn, codecId, bitRate, false, false, encoderName, codecOptions, audioSource, audioDup);
        } catch (Throwable t) {
            if (shouldContinueAudio()) {
                String reason = (t.getMessage() != null && !t.getMessage().isEmpty())
                        ? t.getMessage() : t.getClass().getSimpleName();
                sendHyd1AudioError(hyd1Conn, reason);
            }
            if (t instanceof IOException) { throw (IOException) t; }
            if (t instanceof RuntimeException) { throw (RuntimeException) t; }
            if (t instanceof Error) { throw (Error) t; }
            throw new IOException("audio stream failed", t);
        }
    }

    private void runAudioImpl(int audioFd, long hyd1Conn, int codecId, int bitRate, boolean sendStreamMeta, boolean sendFrameMeta,
                              String encoderName, String codecOptions, String audioSource, boolean audioDup) throws IOException {
        if (!shouldContinueAudio()) {
            return;
        }
        if (Build.VERSION.SDK_INT < 30) {
            String reason = "Audio disabled: requires Android 11+";
            Log.w(reason);
            if (hyd1Conn != 0L) { sendHyd1AudioError(hyd1Conn, reason); }
            else { NativeBridge.nativeWriteCodecHeader(audioFd, NativeBridge.CODEC_ID_DISABLED); }
            return;
        }
        if (audioDup && Build.VERSION.SDK_INT < 33) {
            String reason = "Audio disabled: audio duplication requires Android 13+";
            Log.w(reason);
            if (hyd1Conn != 0L) { sendHyd1AudioError(hyd1Conn, reason); }
            else { NativeBridge.nativeWriteCodecHeader(audioFd, NativeBridge.CODEC_ID_DISABLED); }
            return;
        }
        int effCodec = codecId == 0 ? NativeBridge.CODEC_ID_OPUS : codecId;
        String srcName = (audioSource == null || audioSource.isEmpty()) ? "output" : audioSource;
        AudioSession session = openAudioRecorder(srcName, audioDup);
        if (session == null) {
            String reason = "Audio disabled: capture unavailable for '" + srcName + "'";
            Log.w(reason);
            if (hyd1Conn != 0L && shouldContinueAudio()) { sendHyd1AudioError(hyd1Conn, reason); }
            else if (hyd1Conn == 0L) { NativeBridge.nativeWriteCodecHeader(audioFd, NativeBridge.CODEC_ID_DISABLED); }
            return;
        }
        if (!audioGuard.register(session.record, VideoAudioBridge::safeStopAndReleaseAudioRecord)) {
            session.unregisterPolicy();
            return;
        }
        try {
            if (effCodec == NativeBridge.CODEC_ID_RAW) { runAudioRaw(audioFd, hyd1Conn, session.record, sendStreamMeta, sendFrameMeta); }
            else { runAudioEncoded(audioFd, hyd1Conn, session.record, effCodec, bitRate > 0 ? bitRate : 128_000, sendStreamMeta, sendFrameMeta, encoderName, codecOptions); }
        } finally {
            audioGuard.releaseIfActive(session.record, VideoAudioBridge::safeStopAndReleaseAudioRecord);
            session.unregisterPolicy();
        }
    }

    private void runAudioRaw(int audioFd, long hyd1Conn, AudioRecord rec, boolean sendStreamMeta, boolean sendFrameMeta) throws IOException {
        if (hyd1Conn == 0L && sendStreamMeta) { checkRc(NativeBridge.nativeWriteCodecHeader(audioFd, NativeBridge.CODEC_ID_RAW), "nativeWriteCodecHeader(audio)"); }
        ByteBuffer direct = ByteBuffer.allocateDirect(MAX_AUDIO_READ);
        AudioTimestamp ts = new AudioTimestamp();
        long prevNano = -1L, prevPts = 0L, nextPts = 0L;
        while (shouldContinueAudio()) {
            direct.clear();
            int n;
            try {
                n = rec.read(direct, MAX_AUDIO_READ);
            } catch (RuntimeException e) {
                if (!shouldContinueAudio()) { return; }
                throw e;
            }
            if (!shouldContinueAudio()) { return; }
            if (n < 0) { throw new IOException("AudioRecord.read failed: " + n); }
            if (n == 0) { continue; }
            long pts = computeAudioPts(rec, ts, prevNano, prevPts, nextPts);
            prevNano = ts.nanoTime; prevPts = pts;
            nextPts = pts + (n * 1_000_000L) / (CHANNELS * BYTES_PER_SAMPLE * SAMPLE_RATE);
            if (!shouldContinueAudio()) { return; }
            if (hyd1Conn != 0L) {
                if (!paused.get()) {
                    long capUs = NativeBridge.nativeHyd1MonoUs();
                    checkRc(NativeBridge.nativeHyd1WriteAudioPacketDirect(hyd1Conn, 0, pts, capUs, direct, 0, n),
                            "nativeHyd1WriteAudioPacketDirect(audio-raw)");
                }
            } else {
                checkRc(NativeBridge.nativeWritePacketDirect(audioFd, direct, 0, n, pts, false, false, sendFrameMeta),
                        "nativeWritePacketDirect(audio-raw)");
            }
        }
    }

    private void runAudioEncoded(int audioFd, long hyd1Conn, AudioRecord rec, int codecId, int bitRate,
                                 boolean sendStreamMeta, boolean sendFrameMeta, String encoderName, String codecOptions) throws IOException {
        String mime = codecId == NativeBridge.CODEC_ID_AAC ? MediaFormat.MIMETYPE_AUDIO_AAC
                : codecId == NativeBridge.CODEC_ID_FLAC ? MediaFormat.MIMETYPE_AUDIO_FLAC : MediaFormat.MIMETYPE_AUDIO_OPUS;
        MediaCodec codec = (encoderName != null && !encoderName.isEmpty()) ? MediaCodec.createByCodecName(encoderName) : MediaCodec.createEncoderByType(mime);
        boolean started = false;
        ByteBuffer[] scratch = new ByteBuffer[1];
        try {
            MediaFormat fmt = MediaFormat.createAudioFormat(mime, SAMPLE_RATE, CHANNELS);
            fmt.setInteger(MediaFormat.KEY_BIT_RATE, bitRate);
            applyCodecOptions(fmt, codecOptions);
            String cname = codec.getCanonicalName();
            boolean recreatePts = "c2.android.opus.encoder".equals(cname) || "c2.android.flac.encoder".equals(cname);
            codec.configure(fmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
            codec.start();
            started = true;
            if (hyd1Conn == 0L && sendStreamMeta) { checkRc(NativeBridge.nativeWriteCodecHeader(audioFd, codecId), "nativeWriteCodecHeader(audio)"); }
            MediaCodec.BufferInfo bi = new MediaCodec.BufferInfo();
            AudioTimestamp ts = new AudioTimestamp();
            long prevNano = -1L, prevInPts = 0L, nextInPts = 0L, prevOutPts = 0L;
            while (shouldContinueAudio()) {
                int inIdx = codec.dequeueInputBuffer(5_000L);
                if (!shouldContinueAudio()) { return; }
                if (inIdx >= 0) {
                    ByteBuffer in = codec.getInputBuffer(inIdx);
                    if (in != null) {
                        in.clear();
                        int n;
                        try {
                            n = rec.read(in, Math.min(MAX_AUDIO_READ, in.capacity()));
                        } catch (RuntimeException e) {
                            if (!shouldContinueAudio()) { return; }
                            throw e;
                        }
                        if (!shouldContinueAudio()) { return; }
                        if (n < 0) { throw new IOException("AudioRecord.read failed: " + n); }
                        long pts = n > 0 ? computeAudioPts(rec, ts, prevNano, prevInPts, nextInPts) : 0;
                        if (n > 0) {
                            prevNano = ts.nanoTime; prevInPts = pts;
                            nextInPts = pts + (n * 1_000_000L) / (CHANNELS * BYTES_PER_SAMPLE * SAMPLE_RATE);
                        }
                        if (!shouldContinueAudio()) { return; }
                        codec.queueInputBuffer(inIdx, 0, n, pts, 0);
                    }
                }
                int outIdx;
                while (shouldContinueAudio() && (outIdx = codec.dequeueOutputBuffer(bi, 0)) >= 0) {
                    try {
                        ByteBuffer out = bi.size > 0 ? codec.getOutputBuffer(outIdx) : null;
                        if (out != null && shouldContinueAudio()) {
                            boolean isCfg = (bi.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0;
                            long pts = bi.presentationTimeUs;
                            if (recreatePts && !isCfg) {
                                if (prevOutPts != 0) { pts = (System.nanoTime() / 1000L) - (bi.presentationTimeUs - prevOutPts); }
                                prevOutPts = bi.presentationTimeUs;
                            }
                            if (hyd1Conn != 0L) {
                                if (!paused.get() || isCfg) {
                                    int hflags = isCfg ? ShimLogic.HYD1_FLAG_CONFIG : 0;
                                    long capUs = NativeBridge.nativeHyd1MonoUs();
                                    writeMediaBufferHyd1Audio(hyd1Conn, hflags, Math.max(0L, pts), capUs,
                                            out, bi.offset, bi.size, scratch, 16384);
                                }
                            } else {
                                writeMediaBuffer(audioFd, out, bi.offset, bi.size, pts, isCfg, false, sendFrameMeta, scratch, 16384);
                            }
                        }
                    } finally { codec.releaseOutputBuffer(outIdx, false); }
                }
            }
        } finally {
            if (started) { try { codec.stop(); } catch (IllegalStateException ignored) {} }
            codec.release();
        }
    }

    private static long computeAudioPts(AudioRecord rec, AudioTimestamp ts, long prevNano, long prevPts, long nextPts) {
        long pts = (rec.getTimestamp(ts, AudioTimestamp.TIMEBASE_MONOTONIC) == AudioRecord.SUCCESS && ts.nanoTime != prevNano)
                ? (ts.nanoTime / 1000L) : (nextPts != 0 ? nextPts : (System.nanoTime() / 1000L));
        long minStep = (1_000_000L + SAMPLE_RATE - 1) / SAMPLE_RATE;
        return (prevPts != 0 && pts < prevPts + minStep) ? (prevPts + minStep) : pts;
    }

    private static void unregisterAudioPolicy(Class<?> policyClass, Object policy) {
        if (policy == null || policyClass == null) { return; }
        try {
            Method m = AudioManager.class.getDeclaredMethod("unregisterAudioPolicyAsyncStatic", policyClass);
            m.setAccessible(true); m.invoke(null, policy);
        } catch (ReflectiveOperationException e) { Log.w("Could not unregister AudioPolicy", e); }
    }

    private static final class AudioSession {
        final AudioRecord record; final Class<?> policyClass; final Object policy;
        AudioSession(AudioRecord r, Class<?> pc, Object p) { record = r; policyClass = pc; policy = p; }
        void releaseRecord() { record.release(); }
        void unregisterPolicy() { unregisterAudioPolicy(policyClass, policy); }
    }

    private static AudioSession openAudioRecorder(String sourceName, boolean audioDup) {
        if ("playback".equals(sourceName) || audioDup) {
            return Build.VERSION.SDK_INT >= 33 ? openPlaybackAudio(audioDup) : null;
        }
        int src = directAudioSource(sourceName);
        if (Build.VERSION.SDK_INT == 30) {
            BinderShim.activityManager().startActivity(new Intent(Intent.ACTION_MAIN).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                    .addCategory(Intent.CATEGORY_LAUNCHER).setComponent(new ComponentName(FakeContext.PACKAGE_NAME, "com.android.shell.HeapDumpActivity")), null);
        }
        try {
            AudioRecord rec;
            try {
                AudioFormat fmt = new AudioFormat.Builder().setEncoding(AUDIO_ENCODING).setSampleRate(SAMPLE_RATE).setChannelMask(CHANNEL_CONFIG).build();
                AudioRecord.Builder b = new AudioRecord.Builder().setAudioSource(src).setAudioFormat(fmt);
                if (Build.VERSION.SDK_INT >= 31) { b.setContext(FakeContext.get()); }
                int minBuf = AudioRecord.getMinBufferSize(SAMPLE_RATE, CHANNEL_CONFIG, AUDIO_ENCODING);
                if (minBuf > 0) { b.setBufferSizeInBytes(minBuf * 8); }
                rec = b.build();
            } catch (NullPointerException npe) {
                rec = Workarounds.createAudioRecord(src, SAMPLE_RATE, CHANNEL_CONFIG, CHANNELS,
                        AudioFormat.CHANNEL_IN_LEFT | AudioFormat.CHANNEL_IN_RIGHT, AUDIO_ENCODING);
            }
            if (Build.VERSION.SDK_INT == 30) { SystemClock.sleep(100); }
            rec.startRecording();
            return new AudioSession(rec, null, null);
        } catch (Throwable t) {
            Log.w("AudioRecord open failed for " + sourceName + ": " + t.getMessage());
            return null;
        } finally {
            if (Build.VERSION.SDK_INT == 30) { BinderShim.activityManager().forceStopPackage(FakeContext.PACKAGE_NAME); }
        }
    }

    private static AudioSession openPlaybackAudio(boolean keepPlayingOnDevice) {
        try {
            Class<?> ruleCls = Class.forName("android.media.audiopolicy.AudioMixingRule");
            Class<?> rbCls = Class.forName("android.media.audiopolicy.AudioMixingRule$Builder");
            Object rb = rbCls.getConstructor().newInstance();
            rbCls.getMethod("setTargetMixRole", int.class).invoke(rb, ruleCls.getField("MIX_ROLE_PLAYERS").getInt(null));
            List<Integer> usages = new ArrayList<>(Arrays.asList(AudioAttributes.USAGE_MEDIA, AudioAttributes.USAGE_GAME,
                    AudioAttributes.USAGE_ALARM, AudioAttributes.USAGE_NOTIFICATION, AudioAttributes.USAGE_NOTIFICATION_RINGTONE,
                    AudioAttributes.USAGE_NOTIFICATION_EVENT, AudioAttributes.USAGE_ASSISTANCE_ACCESSIBILITY,
                    AudioAttributes.USAGE_ASSISTANCE_NAVIGATION_GUIDANCE, AudioAttributes.USAGE_ASSISTANCE_SONIFICATION,
                    AudioAttributes.USAGE_ASSISTANT, AudioAttributes.USAGE_UNKNOWN, AudioAttributes.USAGE_VOICE_COMMUNICATION_SIGNALLING));
            if (Build.VERSION.SDK_INT >= 34) {
                usages.add(AudioAttributes.USAGE_VOICE_COMMUNICATION);
                rbCls.getMethod("voiceCommunicationCaptureAllowed", boolean.class).invoke(rb, true);
            }
            int match = ruleCls.getField("RULE_MATCH_ATTRIBUTE_USAGE").getInt(null);
            Method addRule = rbCls.getMethod("addMixRule", int.class, Object.class);
            for (int u : usages) { addRule.invoke(rb, match, new AudioAttributes.Builder().setUsage(u).build()); }
            Object rule = rbCls.getMethod("build").invoke(rb);
            Class<?> mixCls = Class.forName("android.media.audiopolicy.AudioMix");
            Class<?> mbCls = Class.forName("android.media.audiopolicy.AudioMix$Builder");
            Object mb = mbCls.getConstructor(ruleCls).newInstance(rule);
            mbCls.getMethod("setFormat", AudioFormat.class).invoke(mb, new AudioFormat.Builder()
                    .setEncoding(AUDIO_ENCODING).setSampleRate(SAMPLE_RATE).setChannelMask(CHANNEL_CONFIG).build());
            String routeFlagName = keepPlayingOnDevice ? "ROUTE_FLAG_LOOP_BACK_RENDER" : "ROUTE_FLAG_LOOP_BACK";
            mbCls.getMethod("setRouteFlags", int.class).invoke(mb, mixCls.getField(routeFlagName).getInt(null));
            Object mix = mbCls.getMethod("build").invoke(mb);
            Class<?> polCls = Class.forName("android.media.audiopolicy.AudioPolicy");
            Class<?> pbCls = Class.forName("android.media.audiopolicy.AudioPolicy$Builder");
            Object pb = pbCls.getConstructor(Context.class).newInstance(FakeContext.get());
            pbCls.getMethod("addMix", mixCls).invoke(pb, mix);
            Object policy = pbCls.getMethod("build").invoke(pb);
            Method reg = AudioManager.class.getDeclaredMethod("registerAudioPolicyStatic", polCls);
            reg.setAccessible(true);
            int rc = (int) reg.invoke(null, policy);
            if (rc != 0) { throw new IllegalStateException("registerAudioPolicyStatic returned " + rc); }
            AudioRecord rec = null;
            try {
                rec = (AudioRecord) polCls.getMethod("createAudioRecordSink", mixCls).invoke(policy, mix);
                rec.startRecording();
                return new AudioSession(rec, polCls, policy);
            } catch (Throwable inner) {
                if (rec != null) { rec.release(); }
                unregisterAudioPolicy(polCls, policy);
                throw inner;
            }
        } catch (Throwable t) { Log.w("Playback audio capture unavailable: " + t.getMessage()); return null; }
    }

    private static int directAudioSource(String name) {
        switch (name) {
            case "mic": return MediaRecorder.AudioSource.MIC;
            case "mic-unprocessed": return MediaRecorder.AudioSource.UNPROCESSED;
            case "mic-camcorder": return MediaRecorder.AudioSource.CAMCORDER;
            case "mic-voice-recognition": return MediaRecorder.AudioSource.VOICE_RECOGNITION;
            case "mic-voice-communication": return MediaRecorder.AudioSource.VOICE_COMMUNICATION;
            case "voice-call": return MediaRecorder.AudioSource.VOICE_CALL;
            case "voice-call-uplink": return MediaRecorder.AudioSource.VOICE_UPLINK;
            case "voice-call-downlink": return MediaRecorder.AudioSource.VOICE_DOWNLINK;
            case "voice-performance": return MediaRecorder.AudioSource.VOICE_PERFORMANCE;
            default: return MediaRecorder.AudioSource.REMOTE_SUBMIX;
        }
    }

    private static String videoMime(int id) {
        switch (id) {
            case NativeBridge.CODEC_ID_H265: return MediaFormat.MIMETYPE_VIDEO_HEVC;
            case NativeBridge.CODEC_ID_AV1: return MediaFormat.MIMETYPE_VIDEO_AV1;
            case NativeBridge.CODEC_ID_VP8: return MediaFormat.MIMETYPE_VIDEO_VP8;
            case NativeBridge.CODEC_ID_VP9: return MediaFormat.MIMETYPE_VIDEO_VP9;
            default: return MediaFormat.MIMETYPE_VIDEO_AVC;
        }
    }

    private static MediaCodecInfo[] getCodecInfosCached(boolean includeAll) {
        MediaCodecInfo[] snap = includeAll ? cachedAllCodecs : cachedRegularCodecs;
        if (snap != null) {
            return snap;
        }
        synchronized (CODEC_LIST_LOCK) {
            snap = includeAll ? cachedAllCodecs : cachedRegularCodecs;
            if (snap != null) {
                return snap;
            }
            MediaCodecInfo[] fetched = new MediaCodecList(
                    includeAll ? MediaCodecList.ALL_CODECS : MediaCodecList.REGULAR_CODECS).getCodecInfos();
            if (fetched != null && fetched.length > 0) {
                if (includeAll) {
                    cachedAllCodecs = fetched;
                } else {
                    cachedRegularCodecs = fetched;
                }
            }
            return fetched;
        }
    }

    static int resolveVideoAlignment(VideoConfig cfg) {
        int effCodec = cfg.codecId == 0 ? NativeBridge.CODEC_ID_H264 : cfg.codecId;
        String mime = videoMime(effCodec);
        boolean wasCached = cfg.ignoreVideoEncoderConstraints
                || CODEC_ALIGNMENT_REGISTRY.getCachedCodecAlignment(mime, cfg.encoderName) != null;
        int effAlign = CODEC_ALIGNMENT_REGISTRY.resolve(
                mime, cfg.encoderName, cfg.minSizeAlignment, cfg.ignoreVideoEncoderConstraints,
                () -> queryCodecAlignment(mime, cfg.encoderName));
        if (!wasCached) {
            if (CODEC_ALIGNMENT_REGISTRY.getCachedCodecAlignment(mime, cfg.encoderName) != null) {
                Log.d("Video codec size alignment cached for " + mime + ": effective=" + effAlign + "px");
            } else {
                Log.d("Video codec alignment lookup failed; using uncached fallback=" + effAlign + "px");
            }
        }
        return effAlign;
    }

    private static Integer queryCodecAlignment(String mime, String encoderName) {
        try {
            boolean hasExplicit = encoderName != null && !encoderName.isEmpty();
            MediaCodecInfo[] infos = getCodecInfosCached(hasExplicit);
            if (infos == null || infos.length == 0) {
                return null;
            }
            for (MediaCodecInfo info : infos) {
                if (!info.isEncoder()) { continue; }
                if (hasExplicit) {
                    if (!encoderName.equals(info.getName())) { continue; }
                } else {
                    boolean supportsMime = false;
                    for (String type : info.getSupportedTypes()) {
                        if (mime.equalsIgnoreCase(type)) { supportsMime = true; break; }
                    }
                    if (!supportsMime) { continue; }
                }
                MediaCodecInfo.CodecCapabilities cc = info.getCapabilitiesForType(mime);
                MediaCodecInfo.VideoCapabilities vc = cc != null ? cc.getVideoCapabilities() : null;
                if (vc != null) {
                    int a = Math.max(vc.getWidthAlignment(), vc.getHeightAlignment());
                    if (a > 0) { return a; }
                }
                break;
            }
            return ShimLogic.DEFAULT_CODEC_ALIGNMENT_FALLBACK;
        } catch (Throwable t) {
            Log.d("Could not query video encoder alignment for " + mime + ": " + t.getMessage());
            return null;
        }
    }

    static int alignDown(int value, int alignment) {
        int a = Math.max(1, alignment);
        int floor = Math.max(2, a);
        int aligned = (a & (a - 1)) == 0 ? (value & ~(a - 1)) : ((value / a) * a);
        return Math.max(floor, aligned);
    }

    private static int[] constrainSize(int w, int h, int maxSize, int alignment) {
        int outW = w, outH = h;
        if (maxSize > 0 && Math.max(outW, outH) > maxSize) {
            if (outW >= outH) { outH = (int) ((long) outH * maxSize / outW); outW = maxSize; }
            else { outW = (int) ((long) outW * maxSize / outH); outH = maxSize; }
        }
        return new int[]{alignDown(outW, alignment), alignDown(outH, alignment)};
    }

    private static int scaleDpi(int baseW, int baseH, int baseDpi, int w, int h) {
        int den = Math.max(baseW, baseH);
        int num = Math.max(w, h);
        return den > 0 ? Math.max(1, baseDpi * num / den) : baseDpi;
    }

    private static Rect parseCrop(String crop) {
        String[] p = crop.split(":");
        if (p.length != 4) { return null; }
        try {
            int w = Integer.parseInt(p[0]), h = Integer.parseInt(p[1]), x = Integer.parseInt(p[2]), y = Integer.parseInt(p[3]);
            if (w <= 0 || h <= 0 || x < 0 || y < 0) { return null; }
            if ((long) x + w > Integer.MAX_VALUE || (long) y + h > Integer.MAX_VALUE) { return null; }
            return new Rect(x, y, x + w, y + h);
        } catch (NumberFormatException e) { return null; }
    }

    static Rect parseAndValidateCrop(String cropSpec, int logicalW, int logicalH, boolean transposed) throws IOException {
        Rect raw = parseCrop(cropSpec);
        if (raw == null) { throw new IOException("Invalid crop specification: " + cropSpec); }
        Rect r = transposed ? new Rect(raw.top, raw.left, raw.bottom, raw.right) : raw;
        if (r.left < 0 || r.top < 0 || r.width() <= 0 || r.height() <= 0
                || r.right > logicalW || r.bottom > logicalH) {
            throw new IOException("Crop " + cropSpec + " (" + r.left + "," + r.top + "-" + r.right + "," + r.bottom
                    + ") exceeds input area " + logicalW + "x" + logicalH);
        }
        return r;
    }

    private static int[] parseNewDisplay(String spec) {
        if (spec == null || spec.isEmpty()) { return new int[]{0, 0, 0}; }
        String[] p = spec.split("/");
        int w = 0, h = 0, dpi = 0;
        try {
            if (!p[0].isEmpty()) { String[] wh = p[0].split("x"); if (wh.length == 2) { w = Integer.parseInt(wh[0]); h = Integer.parseInt(wh[1]); } }
            if (p.length >= 2 && !p[1].isEmpty()) { dpi = Integer.parseInt(p[1]); }
        } catch (NumberFormatException ignored) {}
        return new int[]{w, h, dpi};
    }

    private static void applyCodecOptions(MediaFormat fmt, String raw) {
        if (raw == null || raw.isEmpty()) { return; }
        for (String entry : raw.split("(?<!\\\\),")) {
            int eq = entry.indexOf('=');
            if (eq <= 0) { continue; }
            String kt = entry.substring(0, eq), val = entry.substring(eq + 1).replace("\\,", ",").replace("\\\\", "\\");
            int col = kt.indexOf(':');
            String key = col >= 0 ? kt.substring(0, col) : kt, type = col >= 0 ? kt.substring(col + 1) : "int";
            try {
                if ("long".equals(type)) { fmt.setLong(key, Long.parseLong(val)); }
                else if ("float".equals(type)) { fmt.setFloat(key, Float.parseFloat(val)); }
                else if ("string".equals(type)) { fmt.setString(key, val); }
                else { fmt.setInteger(key, Integer.parseInt(val)); }
            } catch (NumberFormatException e) { Log.w("Ignoring invalid codec option " + entry); }
        }
    }

    private static void checkRc(int rc, String label) throws IOException {
        if (rc != 0) { throw new IOException(label + " failed with code " + rc); }
    }
}
