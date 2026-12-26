// SPDX-License-Identifier: Apache-2.0
package com.hydraulics.server;

import android.graphics.SurfaceTexture;
import android.os.Handler;
import android.os.HandlerThread;
import android.view.Surface;
import java.io.IOException;
import java.util.Arrays;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicReference;

/**
 * Dedicated-thread EGL 1.4 / GLES 2.0 external-OES surface filter backed by
 * {@code libhydraulics_server.so}. All EGL/GLES calls and {@link SurfaceTexture}
 * frame callbacks execute strictly on the {@code hydraulics-gl} thread.
 */
final class GlSurfaceFilter implements AutoCloseable {

    private static final long CLOSE_TIMEOUT_MS = 2000L;

    private final HandlerThread glThread;
    private final Handler glHandler;
    private final float[] overrideTexMat;
    private final float[] texMatScratch = new float[16];
    private final AtomicBoolean closed = new AtomicBoolean();
    private volatile boolean frameStopped;

    private volatile long glHandle;
    private volatile SurfaceTexture surfaceTexture;
    private volatile Surface inputSurface;
    private int lastDrawErr;

    GlSurfaceFilter(Surface encoderSurface, int inputW, int inputH, int outputW, int outputH,
                    float[] userMat16, float[] overrideTexMat16) throws IOException {
        if (encoderSurface == null) { throw new IOException("GlSurfaceFilter: null encoder surface"); }
        if (inputW <= 0 || inputH <= 0 || outputW <= 0 || outputH <= 0) {
            throw new IOException("GlSurfaceFilter: invalid dimensions " + inputW + "x" + inputH + " -> " + outputW + "x" + outputH);
        }
        if (overrideTexMat16 != null && overrideTexMat16.length < 16) {
            throw new IOException("GlSurfaceFilter: overrideTexMat16 length < 16");
        }
        this.overrideTexMat = overrideTexMat16 != null ? Arrays.copyOf(overrideTexMat16, 16) : null;
        this.glThread = new HandlerThread("hydraulics-gl");
        this.glThread.start();
        this.glHandler = new Handler(glThread.getLooper());

        boolean ok = false;
        try {
            runSyncOnGl(() -> initOnGl(encoderSurface, inputW, inputH, outputW, outputH, userMat16));
            ok = true;
        } finally {
            if (!ok) {
                close();
            }
        }
    }

    private void initOnGl(Surface encoderSurface, int inputW, int inputH, int outputW, int outputH,
                          float[] userMat16) throws IOException {
        long handle = NativeBridge.nativeGlFilterOpen(encoderSurface, inputW, inputH, outputW, outputH, userMat16);
        if (handle == 0) {
            throw new IOException("nativeGlFilterOpen failed for " + inputW + "x" + inputH + " -> " + outputW + "x" + outputH);
        }
        glHandle = handle;

        int texId = NativeBridge.nativeGlFilterGetTextureId(handle);
        if (texId == 0) {
            throw new IOException("nativeGlFilterGetTextureId returned 0");
        }

        SurfaceTexture st = new SurfaceTexture(texId);
        st.setDefaultBufferSize(inputW, inputH);
        surfaceTexture = st;
        inputSurface = new Surface(st);

        st.setOnFrameAvailableListener(ignored -> onFrameOnGl(), glHandler);
    }

    private void onFrameOnGl() {
        if (frameStopped || glHandle == 0 || surfaceTexture == null) { return; }
        try {
            surfaceTexture.updateTexImage();
        } catch (RuntimeException e) {
            if (!frameStopped) { Log.w("SurfaceTexture.updateTexImage failed: " + e.getMessage()); }
            return;
        }
        float[] mat;
        if (overrideTexMat != null) {
            mat = overrideTexMat;
        } else {
            surfaceTexture.getTransformMatrix(texMatScratch);
            mat = texMatScratch;
        }
        int setRc = NativeBridge.nativeGlFilterSetTexMatrix(glHandle, mat);
        int drawRc = setRc == 0 ? NativeBridge.nativeGlFilterDrawFrame(glHandle, surfaceTexture.getTimestamp()) : setRc;
        if (drawRc != 0) {
            if (drawRc != lastDrawErr) {
                lastDrawErr = drawRc;
                Log.w("GL filter frame render failed: " + drawRc);
            }
        } else {
            lastDrawErr = 0;
        }
    }

    Surface getInputSurface() {
        return inputSurface;
    }

    @Override
    public void close() {
        if (!closed.compareAndSet(false, true)) { return; }
        frameStopped = true;
        if (Thread.currentThread() == glThread) {
            releaseOnGl();
        } else if (glThread.isAlive()) {
            CountDownLatch latch = new CountDownLatch(1);
            boolean posted = glHandler.post(() -> {
                try { releaseOnGl(); }
                finally { latch.countDown(); }
            });
            if (posted) {
                if (!awaitLatchBounded(latch, CLOSE_TIMEOUT_MS)) {
                    Log.w("Timed out waiting for GL thread teardown after " + CLOSE_TIMEOUT_MS + "ms; skipping off-thread nativeGlFilterClose");
                }
            } else {
                releaseJavaSurfacesOnly();
                Log.w("GL handler looper already exited; released Java surfaces only and skipped off-thread nativeGlFilterClose");
            }
        } else {
            releaseJavaSurfacesOnly();
            if (glHandle != 0) {
                Log.w("GL thread not alive; released Java surfaces only and skipped off-thread nativeGlFilterClose");
            }
        }
        glThread.quitSafely();
        if (Thread.currentThread() != glThread) {
            try {
                glThread.join(1000);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        }
    }

    private void releaseJavaSurfacesOnly() {
        SurfaceTexture st;
        Surface surf;
        synchronized (this) {
            st = surfaceTexture;
            surfaceTexture = null;
            surf = inputSurface;
            inputSurface = null;
        }
        if (st != null) {
            try { st.setOnFrameAvailableListener(null); }
            catch (RuntimeException ignored) {}
        }
        if (surf != null) { surf.release(); }
        if (st != null) { st.release(); }
    }

    private void releaseOnGl() {
        frameStopped = true;
        SurfaceTexture st;
        Surface surf;
        synchronized (this) {
            st = surfaceTexture;
            surfaceTexture = null;
            surf = inputSurface;
            inputSurface = null;
        }
        if (st != null) {
            try { st.setOnFrameAvailableListener(null, glHandler); }
            catch (RuntimeException ignored) {}
        }
        if (surf != null) { surf.release(); }
        if (st != null) { st.release(); }
        long handle = glHandle;
        glHandle = 0;
        if (handle != 0) {
            NativeBridge.nativeGlFilterClose(handle);
        }
    }

    private static boolean awaitLatchBounded(CountDownLatch latch, long timeoutMs) {
        long deadlineNs = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(timeoutMs);
        boolean interrupted = false;
        try {
            while (true) {
                long remNs = deadlineNs - System.nanoTime();
                if (remNs <= 0L) {
                    return latch.getCount() == 0;
                }
                try {
                    return latch.await(remNs, TimeUnit.NANOSECONDS);
                } catch (InterruptedException e) {
                    interrupted = true;
                }
            }
        } finally {
            if (interrupted) {
                Thread.currentThread().interrupt();
            }
        }
    }

    @FunctionalInterface
    private interface GlTask {
        void run() throws IOException;
    }

    private void runSyncOnGl(GlTask task) throws IOException {
        if (Thread.currentThread() == glThread) {
            task.run();
            return;
        }
        CountDownLatch latch = new CountDownLatch(1);
        AtomicReference<Throwable> err = new AtomicReference<>();
        if (!glHandler.post(() -> {
            try { task.run(); }
            catch (Throwable t) { err.set(t); }
            finally { latch.countDown(); }
        })) {
            throw new IOException("GL handler thread is not running");
        }
        try {
            latch.await();
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            throw new IOException("Interrupted waiting for GL thread init", e);
        }
        Throwable t = err.get();
        if (t != null) {
            if (t instanceof IOException) { throw (IOException) t; }
            if (t instanceof RuntimeException) { throw (RuntimeException) t; }
            if (t instanceof Error) { throw (Error) t; }
            throw new IOException("GL init failed", t);
        }
    }
}
