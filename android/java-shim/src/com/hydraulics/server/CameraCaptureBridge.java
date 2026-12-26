// SPDX-License-Identifier: Apache-2.0
package com.hydraulics.server;

import android.annotation.SuppressLint;
import android.annotation.TargetApi;
import android.graphics.Rect;
import android.hardware.camera2.*;
import android.hardware.camera2.params.*;
import android.media.MediaCodec;
import android.os.*;
import android.util.Range;
import android.view.Surface;
import java.io.IOException;
import java.util.*;
import java.util.concurrent.*;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Camera2 video capture bridge supporting explicit ID/facing/size/aspect-ratio selection,
 * high-speed sessions, optional {@link GlSurfaceFilter} transforms, torch, and zoom.
 */
final class CameraCaptureBridge implements AutoCloseable {

    // Vertical flip overrides SurfaceTexture's matrix, which adds an erroneous rotation on cameras.
    private static final float[] VFLIP_MATRIX = {
            1, 0, 0, 0,
            0, -1, 0, 0,
            0, 0, 1, 0,
            0, 1, 0, 1,
    };
    private static final float ZOOM_FACTOR = 1.0f + 1.0f / 16.0f;
    private static final long STOP_TIMEOUT_MS = 2000L;

    private final VideoAudioBridge.VideoConfig cfg;
    private final Runnable onResetRequired;
    private final AtomicBoolean disconnected = new AtomicBoolean();
    private final AtomicBoolean closed = new AtomicBoolean();

    private CameraManager cameraManager;
    private String cameraId;
    private HandlerThread cameraThread;
    private Handler cameraHandler;
    private Executor cameraExecutor;
    private CameraDevice cameraDevice;

    private int maxSize;
    private int captureW, captureH;
    private int videoW, videoH;
    private int explicitW, explicitH;
    private boolean hasExplicitSize;
    private Rect cropRect;
    private int orientOrd;
    private float[] userMat;
    private Range<Integer> selectedFpsRange;
    private boolean needsGl;
    private GlSurfaceFilter glFilter;

    private final AtomicLong genSeq = new AtomicLong();
    private volatile long activeGen;

    // Accessed only on cameraThread.
    private long sessionGen;
    private boolean torchEnabled;
    private float zoom;
    private Range<Float> zoomRange;
    private CaptureRequest.Builder requestBuilder;
    private CameraCaptureSession currentSession;

    CameraCaptureBridge(VideoAudioBridge.VideoConfig cfg, Runnable onResetRequired) {
        this.cfg = cfg;
        this.onResetRequired = onResetRequired;
        this.maxSize = cfg.maxSize;
        this.torchEnabled = cfg.cameraTorch;
        this.zoom = cfg.cameraZoom > 0f ? cfg.cameraZoom : 1.0f;
    }

    void open(int initialMaxSize) throws IOException {
        if (Build.VERSION.SDK_INT < 31) {
            throw new IOException("Camera mirroring is not supported before Android 12");
        }
        this.maxSize = initialMaxSize;
        if (cfg.cameraSize != null && !cfg.cameraSize.isEmpty()) {
            int[] sz = parseSize(cfg.cameraSize);
            if (sz == null) { throw new IOException("Invalid camera size: " + cfg.cameraSize); }
            explicitW = sz[0];
            explicitH = sz[1];
            hasExplicitSize = true;
        }
        try {
            cameraManager = BinderShim.cameraManager();
        } catch (ReflectiveOperationException e) {
            throw new IOException("CameraManager unavailable", e);
        }

        cameraThread = new HandlerThread("hydraulics-camera");
        cameraThread.start();
        cameraHandler = new Handler(cameraThread.getLooper());
        cameraExecutor = cameraHandler::post;

        boolean ok = false;
        try {
            cameraId = selectCamera(cameraManager, cfg.cameraId, cfg.cameraFacing);
            if (cameraId == null) {
                throw new IOException("No matching camera found");
            }
            Log.i("Using camera '" + cameraId + "'");
            cameraDevice = openCameraDevice(cameraId);
            ok = true;
        } catch (CameraAccessException e) {
            throw new IOException("Camera access failed: " + e.getMessage(), e);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            throw new IOException("Interrupted opening camera", e);
        } finally {
            if (!ok) {
                if (cameraDevice != null) {
                    cameraDevice.close();
                    cameraDevice = null;
                }
                cameraThread.quitSafely();
                try { cameraThread.join(1000); } catch (InterruptedException ignored) { Thread.currentThread().interrupt(); }
                cameraHandler = null;
                cameraExecutor = null;
            }
        }
    }

    int[] prepare(int curMaxSize, int alignment) throws IOException {
        this.maxSize = curMaxSize;
        SizeSelection selected;
        try {
            selected = selectSize(cameraManager, cameraId, hasExplicitSize, explicitW, explicitH,
                    maxSize, cfg.cameraAr, cfg.cameraHighSpeed, cfg.cameraFps);
        } catch (CameraAccessException e) {
            throw new IOException("Could not query camera sizes: " + e.getMessage(), e);
        }
        if (selected == null) {
            throw new IOException("Could not select camera size");
        }
        captureW = selected.width;
        captureH = selected.height;
        selectedFpsRange = selected.fpsRange;

        int cropX = 0, cropY = 0, cropW = 0, cropH = 0;
        int curW = captureW, curH = captureH;
        cropRect = (cfg.cropSpec != null && !cfg.cropSpec.isEmpty())
                ? VideoAudioBridge.parseAndValidateCrop(cfg.cropSpec, captureW, captureH, false)
                : null;
        if (cropRect != null) {
            cropX = cropRect.left;
            cropY = cropRect.top;
            cropW = cropRect.width();
            cropH = cropRect.height();
            curW = cropW;
            curH = cropH;
        }

        orientOrd = (cfg.captureOrientOrd >= 0 && cfg.captureOrientOrd <= 7) ? cfg.captureOrientOrd : 0;
        if ((orientOrd & 1) != 0) {
            int tmp = curW;
            curW = curH;
            curH = tmp;
        }

        videoW = VideoAudioBridge.alignDown(curW, alignment);
        videoH = VideoAudioBridge.alignDown(curH, alignment);

        needsGl = cropRect != null || orientOrd != 0 || cfg.angleDeg != 0f
                || videoW != captureW || videoH != captureH;
        if (needsGl) {
            float[] mat = new float[16];
            int rc = NativeBridge.nativeComputeAffineMatrix(
                    captureW, captureH, orientOrd, false, cfg.angleDeg,
                    cropX, cropY, cropW, cropH, mat);
            if (rc != 0) {
                throw new IOException("nativeComputeAffineMatrix failed for camera: " + rc);
            }
            userMat = mat;
        } else {
            userMat = null;
        }
        return new int[]{videoW, videoH};
    }

    @TargetApi(30)
    void start(Surface encoderSurface) throws IOException {
        Surface captureSurface = encoderSurface;
        if (needsGl) {
            glFilter = new GlSurfaceFilter(encoderSurface, captureW, captureH, videoW, videoH, userMat, VFLIP_MATRIX);
            captureSurface = glFilter.getInputSurface();
        }

        Handler h = cameraHandler;
        if (h == null || cameraDevice == null) {
            closeGlFilter();
            throw new IOException("Camera not open");
        }
        final long myGen = genSeq.incrementAndGet();
        activeGen = myGen;
        h.post(() -> {
            if (activeGen == myGen && !closed.get()) {
                sessionGen = myGen;
            }
        });

        final Surface targetSurface = captureSurface;
        OutputConfiguration outCfg = new OutputConfiguration(targetSurface);
        List<OutputConfiguration> outputs = Collections.singletonList(outCfg);
        int sessionType = cfg.cameraHighSpeed ? SessionConfiguration.SESSION_HIGH_SPEED : SessionConfiguration.SESSION_REGULAR;
        SessionConfiguration sessionCfg = new SessionConfiguration(sessionType, outputs, cameraExecutor,
                new CameraCaptureSession.StateCallback() {
                    @Override
                    public void onConfigured(CameraCaptureSession session) {
                        if (myGen != sessionGen || myGen != activeGen || closed.get() || cameraDevice == null) {
                            safeCloseSession(session);
                            return;
                        }
                        try {
                            CameraCharacteristics cc = cameraManager.getCameraCharacteristics(cameraId);
                            if (Build.VERSION.SDK_INT >= 30) {
                                zoomRange = cc.get(CameraCharacteristics.CONTROL_ZOOM_RATIO_RANGE);
                            }
                        } catch (CameraAccessException e) {
                            Log.w("Could not get camera characteristics: " + e.getMessage());
                        }
                        try {
                            CaptureRequest.Builder rb = cameraDevice.createCaptureRequest(CameraDevice.TEMPLATE_RECORD);
                            rb.addTarget(targetSurface);
                            if (cfg.cameraFps > 0) {
                                Range<Integer> fpsRange = (cfg.cameraHighSpeed && selectedFpsRange != null)
                                        ? selectedFpsRange : new Range<>(cfg.cameraFps, cfg.cameraFps);
                                rb.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, fpsRange);
                            }
                            if (torchEnabled) {
                                Log.i("Turn camera torch on");
                                rb.set(CaptureRequest.FLASH_MODE, CaptureRequest.FLASH_MODE_TORCH);
                            }
                            if (zoom != 1.0f) {
                                if (Build.VERSION.SDK_INT >= 30) {
                                    zoom = clampZoom(zoom);
                                    Log.i("Set camera zoom: " + zoom);
                                    rb.set(CaptureRequest.CONTROL_ZOOM_RATIO, zoom);
                                } else {
                                    Log.w("Camera zoom requires Android 11+");
                                }
                            }
                            requestBuilder = rb;
                            currentSession = session;
                            setRepeating(session, rb.build());
                        } catch (CameraAccessException | IllegalStateException e) {
                            Log.e("Camera configuration error", e);
                            safeCloseSession(session);
                            currentSession = null;
                            requestBuilder = null;
                            disconnected.set(true);
                            onResetRequired.run();
                        }
                    }

                    @Override
                    public void onConfigureFailed(CameraCaptureSession session) {
                        if (myGen != sessionGen || myGen != activeGen || closed.get()) {
                            safeCloseSession(session);
                            return;
                        }
                        Log.e("Camera capture session configuration failed");
                        safeCloseSession(session);
                        disconnected.set(true);
                        onResetRequired.run();
                    }
                });

        try {
            cameraDevice.createCaptureSession(sessionCfg);
        } catch (CameraAccessException | IllegalStateException e) {
            stop();
            throw new IOException("createCaptureSession failed: " + e.getMessage(), e);
        }
    }

    void stopCapture() {
        genSeq.incrementAndGet();
        activeGen = 0;
        Handler h = cameraHandler;
        if (h != null && cameraThread != null && cameraThread.isAlive()) {
            Runnable stopTask = () -> {
                sessionGen = 0;
                CameraCaptureSession sess = currentSession;
                currentSession = null;
                requestBuilder = null;
                if (sess != null) {
                    try { sess.stopRepeating(); }
                    catch (CameraAccessException | IllegalStateException e) {
                        Log.d("Could not stop repeating capture request: " + e.getMessage());
                    }
                    safeCloseSession(sess);
                }
            };
            if (Thread.currentThread() == cameraThread) {
                stopTask.run();
            } else {
                CountDownLatch latch = new CountDownLatch(1);
                boolean posted = h.post(() -> {
                    try { stopTask.run(); }
                    finally { latch.countDown(); }
                });
                if (posted && !awaitLatchBounded(latch, STOP_TIMEOUT_MS)) {
                    Log.w("Timed out waiting for camera session stop after " + STOP_TIMEOUT_MS + "ms");
                }
            }
        }
    }

    void stop() {
        stopCapture();
        closeGlFilter();
    }

    @Override
    public void close() {
        if (!closed.compareAndSet(false, true)) { return; }
        stop();
        CameraDevice dev = cameraDevice;
        cameraDevice = null;
        if (dev != null) { dev.close(); }
        HandlerThread t = cameraThread;
        cameraThread = null;
        cameraHandler = null;
        cameraExecutor = null;
        if (t != null) {
            t.quitSafely();
            if (Thread.currentThread() != t) {
                try { t.join(1000); } catch (InterruptedException e) { Thread.currentThread().interrupt(); }
            }
        }
    }

    boolean isClosed() {
        return disconnected.get() || closed.get();
    }

    boolean applyNewMaxSize(int newMaxSize) {
        if (hasExplicitSize) { return false; }
        this.maxSize = newMaxSize;
        return true;
    }

    void setTorch(int mode) {
        Handler h = cameraHandler;
        if (h == null) {
            Log.w("Camera torch request before initialization ignored");
            return;
        }
        h.post(() -> {
            boolean next = (mode == 2) ? !torchEnabled : (mode != 0);
            torchEnabled = next;
            if (currentSession == null || requestBuilder == null || activeGen == 0 || sessionGen != activeGen) { return; }
            try {
                Log.i("Turn camera torch " + (next ? "on" : "off"));
                requestBuilder.set(CaptureRequest.FLASH_MODE,
                        next ? CaptureRequest.FLASH_MODE_TORCH : CaptureRequest.FLASH_MODE_OFF);
                setRepeating(currentSession, requestBuilder.build());
            } catch (CameraAccessException | IllegalStateException e) {
                Log.e("Camera torch update failed", e);
            }
        });
    }

    @TargetApi(30)
    void zoom(boolean zoomIn) {
        if (Build.VERSION.SDK_INT < 30) {
            Log.w("Camera zoom requires Android 11+");
            return;
        }
        Handler h = cameraHandler;
        if (h == null) {
            Log.w("Camera zoom request before initialization ignored");
            return;
        }
        h.post(() -> {
            if (currentSession == null || requestBuilder == null || activeGen == 0 || sessionGen != activeGen) { return; }
            double z = Math.round(Math.log(zoom) / Math.log(ZOOM_FACTOR));
            double dir = zoomIn ? 1.0 : -1.0;
            zoom = clampZoom((float) Math.pow(ZOOM_FACTOR, z + dir));
            try {
                Log.i("Set camera zoom: " + zoom);
                requestBuilder.set(CaptureRequest.CONTROL_ZOOM_RATIO, zoom);
                setRepeating(currentSession, requestBuilder.build());
            } catch (CameraAccessException | IllegalStateException e) {
                Log.e("Camera zoom update failed", e);
            }
        });
    }

    private float clampZoom(float value) {
        if (zoomRange == null) { return value; }
        return zoomRange.clamp(value);
    }

    void closeGlFilter() {
        GlSurfaceFilter f = glFilter;
        glFilter = null;
        if (f != null) { f.close(); }
    }

    private static void safeCloseSession(CameraCaptureSession session) {
        if (session == null) { return; }
        try { session.close(); } catch (IllegalStateException ignored) {}
    }

    private static boolean awaitLatchBounded(CountDownLatch latch, long timeoutMs) {
        long deadlineNs = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(timeoutMs);
        boolean interrupted = false;
        try {
            while (true) {
                long remNs = deadlineNs - System.nanoTime();
                if (remNs <= 0L) { return latch.getCount() == 0; }
                try { return latch.await(remNs, TimeUnit.NANOSECONDS); }
                catch (InterruptedException e) { interrupted = true; }
            }
        } finally {
            if (interrupted) { Thread.currentThread().interrupt(); }
        }
    }

    private void setRepeating(CameraCaptureSession session, CaptureRequest request) throws CameraAccessException {
        CameraCaptureSession.CaptureCallback cb = new CameraCaptureSession.CaptureCallback() {
            @Override
            public void onCaptureFailed(CameraCaptureSession s, CaptureRequest req, CaptureFailure failure) {
                Log.w("Camera capture failed: frame " + failure.getFrameNumber());
            }
        };
        if (session instanceof CameraConstrainedHighSpeedCaptureSession) {
            CameraConstrainedHighSpeedCaptureSession hs = (CameraConstrainedHighSpeedCaptureSession) session;
            List<CaptureRequest> burst = hs.createHighSpeedRequestList(request);
            hs.setRepeatingBurst(burst, cb, cameraHandler);
        } else {
            session.setRepeatingRequest(request, cb, cameraHandler);
        }
    }

    @SuppressLint("MissingPermission")
    private CameraDevice openCameraDevice(String id) throws CameraAccessException, InterruptedException {
        CompletableFuture<CameraDevice> future = new CompletableFuture<>();
        cameraManager.openCamera(id, new CameraDevice.StateCallback() {
            @Override
            public void onOpened(CameraDevice camera) {
                Log.d("Camera opened successfully");
                if (!future.complete(camera)) {
                    camera.close();
                }
            }

            @Override
            public void onDisconnected(CameraDevice camera) {
                if (closed.get()) {
                    if (future.completeExceptionally(new CameraAccessException(CameraAccessException.CAMERA_DISCONNECTED))) {
                        camera.close();
                    }
                    return;
                }
                Log.w("Camera disconnected");
                disconnected.set(true);
                onResetRequired.run();
                if (future.completeExceptionally(new CameraAccessException(CameraAccessException.CAMERA_DISCONNECTED))) {
                    camera.close();
                }
            }

            @Override
            public void onError(CameraDevice camera, int error) {
                int code;
                switch (error) {
                    case CameraDevice.StateCallback.ERROR_CAMERA_IN_USE: code = CameraAccessException.CAMERA_IN_USE; break;
                    case CameraDevice.StateCallback.ERROR_MAX_CAMERAS_IN_USE: code = CameraAccessException.MAX_CAMERAS_IN_USE; break;
                    case CameraDevice.StateCallback.ERROR_CAMERA_DISABLED: code = CameraAccessException.CAMERA_DISABLED; break;
                    default: code = CameraAccessException.CAMERA_ERROR; break;
                }
                if (closed.get()) {
                    if (future.completeExceptionally(new CameraAccessException(code))) {
                        camera.close();
                    }
                    return;
                }
                Log.e("Camera error: " + error);
                disconnected.set(true);
                onResetRequired.run();
                if (future.completeExceptionally(new CameraAccessException(code))) {
                    camera.close();
                }
            }
        }, cameraHandler);

        try {
            return future.get();
        } catch (ExecutionException e) {
            Throwable cause = e.getCause();
            if (cause instanceof CameraAccessException) { throw (CameraAccessException) cause; }
            if (cause instanceof RuntimeException) { throw (RuntimeException) cause; }
            throw new CameraAccessException(CameraAccessException.CAMERA_ERROR, cause);
        }
    }

    private static String selectCamera(CameraManager cmgr, String explicitId, int facingFilter)
            throws CameraAccessException, IOException {
        String[] ids = cmgr.getCameraIdList();
        if (explicitId != null && !explicitId.isEmpty()) {
            if (!Arrays.asList(ids).contains(explicitId)) {
                Log.e("Camera with id " + explicitId + " not found\n" + BinderShim.buildCamerasReport(false));
                throw new IOException("Camera id not found: " + explicitId);
            }
            return explicitId;
        }
        if (facingFilter < 0) {
            return ids.length > 0 ? ids[0] : null;
        }
        for (String id : ids) {
            CameraCharacteristics cc = cmgr.getCameraCharacteristics(id);
            Integer facing = cc.get(CameraCharacteristics.LENS_FACING);
            if (facing != null && facing == facingFilter) {
                return id;
            }
        }
        return null;
    }

    private static final class SizeSelection {
        final int width, height;
        final Range<Integer> fpsRange;
        SizeSelection(int width, int height, Range<Integer> fpsRange) {
            this.width = width;
            this.height = height;
            this.fpsRange = fpsRange;
        }
    }

    private static Range<Integer> selectFpsRange(Range<Integer>[] ranges, int targetFps) {
        if (ranges == null || targetFps <= 0) { return null; }
        Range<Integer> best = null;
        int bestSpan = Integer.MAX_VALUE;
        for (Range<Integer> r : ranges) {
            if (r == null) { continue; }
            int lo = r.getLower(), hi = r.getUpper();
            if (lo == targetFps && hi == targetFps) {
                return r;
            }
            if (lo <= targetFps && hi >= targetFps) {
                int span = hi - lo;
                if (best == null || span < bestSpan || (span == bestSpan && lo > best.getLower())) {
                    best = r;
                    bestSpan = span;
                }
            }
        }
        return best;
    }

    private static SizeSelection selectSize(CameraManager cmgr, String id, boolean hasExplicit, int expW, int expH,
                                            int maxSize, String arSpec, boolean highSpeed, int fps)
            throws CameraAccessException, IOException {
        CameraCharacteristics cc = cmgr.getCameraCharacteristics(id);
        StreamConfigurationMap map = cc.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
        if (hasExplicit) {
            Range<Integer> fpsRange = null;
            if (highSpeed && fps > 0) {
                if (map == null) { return null; }
                Range<Integer>[] ranges;
                try {
                    ranges = map.getHighSpeedVideoFpsRangesFor(new android.util.Size(expW, expH));
                } catch (IllegalArgumentException e) {
                    throw new IOException("High-speed camera size not supported: " + expW + "x" + expH, e);
                }
                fpsRange = selectFpsRange(ranges, fps);
                if (fpsRange == null) {
                    throw new IOException("High-speed camera size " + expW + "x" + expH + " does not support " + fps + " fps");
                }
            }
            return new SizeSelection(expW, expH, fpsRange);
        }
        if (map == null) { return null; }
        android.util.Size[] sizes = highSpeed ? map.getHighSpeedVideoSizes() : map.getOutputSizes(MediaCodec.class);
        if (sizes == null || sizes.length == 0) { return null; }

        Float targetAr = resolveAspectRatio(arSpec, cc);
        android.util.Size best = null;
        Range<Integer> bestFpsRange = null;
        float bestDist = Float.MAX_VALUE;
        for (android.util.Size s : sizes) {
            int w = s.getWidth(), h = s.getHeight();
            if (maxSize > 0 && (w > maxSize || h > maxSize)) { continue; }
            Range<Integer> matchedFps = null;
            if (highSpeed && fps > 0) {
                Range<Integer>[] ranges;
                try {
                    ranges = map.getHighSpeedVideoFpsRangesFor(s);
                } catch (IllegalArgumentException ignored) {
                    continue;
                }
                matchedFps = selectFpsRange(ranges, fps);
                if (matchedFps == null) { continue; }
            }
            float dist = 0f;
            if (targetAr != null) {
                float arRatio = ((float) w / h) / targetAr;
                if (arRatio < 0.9f || arRatio > 1.1f) { continue; }
                dist = Math.abs(1.0f - arRatio);
            }
            if (best == null) {
                best = s;
                bestFpsRange = matchedFps;
                bestDist = dist;
                continue;
            }
            int cmp = Integer.compare(w, best.getWidth());
            if (cmp > 0 || (cmp == 0 && (Float.compare(dist, bestDist) < 0
                    || (Float.compare(dist, bestDist) == 0 && h > best.getHeight())))) {
                best = s;
                bestFpsRange = matchedFps;
                bestDist = dist;
            }
        }
        return best != null ? new SizeSelection(best.getWidth(), best.getHeight(), bestFpsRange) : null;
    }

    private static Float resolveAspectRatio(String arSpec, CameraCharacteristics cc) throws IOException {
        if (arSpec == null || arSpec.isEmpty()) { return null; }
        if ("sensor".equals(arSpec)) {
            Rect active = cc.get(CameraCharacteristics.SENSOR_INFO_ACTIVE_ARRAY_SIZE);
            if (active == null || active.height() <= 0) {
                throw new IOException("Camera sensor active array size unavailable");
            }
            return (float) active.width() / active.height();
        }
        int colon = arSpec.indexOf(':');
        if (colon >= 0) {
            try {
                int w = Integer.parseInt(arSpec.substring(0, colon));
                int h = Integer.parseInt(arSpec.substring(colon + 1));
                if (w <= 0 || h <= 0) { throw new IOException("Invalid camera aspect ratio: " + arSpec); }
                return (float) w / h;
            } catch (NumberFormatException e) {
                throw new IOException("Invalid camera aspect ratio: " + arSpec, e);
            }
        }
        try {
            float v = Float.parseFloat(arSpec);
            if (!Float.isFinite(v) || v <= 0f) { throw new IOException("Invalid camera aspect ratio: " + arSpec); }
            return v;
        } catch (NumberFormatException e) {
            throw new IOException("Invalid camera aspect ratio: " + arSpec, e);
        }
    }

    private static int[] parseSize(String spec) {
        int x = spec.indexOf('x');
        if (x <= 0 || x == spec.length() - 1) { return null; }
        try {
            int w = Integer.parseInt(spec.substring(0, x));
            int h = Integer.parseInt(spec.substring(x + 1));
            return (w > 0 && h > 0) ? new int[]{w, h} : null;
        } catch (NumberFormatException e) {
            return null;
        }
    }
}
