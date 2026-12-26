// SPDX-License-Identifier: Apache-2.0
package com.hydraulics.server;

import android.annotation.SuppressLint;
import android.annotation.TargetApi;
import android.app.ActivityOptions;
import android.app.UiAutomation;
import android.content.ComponentName;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.graphics.Bitmap;
import android.graphics.ColorSpace;
import android.graphics.PixelFormat;
import android.graphics.Rect;
import android.hardware.HardwareBuffer;
import android.hardware.display.VirtualDisplay;
import android.media.Image;
import android.media.ImageReader;
import android.net.Uri;
import android.os.BatteryManager;
import android.os.Build;
import android.os.DeadObjectException;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.IBinder;
import android.os.Looper;
import android.os.SystemClock;
import android.util.SparseArray;
import android.view.InputDevice;
import android.view.KeyCharacterMap;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.accessibility.AccessibilityNodeInfo;
import android.view.accessibility.AccessibilityWindowInfo;
import java.io.ByteArrayOutputStream;
import java.io.FileInputStream;
import java.io.IOException;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * Thread-safe Android Binder RPC handlers for the resident {@code hydraulics-daemon}
 * (opcodes {@code 10..=15}): headless snapshot, accessibility UI tree, direct input injection,
 * URL launch, app launch, and device info.
 */
@SuppressLint("PrivateApi,BlockedPrivateApi,SoonBlockedPrivateApi,DiscouragedPrivateApi")
final class AgentRpcBridge {

    private static final long SNAP_FALLBACK_TIMEOUT_MS = 1500L;
    private static final long UI_AUTO_INITIAL_RETRY_SLEEP_MS = 50L;
    private static final long UI_AUTO_IDLE_DISCONNECT_MS = 15_000L;
    private static final int UI_TREE_MAX_BYTES = 8 * 1024 * 1024;
    private static final int BATTERY_PROP_CAPACITY = 4;
    private static final int BATTERY_PROP_STATUS = 6;
    private static final String SYSFS_BATTERY_CAPACITY = "/sys/class/power_supply/battery/capacity";
    private static final String SYSFS_BATTERY_STATUS = "/sys/class/power_supply/battery/status";

    static final class RpcOutcome {
        final int status;
        final byte[] payload;

        private RpcOutcome(int status, byte[] payload) {
            this.status = status;
            this.payload = payload;
        }

        static RpcOutcome ok(byte[] payload) {
            return new RpcOutcome(0, payload);
        }

        static RpcOutcome okJson(String json) {
            return new RpcOutcome(0, json.getBytes(StandardCharsets.UTF_8));
        }

        static RpcOutcome err(int status, String message) {
            String safe = (message != null && !message.isEmpty()) ? message : "rpc failed";
            return new RpcOutcome(status, safe.getBytes(StandardCharsets.UTF_8));
        }
    }

    private final Object uiAutoLock = new Object();
    private final Object snapLock = new Object();
    private final Object inputLock = new Object();
    private final Object swipeCancelLock = new Object();
    private volatile boolean closed;

    private HandlerThread uiAutoThread;
    private Handler uiAutoHandler;
    private UiAutomation uiAutomation;
    private final Runnable uiAutoIdleTask = () -> {
        synchronized (uiAutoLock) {
            disconnectUiAutomationLocked();
        }
    };
    private HandlerThread snapThread;
    private Handler snapHandler;
    private KeyCharacterMap charMap;

    AgentRpcBridge() {}

    RpcOutcome dispatch(int opcode, byte[] body) {
        if (closed) {
            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, "daemon shutting down");
        }
        try {
            switch (opcode) {
                case ShimLogic.HYD1_RPC_SNAPSHOT:
                    return handleSnapshot(ShimLogic.parseSnapshotReq(body));
                case ShimLogic.HYD1_RPC_UI_TREE:
                    return handleUiTree(ShimLogic.parseUiTreeReq(body));
                case ShimLogic.HYD1_RPC_INPUT:
                    return handleInput(ShimLogic.parseInputReq(body));
                case ShimLogic.HYD1_RPC_OPEN_URL:
                    return handleOpenUrl(ShimLogic.parseOpenUrlReq(body));
                case ShimLogic.HYD1_RPC_LAUNCH_APP:
                    return handleLaunchApp(ShimLogic.parseLaunchAppReq(body));
                case ShimLogic.HYD1_RPC_DEVICE_INFO:
                    ShimLogic.parseDeviceInfoReq(body);
                    return handleDeviceInfo();
                default:
                    return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, "unknown rpc opcode " + opcode);
            }
        } catch (IllegalArgumentException e) {
            return RpcOutcome.err(ShimLogic.HYD1_ERR_INVALID_CONFIG, e.getMessage());
        } catch (Throwable t) {
            Log.w("AgentRpcBridge opcode=" + opcode + " failed", t);
            String msg = t.getMessage();
            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED,
                    (msg != null && !msg.isEmpty()) ? msg : t.getClass().getSimpleName());
        }
    }

    void signalShutdown() {
        closed = true;
        synchronized (swipeCancelLock) {
            swipeCancelLock.notifyAll();
        }
    }

    void close() {
        signalShutdown();
        synchronized (uiAutoLock) {
            if (uiAutoHandler != null) {
                uiAutoHandler.removeCallbacks(uiAutoIdleTask);
                uiAutoHandler = null;
            }
            disconnectUiAutomationLocked();
            if (uiAutoThread != null) {
                uiAutoThread.quitSafely();
                uiAutoThread = null;
            }
        }
        synchronized (snapLock) {
            if (snapThread != null) {
                snapThread.quitSafely();
                snapThread = null;
                snapHandler = null;
            }
        }
    }

    // ---------- HYD1_RPC_SNAPSHOT (10) ----------

    private RpcOutcome handleSnapshot(ShimLogic.SnapshotReq req) {
        BinderShim.DisplayInfo info = BinderShim.displayManager().getDisplayInfo(req.displayId);
        if (info == null && req.displayId != 0) {
            return RpcOutcome.err(ShimLogic.HYD1_ERR_DISPLAY_GONE, "display unavailable: " + req.displayId);
        }
        int displayW = (info != null && info.width > 0) ? info.width : 0;
        int displayH = (info != null && info.height > 0) ? info.height : 0;
        ShimLogic.SnapshotCapturePlan plan = ShimLogic.planSnapshotCapture(displayW, displayH, req);

        if (req.displayId == 0 && Build.VERSION.SDK_INT >= 29) {
            byte[] fast = capturePrimarySurfaceControl(req, displayW, displayH, plan);
            if (fast != null) {
                return RpcOutcome.ok(fast);
            }
        }

        if (displayW <= 0 || displayH <= 0) {
            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED,
                    "display info unavailable for snapshot: " + req.displayId);
        }
        byte[] fallback = captureViaVirtualDisplay(req, displayW, displayH, plan.targetW, plan.targetH);
        return RpcOutcome.ok(fallback);
    }

    private static Method findMethod(Class<?> cls, String name, Class<?>... paramTypes) {
        try {
            return cls.getMethod(name, paramTypes);
        } catch (NoSuchMethodException ignored) {}
        for (Class<?> cur = cls; cur != null; cur = cur.getSuperclass()) {
            try {
                Method m = cur.getDeclaredMethod(name, paramTypes);
                m.setAccessible(true);
                return m;
            } catch (NoSuchMethodException ignored) {}
        }
        return null;
    }

    @TargetApi(29)
    private static Bitmap captureDisplayBitmap(Class<?> capCls, Class<?> argsCls, Class<?> builderCls,
                                               IBinder token, Rect sourceCrop,
                                               int reqW, int reqH, float frameScale)
            throws ReflectiveOperationException {
        Constructor<?> builderCtor = builderCls.getConstructor(IBinder.class);
        Object builder = builderCtor.newInstance(token);
        if (sourceCrop != null) {
            Method setSourceCrop = findMethod(builderCls, "setSourceCrop", Rect.class);
            if (setSourceCrop != null) {
                setSourceCrop.invoke(builder, sourceCrop);
            }
        }
        if (frameScale < 1.0f) {
            Method setFrameScale = findMethod(builderCls, "setFrameScale", float.class);
            if (setFrameScale != null) {
                setFrameScale.invoke(builder, frameScale);
            }
        }
        if (reqW > 0 && reqH > 0) {
            Method setSize = findMethod(builderCls, "setSize", int.class, int.class);
            if (setSize != null) {
                setSize.invoke(builder, reqW, reqH);
            }
        }
        Object captureArgs = builderCls.getMethod("build").invoke(builder);
        Object shot = invokeCaptureDisplay(capCls, argsCls, captureArgs);
        if (shot == null) {
            return null;
        }
        HardwareBuffer hb = null;
        Bitmap hwBmp = null;
        try {
            hb = (HardwareBuffer) shot.getClass().getMethod("getHardwareBuffer").invoke(shot);
            if (hb == null) {
                return null;
            }
            ColorSpace cs = null;
            try {
                cs = (ColorSpace) shot.getClass().getMethod("getColorSpace").invoke(shot);
            } catch (NoSuchMethodException ignored) {}
            hwBmp = Bitmap.wrapHardwareBuffer(hb, cs);
            if (hwBmp == null) {
                return null;
            }
            return hwBmp.copy(Bitmap.Config.ARGB_8888, false);
        } finally {
            if (hwBmp != null) { hwBmp.recycle(); }
            if (hb != null) {
                try { hb.close(); } catch (Throwable ignored) {}
            }
        }
    }

    @TargetApi(29)
    private byte[] capturePrimarySurfaceControl(ShimLogic.SnapshotReq req, int displayW, int displayH,
                                                ShimLogic.SnapshotCapturePlan plan) {
        IBinder token = primaryPhysicalDisplayToken();
        if (token == null) {
            return null;
        }
        String[] classes = Build.VERSION.SDK_INT >= 34
                ? new String[]{"android.window.ScreenCapture", "android.view.SurfaceControl"}
                : new String[]{"android.view.SurfaceControl", "android.window.ScreenCapture"};
        for (String clsName : classes) {
            Bitmap swBmp = null;
            Bitmap fullBmp = null;
            Bitmap croppedBmp = null;
            Bitmap outBmp = null;
            try {
                Class<?> capCls = Class.forName(clsName);
                Class<?> argsCls = Class.forName(clsName + "$DisplayCaptureArgs");
                Class<?> builderCls = Class.forName(clsName + "$DisplayCaptureArgs$Builder");
                boolean hasSourceCrop = req.crop != null
                        && displayW > 0 && displayH > 0
                        && findMethod(builderCls, "setSourceCrop", Rect.class) != null;
                boolean gpuConfigured = hasSourceCrop || (req.crop == null && plan.scaled);
                Rect sourceCrop = hasSourceCrop
                        ? new Rect(req.crop.x, req.crop.y,
                                req.crop.x + req.crop.w, req.crop.y + req.crop.h)
                        : null;
                int reqW;
                int reqH;
                float reqScale;
                if (req.crop == null || hasSourceCrop) {
                    reqW = plan.targetW;
                    reqH = plan.targetH;
                    reqScale = plan.frameScale;
                } else {
                    reqW = displayW;
                    reqH = displayH;
                    reqScale = 1.0f;
                }

                swBmp = captureDisplayBitmap(capCls, argsCls, builderCls, token,
                        sourceCrop, reqW, reqH, reqScale);
                if (swBmp == null) {
                    continue;
                }

                if (req.crop == null || hasSourceCrop) {
                    if (plan.targetW > 0 && plan.targetH > 0) {
                        if (ShimLogic.isSnapshotBufferDimsValid(
                                swBmp.getWidth(), swBmp.getHeight(),
                                plan.targetW, plan.targetH, plan.scaled)) {
                            outBmp = maybeScaleBitmap(swBmp, req.maxSize);
                            return encodeBitmapResponse(outBmp, req.formatCode, req.quality);
                        }
                        Log.d("Snapshot GPU path " + clsName + " returned "
                                + swBmp.getWidth() + "x" + swBmp.getHeight()
                                + " expected " + plan.targetW + "x" + plan.targetH
                                + " (scaled=" + plan.scaled + ")");
                        swBmp.recycle();
                        swBmp = null;
                        if (!gpuConfigured || displayW <= 0 || displayH <= 0) {
                            continue;
                        }
                        fullBmp = captureDisplayBitmap(capCls, argsCls, builderCls, token,
                                null, displayW, displayH, 1.0f);
                        if (fullBmp == null) {
                            continue;
                        }
                    } else {
                        if (swBmp.getWidth() <= 0 || swBmp.getHeight() <= 0) {
                            continue;
                        }
                        outBmp = maybeScaleBitmap(swBmp, req.maxSize);
                        return encodeBitmapResponse(outBmp, req.formatCode, req.quality);
                    }
                } else {
                    fullBmp = swBmp;
                    swBmp = null;
                }

                if (displayW > 0 && displayH > 0
                        && !ShimLogic.isSnapshotBufferDimsValid(
                                fullBmp.getWidth(), fullBmp.getHeight(),
                                displayW, displayH, false)) {
                    Log.d("Snapshot uncropped fallback " + clsName + " returned "
                            + fullBmp.getWidth() + "x" + fullBmp.getHeight()
                            + " expected " + displayW + "x" + displayH);
                    continue;
                }
                if (req.crop != null) {
                    ShimLogic.validateCropBounds(req.crop, fullBmp.getWidth(), fullBmp.getHeight());
                    croppedBmp = Bitmap.createBitmap(
                            fullBmp, req.crop.x, req.crop.y, req.crop.w, req.crop.h);
                } else {
                    croppedBmp = fullBmp;
                }
                outBmp = maybeScaleBitmap(croppedBmp, req.maxSize);
                if (plan.targetW > 0 && plan.targetH > 0
                        && !ShimLogic.isSnapshotBufferDimsValid(
                                outBmp.getWidth(), outBmp.getHeight(),
                                plan.targetW, plan.targetH, false)) {
                    Log.d("Snapshot CPU fallback " + clsName + " produced "
                            + outBmp.getWidth() + "x" + outBmp.getHeight()
                            + " expected " + plan.targetW + "x" + plan.targetH);
                    continue;
                }
                return encodeBitmapResponse(outBmp, req.formatCode, req.quality);
            } catch (IllegalArgumentException e) {
                throw e;
            } catch (Throwable t) {
                Throwable cause = (t instanceof InvocationTargetException && t.getCause() != null)
                        ? t.getCause() : t;
                Log.d("Snapshot fast path " + clsName + " unavailable: " + cause.getMessage());
            } finally {
                if (outBmp != null && outBmp != croppedBmp && outBmp != fullBmp && outBmp != swBmp) {
                    outBmp.recycle();
                }
                if (croppedBmp != null && croppedBmp != fullBmp && croppedBmp != swBmp) {
                    croppedBmp.recycle();
                }
                if (fullBmp != null && fullBmp != swBmp) {
                    fullBmp.recycle();
                }
                if (swBmp != null) {
                    swBmp.recycle();
                }
            }
        }
        return null;
    }

    private static Object invokeCaptureDisplay(Class<?> capCls, Class<?> argsCls, Object captureArgs)
            throws ReflectiveOperationException {
        try {
            return capCls.getMethod("captureDisplay", argsCls).invoke(null, captureArgs);
        } catch (NoSuchMethodException ignored) {
            // API 34+ / 15 QPR2+ 2-arg ScreenCapture.captureDisplay(args, syncListener)
            Class<?> listenerCls = Class.forName(capCls.getName() + "$ScreenCaptureListener");
            Object syncListener = capCls.getMethod("createSyncCaptureListener").invoke(null);
            capCls.getMethod("captureDisplay", argsCls, listenerCls).invoke(null, captureArgs, syncListener);
            return syncListener.getClass().getMethod("getBuffer").invoke(syncListener);
        }
    }

    private static IBinder primaryPhysicalDisplayToken() {
        boolean useDc = Build.VERSION.SDK_INT >= 34 && !BinderShim.SurfaceControl.hasPhysicalIds();
        long[] ids = useDc
                ? BinderShim.DisplayControl.getPhysicalDisplayIds()
                : BinderShim.SurfaceControl.getPhysicalDisplayIds();
        if (ids != null && ids.length > 0) {
            IBinder tok = useDc
                    ? BinderShim.DisplayControl.getPhysicalDisplayToken(ids[0])
                    : BinderShim.SurfaceControl.getPhysicalDisplayToken(ids[0]);
            if (tok != null) {
                return tok;
            }
        }
        return BinderShim.SurfaceControl.getBuiltInDisplay();
    }

    private byte[] captureViaVirtualDisplay(ShimLogic.SnapshotReq req, int displayW, int displayH,
                                            int outW, int outH) {
        if (req.crop != null) {
            ShimLogic.validateCropBounds(req.crop, displayW, displayH);
        }
        int captureW = (req.crop != null) ? displayW : outW;
        int captureH = (req.crop != null) ? displayH : outH;
        synchronized (snapLock) {
            if (closed) {
                throw new IllegalStateException("daemon shutting down");
            }
            Handler handler = getSnapHandlerLocked();
            ImageReader reader = null;
            VirtualDisplay vd = null;
            Image image = null;
            Bitmap bmp = null;
            Bitmap croppedBmp = null;
            Bitmap outBmp = null;
            try {
                reader = ImageReader.newInstance(captureW, captureH, PixelFormat.RGBA_8888, 2);
                CountDownLatch latch = new CountDownLatch(1);
                reader.setOnImageAvailableListener(r -> latch.countDown(), handler);
                vd = BinderShim.displayManager().createVirtualDisplay(
                        "hyd-snap", captureW, captureH, req.displayId, reader.getSurface());
                if (vd == null) {
                    throw new IllegalStateException("createVirtualDisplay returned null");
                }
                long deadlineMs = SystemClock.elapsedRealtime() + SNAP_FALLBACK_TIMEOUT_MS;
                while (image == null) {
                    long rem = deadlineMs - SystemClock.elapsedRealtime();
                    if (rem <= 0L) {
                        break;
                    }
                    try {
                        latch.await(Math.min(rem, 250L), TimeUnit.MILLISECONDS);
                    } catch (InterruptedException e) {
                        Thread.currentThread().interrupt();
                        throw new IllegalStateException("snapshot wait interrupted");
                    }
                    image = reader.acquireLatestImage();
                }
                if (image == null) {
                    throw new IllegalStateException("snapshot timed out waiting for virtual display frame");
                }
                bmp = rgbaImageToBitmap(image, captureW, captureH);
                if (req.crop != null) {
                    ShimLogic.validateCropBounds(req.crop, bmp.getWidth(), bmp.getHeight());
                    croppedBmp = Bitmap.createBitmap(bmp, req.crop.x, req.crop.y, req.crop.w, req.crop.h);
                    outBmp = maybeScaleBitmap(croppedBmp, req.maxSize);
                } else {
                    croppedBmp = bmp;
                    outBmp = maybeScaleBitmap(bmp, req.maxSize);
                }
                return encodeBitmapResponse(outBmp, req.formatCode, req.quality);
            } catch (RuntimeException e) {
                throw e;
            } catch (Exception e) {
                throw new IllegalStateException("virtual display snapshot failed: " + e.getMessage(), e);
            } finally {
                if (outBmp != null && outBmp != croppedBmp && outBmp != bmp) { outBmp.recycle(); }
                if (croppedBmp != null && croppedBmp != bmp) { croppedBmp.recycle(); }
                if (bmp != null) { bmp.recycle(); }
                if (image != null) {
                    try { image.close(); } catch (Throwable ignored) {}
                }
                if (vd != null) {
                    try { vd.release(); } catch (Throwable ignored) {}
                }
                if (reader != null) {
                    try { reader.close(); } catch (Throwable ignored) {}
                }
            }
        }
    }

    private Handler getSnapHandlerLocked() {
        if (snapThread == null || !snapThread.isAlive()) {
            snapThread = new HandlerThread("hyd-snap-vd");
            snapThread.start();
            snapHandler = new Handler(snapThread.getLooper());
        }
        return snapHandler;
    }

    private static Bitmap rgbaImageToBitmap(Image image, int reqW, int reqH) {
        Image.Plane[] planes = image.getPlanes();
        if (planes == null || planes.length == 0) {
            throw new IllegalStateException("snapshot image has no planes");
        }
        int w = Math.min(reqW, image.getWidth());
        int h = Math.min(reqH, image.getHeight());
        if (w <= 0 || h <= 0) {
            throw new IllegalStateException("snapshot image has empty bounds");
        }
        Image.Plane plane = planes[0];
        ByteBuffer buf = plane.getBuffer();
        int pixelStride = plane.getPixelStride();
        int rowStride = plane.getRowStride();
        if (pixelStride < 4 || rowStride < pixelStride * w) {
            throw new IllegalStateException("invalid RGBA image stride");
        }
        buf.rewind();
        Bitmap bmp = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
        if (pixelStride == 4 && rowStride == w * 4 && w == image.getWidth() && h == image.getHeight()) {
            bmp.copyPixelsFromBuffer(buf);
            return bmp;
        }
        int[] argb = new int[w * h];
        byte[] rowBytes = new byte[rowStride];
        int basePos = buf.position();
        for (int y = 0; y < h; y++) {
            int rowPos = basePos + y * rowStride;
            int toRead = Math.min(rowStride, buf.limit() - rowPos);
            if (toRead < (w - 1) * pixelStride + 4) {
                bmp.recycle();
                throw new IllegalStateException("truncated RGBA image buffer at row " + y);
            }
            buf.position(rowPos);
            buf.get(rowBytes, 0, toRead);
            int dstRow = y * w;
            for (int x = 0; x < w; x++) {
                int off = x * pixelStride;
                int r = rowBytes[off] & 0xFF;
                int g = rowBytes[off + 1] & 0xFF;
                int b = rowBytes[off + 2] & 0xFF;
                int a = rowBytes[off + 3] & 0xFF;
                argb[dstRow + x] = (a << 24) | (r << 16) | (g << 8) | b;
            }
        }
        bmp.setPixels(argb, 0, w, 0, 0, w, h);
        return bmp;
    }

    private static Bitmap maybeScaleBitmap(Bitmap src, int maxSize) {
        if (maxSize <= 0) {
            return src;
        }
        int[] scaled = ShimLogic.computeScaledSize(src.getWidth(), src.getHeight(), maxSize);
        if (scaled[0] == src.getWidth() && scaled[1] == src.getHeight()) {
            return src;
        }
        return Bitmap.createScaledBitmap(src, scaled[0], scaled[1], true);
    }

    private static byte[] encodeBitmapResponse(Bitmap bmp, int formatCode, int quality) {
        int outFormat = formatCode;
        if (formatCode == ShimLogic.HYD1_SNAP_FMT_RGBA) {
            int w = bmp.getWidth();
            int h = bmp.getHeight();
            long byteCount = (long) w * (long) h * 4L;
            if (byteCount > 0L
                    && byteCount <= ShimLogic.HYD1_MAX_RPC_BODY_LEN - ShimLogic.HYD1_SNAP_HEADER_LEN
                    && bmp.getRowBytes() == w * 4) {
                ByteBuffer bb = ByteBuffer.allocate((int) byteCount);
                bmp.copyPixelsToBuffer(bb);
                return ShimLogic.encodeSnapshotResponse(w, h, ShimLogic.HYD1_SNAP_FMT_RGBA, bb.array());
            }
            // Fall back cleanly to compressed PNG when raw RGBA would exceed the HYD1 frame budget.
            outFormat = ShimLogic.HYD1_SNAP_FMT_PNG;
        }
        if (outFormat == ShimLogic.HYD1_SNAP_FMT_PNG) {
            int w = bmp.getWidth();
            int h = bmp.getHeight();
            long byteCount = (long) w * (long) h * 4L;
            ColorSpace cs = Build.VERSION.SDK_INT >= 26 ? bmp.getColorSpace() : null;
            boolean isSrgb = cs == null || cs.isSrgb();
            if (isSrgb
                    && byteCount > 0L
                    && byteCount <= Integer.MAX_VALUE
                    && bmp.getConfig() == Bitmap.Config.ARGB_8888
                    && bmp.getRowBytes() == w * 4) {
                ByteBuffer bb = ByteBuffer.allocate((int) byteCount);
                bmp.copyPixelsToBuffer(bb);
                boolean premultiplied = bmp.hasAlpha() && bmp.isPremultiplied();
                byte[] fastPng = NativeBridge.nativeEncodePngRgba(bb.array(), w, h, premultiplied);
                if (fastPng != null && fastPng.length > 0) {
                    return ShimLogic.encodeSnapshotResponse(w, h, ShimLogic.HYD1_SNAP_FMT_PNG, fastPng);
                }
            }
        }
        Bitmap.CompressFormat fmt;
        int q;
        if (outFormat == ShimLogic.HYD1_SNAP_FMT_JPEG) {
            fmt = Bitmap.CompressFormat.JPEG;
            q = quality;
        } else if (outFormat == ShimLogic.HYD1_SNAP_FMT_WEBP) {
            fmt = webpCompressFormat();
            q = quality;
        } else {
            fmt = Bitmap.CompressFormat.PNG;
            q = 100;
        }
        ByteArrayOutputStream baos = new ByteArrayOutputStream(65536);
        if (!bmp.compress(fmt, q, baos)) {
            throw new IllegalStateException("Bitmap.compress failed");
        }
        return ShimLogic.encodeSnapshotResponse(bmp.getWidth(), bmp.getHeight(), outFormat, baos.toByteArray());
    }

    @SuppressWarnings("deprecation")
    private static Bitmap.CompressFormat webpCompressFormat() {
        return Build.VERSION.SDK_INT >= 30
                ? Bitmap.CompressFormat.WEBP_LOSSY
                : Bitmap.CompressFormat.WEBP;
    }

    // ---------- HYD1_RPC_UI_TREE (11) ----------

    private static final int UI_TREE_ENVELOPE_RESERVE_BYTES = 256;

    private static final class UiDumpState {
        int nodeCount;
        int utf8Bytes = UI_TREE_ENVELOPE_RESERVE_BYTES;
        boolean truncated;
        final Rect bounds = new Rect();
    }

    private RpcOutcome handleUiTree(ShimLogic.UiTreeReq req) {
        BinderShim.DisplayInfo info = BinderShim.displayManager().getDisplayInfo(req.displayId);
        int width = info != null ? info.width : 0;
        int height = info != null ? info.height : 0;

        synchronized (uiAutoLock) {
            if (closed) {
                return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, "daemon shutting down");
            }
            if (uiAutoHandler != null) {
                uiAutoHandler.removeCallbacks(uiAutoIdleTask);
            }
            try {
                for (int attempt = 0; attempt < 2; attempt++) {
                    boolean fresh = ensureUiAutomationLocked();
                    List<AccessibilityNodeInfo> roots = null;
                    try {
                        roots = collectRootsLocked(uiAutomation, req.displayId);
                        if (fresh && roots.isEmpty()) {
                            SystemClock.sleep(UI_AUTO_INITIAL_RETRY_SLEEP_MS);
                            roots = collectRootsLocked(uiAutomation, req.displayId);
                        }
                        String json = serializeUiTree(req, width, height, roots);
                        return RpcOutcome.okJson(json);
                    } catch (IllegalStateException | DeadObjectException e) {
                        disconnectUiAutomationLocked();
                        if (attempt == 1) {
                            throw new IllegalStateException("UiAutomation failed after reconnect: " + e.getMessage(), e);
                        }
                    } catch (RuntimeException e) {
                        if (e.getCause() instanceof DeadObjectException) {
                            disconnectUiAutomationLocked();
                            if (attempt == 1) {
                                throw e;
                            }
                        } else {
                            throw e;
                        }
                    } finally {
                        if (roots != null) {
                            for (AccessibilityNodeInfo r : roots) {
                                recycleQuietly(r);
                            }
                        }
                    }
                }
            } finally {
                if (!closed && uiAutomation != null && uiAutoHandler != null) {
                    uiAutoHandler.postDelayed(uiAutoIdleTask, UI_AUTO_IDLE_DISCONNECT_MS);
                }
            }
        }
        return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, "ui_tree unavailable");
    }

    private boolean ensureUiAutomationLocked() {
        if (uiAutomation != null) {
            return false;
        }
        try {
            if (uiAutoThread == null || !uiAutoThread.isAlive()) {
                uiAutoThread = new HandlerThread("hyd-uiauto");
                uiAutoThread.start();
                uiAutoHandler = new Handler(uiAutoThread.getLooper());
            } else if (uiAutoHandler == null) {
                uiAutoHandler = new Handler(uiAutoThread.getLooper());
            }
            Class<?> connCls = Class.forName("android.app.UiAutomationConnection");
            Class<?> ifaceCls = Class.forName("android.app.IUiAutomationConnection");
            Object conn = connCls.getDeclaredConstructor().newInstance();
            Constructor<UiAutomation> ctor = UiAutomation.class.getDeclaredConstructor(Looper.class, ifaceCls);
            ctor.setAccessible(true);
            UiAutomation uia = ctor.newInstance(uiAutoThread.getLooper(), conn);
            try {
                Method connectFlag = UiAutomation.class.getMethod("connect", int.class);
                connectFlag.invoke(uia, UiAutomation.FLAG_DONT_SUPPRESS_ACCESSIBILITY_SERVICES);
            } catch (NoSuchMethodException e) {
                UiAutomation.class.getMethod("connect").invoke(uia);
            }
            uiAutomation = uia;
            return true;
        } catch (ReflectiveOperationException e) {
            Throwable cause = (e instanceof InvocationTargetException && e.getCause() != null)
                    ? e.getCause() : e;
            throw new IllegalStateException("failed to initialize UiAutomation: " + cause.getMessage(), cause);
        }
    }

    private void disconnectUiAutomationLocked() {
        UiAutomation uia = uiAutomation;
        uiAutomation = null;
        if (uia != null) {
            try {
                UiAutomation.class.getMethod("disconnect").invoke(uia);
            } catch (Throwable ignored) {}
        }
    }

    private static List<AccessibilityNodeInfo> collectRootsLocked(UiAutomation uia, int displayId)
            throws DeadObjectException {
        List<AccessibilityNodeInfo> roots = new ArrayList<>();
        SparseArray<List<AccessibilityWindowInfo>> byDisplay = null;
        int dispIdx = 0;
        int dispWinIdx = 0;
        List<AccessibilityWindowInfo> windows = null;
        int winIdx = 0;
        List<AccessibilityWindowInfo> all = null;
        int allIdx = 0;
        try {
            if (Build.VERSION.SDK_INT >= 30) {
                byDisplay = uia.getWindowsOnAllDisplays();
                if (byDisplay != null) {
                    windows = byDisplay.get(displayId);
                    while (dispIdx < byDisplay.size()) {
                        if (byDisplay.keyAt(dispIdx) == displayId) {
                            dispIdx++;
                            dispWinIdx = 0;
                            continue;
                        }
                        List<AccessibilityWindowInfo> other = byDisplay.valueAt(dispIdx);
                        if (other != null) {
                            while (dispWinIdx < other.size()) {
                                AccessibilityWindowInfo w = other.get(dispWinIdx++);
                                if (w != null) {
                                    recycleQuietly(w);
                                }
                            }
                        }
                        dispIdx++;
                        dispWinIdx = 0;
                    }
                    byDisplay = null;
                }
            }
            if (windows == null) {
                all = uia.getWindows();
                if (all != null) {
                    windows = new ArrayList<>();
                    while (allIdx < all.size()) {
                        AccessibilityWindowInfo w = all.get(allIdx);
                        if (w == null) {
                            allIdx++;
                            continue;
                        }
                        int wDisplay = Build.VERSION.SDK_INT >= 30 ? w.getDisplayId() : 0;
                        if (wDisplay == displayId) {
                            windows.add(w);
                        } else {
                            recycleQuietly(w);
                        }
                        allIdx++;
                    }
                    all = null;
                }
            }
            if (windows != null) {
                while (winIdx < windows.size()) {
                    AccessibilityWindowInfo w = windows.get(winIdx++);
                    if (w == null) { continue; }
                    try {
                        AccessibilityNodeInfo root = w.getRoot();
                        if (root != null) {
                            roots.add(root);
                        }
                    } finally {
                        recycleQuietly(w);
                    }
                }
                windows = null;
            }
            if (roots.isEmpty() && displayId == 0) {
                AccessibilityNodeInfo active = uia.getRootInActiveWindow();
                if (active != null) {
                    roots.add(active);
                }
            }
            return roots;
        } catch (Throwable t) {
            for (AccessibilityNodeInfo r : roots) {
                if (r != null) {
                    recycleQuietly(r);
                }
            }
            roots.clear();
            if (windows != null) {
                recycleWindowsFrom(windows, winIdx);
            }
            if (all != null) {
                recycleWindowsFrom(all, allIdx);
            }
            if (byDisplay != null) {
                for (int i = dispIdx; i < byDisplay.size(); i++) {
                    if (byDisplay.keyAt(i) == displayId) {
                        continue;
                    }
                    recycleWindowsFrom(byDisplay.valueAt(i), i == dispIdx ? dispWinIdx : 0);
                }
            }
            throw t;
        }
    }

    private static void recycleWindowsFrom(List<AccessibilityWindowInfo> list, int startIdx) {
        if (list == null) {
            return;
        }
        for (int i = startIdx; i < list.size(); i++) {
            AccessibilityWindowInfo w = list.get(i);
            if (w != null) {
                recycleQuietly(w);
            }
        }
    }

    private static String serializeUiTree(ShimLogic.UiTreeReq req, int width, int height,
                                          List<AccessibilityNodeInfo> roots) {
        UiDumpState state = new UiDumpState();
        StringBuilder rootsJson = new StringBuilder(1024);
        boolean wroteRoot = false;
        for (AccessibilityNodeInfo root : roots) {
            if (root == null) { continue; }
            if (state.nodeCount >= req.maxNodes || state.utf8Bytes >= UI_TREE_MAX_BYTES) {
                state.truncated = true;
                break;
            }
            if (appendUiNode(rootsJson, root, 0, req, state, wroteRoot)) {
                wroteRoot = true;
            }
        }
        StringBuilder sb = new StringBuilder(rootsJson.length() + 128);
        sb.append("{\"display_id\":").append(req.displayId)
          .append(",\"width\":").append(width)
          .append(",\"height\":").append(height)
          .append(",\"node_count\":").append(state.nodeCount)
          .append(",\"truncated\":").append(state.truncated)
          .append(",\"roots\":[").append(rootsJson).append("]}");
        return sb.toString();
    }

    private static boolean appendUiNode(StringBuilder sb, AccessibilityNodeInfo node, int depth,
                                        ShimLogic.UiTreeReq req, UiDumpState state, boolean needComma) {
        if (state.nodeCount >= req.maxNodes || state.utf8Bytes >= UI_TREE_MAX_BYTES) {
            state.truncated = true;
            return false;
        }
        if (!req.includeInvisible && !node.isVisibleToUser()) {
            return false;
        }
        node.getBoundsInScreen(state.bounds);
        StringBuilder prefix = new StringBuilder(256);
        if (needComma) {
            prefix.append(',');
        }
        prefix.append("{\"class\":\"").append(ShimLogic.escapeJsonString(seqToString(node.getClassName())))
              .append("\",\"package\":\"").append(ShimLogic.escapeJsonString(seqToString(node.getPackageName())))
              .append("\",\"text\":\"").append(ShimLogic.escapeJsonString(seqToString(node.getText())))
              .append("\",\"content_desc\":\"").append(ShimLogic.escapeJsonString(seqToString(node.getContentDescription())))
              .append("\",\"resource_id\":\"").append(ShimLogic.escapeJsonString(seqToString(node.getViewIdResourceName())))
              .append("\",\"bounds\":[").append(state.bounds.left).append(',').append(state.bounds.top)
              .append(',').append(state.bounds.right).append(',').append(state.bounds.bottom)
              .append("],\"clickable\":").append(node.isClickable())
              .append(",\"scrollable\":").append(node.isScrollable())
              .append(",\"enabled\":").append(node.isEnabled())
              .append(",\"focused\":").append(node.isFocused())
              .append(",\"selected\":").append(node.isSelected())
              .append(",\"checked\":").append(node.isChecked())
              .append(",\"editable\":").append(node.isEditable())
              .append(",\"children\":[");
        String prefixStr = prefix.toString();
        // Reserve exact UTF-8 bytes for this node's prefix, its closing "]}", and all open ancestor "]}".
        int nodeBytes = prefixStr.getBytes(StandardCharsets.UTF_8).length + 2;
        int ancestorCloseReserve = depth * 2;
        if (state.utf8Bytes + nodeBytes + ancestorCloseReserve > UI_TREE_MAX_BYTES) {
            state.truncated = true;
            return false;
        }
        state.nodeCount++;
        state.utf8Bytes += nodeBytes;
        sb.append(prefixStr);
        int childCount = node.getChildCount();
        if (childCount > 0) {
            if (depth + 1 >= req.maxDepth) {
                state.truncated = true;
            } else {
                boolean wroteChild = false;
                for (int i = 0; i < childCount; i++) {
                    if (state.nodeCount >= req.maxNodes || state.utf8Bytes + (depth + 1) * 2 >= UI_TREE_MAX_BYTES) {
                        state.truncated = true;
                        break;
                    }
                    AccessibilityNodeInfo child = node.getChild(i);
                    if (child == null) { continue; }
                    try {
                        if (appendUiNode(sb, child, depth + 1, req, state, wroteChild)) {
                            wroteChild = true;
                        }
                    } finally {
                        recycleQuietly(child);
                    }
                }
            }
        }
        sb.append("]}");
        return true;
    }

    private static String seqToString(CharSequence cs) {
        return cs != null ? cs.toString() : "";
    }

    @SuppressWarnings("deprecation")
    private static void recycleQuietly(AccessibilityNodeInfo node) {
        try { node.recycle(); } catch (Throwable ignored) {}
    }

    @SuppressWarnings("deprecation")
    private static void recycleQuietly(AccessibilityWindowInfo window) {
        try { window.recycle(); } catch (Throwable ignored) {}
    }

    // ---------- HYD1_RPC_INPUT (12) ----------

    private RpcOutcome handleInput(ShimLogic.InputReq req) {
        synchronized (inputLock) {
            switch (req.kind) {
                case "tap": {
                    long downTime = SystemClock.uptimeMillis();
                    if (!injectTouch(downTime, downTime, MotionEvent.ACTION_DOWN, req.x, req.y, req.displayId)) {
                        return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, "injectInputEvent rejected by Android");
                    }
                    if (!injectTouch(downTime, SystemClock.uptimeMillis(), MotionEvent.ACTION_UP, req.x, req.y, req.displayId)) {
                        return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, "injectInputEvent rejected by Android");
                    }
                    return RpcOutcome.okJson("{\"ok\":true}");
                }
                case "swipe": {
                    if (closed || Thread.currentThread().isInterrupted()) {
                        return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, "daemon shutting down");
                    }
                    long startMs = SystemClock.uptimeMillis();
                    int steps = Math.max(1, (req.durationMs + 15) / 16);
                    if (!injectTouch(startMs, startMs, MotionEvent.ACTION_DOWN, req.x1, req.y1, req.displayId)) {
                        return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, "injectInputEvent rejected by Android");
                    }
                    boolean sentUp = false;
                    boolean aborted = false;
                    float lastX = req.x1;
                    float lastY = req.y1;
                    try {
                        for (int i = 1; i <= steps; i++) {
                            if (closed || Thread.currentThread().isInterrupted()) {
                                aborted = true;
                                break;
                            }
                            long targetMs = startMs + ((long) req.durationMs * i) / steps;
                            synchronized (swipeCancelLock) {
                                while (!closed && !Thread.currentThread().isInterrupted()) {
                                    long waitMs = targetMs - SystemClock.uptimeMillis();
                                    if (waitMs <= 0L) {
                                        break;
                                    }
                                    try {
                                        swipeCancelLock.wait(Math.min(waitMs, 25L));
                                    } catch (InterruptedException e) {
                                        Thread.currentThread().interrupt();
                                        aborted = true;
                                        break;
                                    }
                                }
                            }
                            if (aborted || closed || Thread.currentThread().isInterrupted()) {
                                aborted = true;
                                break;
                            }
                            float frac = (float) i / (float) steps;
                            float x = req.x1 + (req.x2 - req.x1) * frac;
                            float y = req.y1 + (req.y2 - req.y1) * frac;
                            lastX = x;
                            lastY = y;
                            int action = (i == steps) ? MotionEvent.ACTION_UP : MotionEvent.ACTION_MOVE;
                            if (!injectTouch(startMs, SystemClock.uptimeMillis(), action, x, y, req.displayId)) {
                                return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED,
                                        "injectInputEvent rejected by Android");
                            }
                            if (i == steps) {
                                sentUp = true;
                            }
                        }
                    } finally {
                        if (!sentUp) {
                            injectTouch(startMs, SystemClock.uptimeMillis(), MotionEvent.ACTION_UP,
                                    lastX, lastY, req.displayId);
                        }
                    }
                    if (aborted) {
                        return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, "daemon shutting down");
                    }
                    return RpcOutcome.okJson("{\"ok\":true}");
                }
                case "key": {
                    if (!BinderShim.pressReleaseKey(req.keycode, req.displayId, BinderShim.INJECT_ASYNC)) {
                        return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, "injectInputEvent rejected by Android");
                    }
                    return RpcOutcome.okJson("{\"ok\":true}");
                }
                case "text": {
                    if (charMap == null) {
                        charMap = KeyCharacterMap.load(KeyCharacterMap.VIRTUAL_KEYBOARD);
                    }
                    KeyEvent[] events = charMap.getEvents(req.text.toCharArray());
                    if (events == null || events.length == 0) {
                        return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, "unmappable character in text");
                    }
                    for (KeyEvent ev : events) {
                        if (ev == null) {
                            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, "unmappable character in text");
                        }
                        if (!BinderShim.injectEvent(ev, req.displayId, BinderShim.INJECT_ASYNC)) {
                            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED,
                                    "injectInputEvent rejected by Android");
                        }
                    }
                    return RpcOutcome.okJson("{\"ok\":true}");
                }
                default:
                    return RpcOutcome.err(ShimLogic.HYD1_ERR_INVALID_CONFIG, "unsupported input kind: " + req.kind);
            }
        }
    }

    private static boolean injectTouch(long downTime, long eventTime, int action, float x, float y, int displayId) {
        MotionEvent ev = MotionEvent.obtain(downTime, eventTime, action, x, y, 0);
        try {
            ev.setSource(InputDevice.SOURCE_TOUCHSCREEN);
            return BinderShim.injectEvent(ev, displayId, BinderShim.INJECT_ASYNC);
        } finally {
            ev.recycle();
        }
    }

    // ---------- HYD1_RPC_OPEN_URL (13) ----------

    private RpcOutcome handleOpenUrl(ShimLogic.OpenUrlReq req) {
        String redacted = ShimLogic.redactUrl(req.url);
        try {
            Intent intent = new Intent(Intent.ACTION_VIEW, Uri.parse(req.url));
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            ActivityOptions opts = ActivityOptions.makeBasic();
            opts.setLaunchDisplayId(req.displayId);
            int rc = BinderShim.activityManager().startActivityWithResult(intent, opts.toBundle());
            if (rc >= 0) {
                return RpcOutcome.okJson("{\"ok\":true,\"result_code\":" + rc + "}");
            }
            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED,
                    "startActivity failed for " + redacted + " (rc=" + rc + ")");
        } catch (Throwable t) {
            String msg = t.getMessage();
            if (msg != null && !req.url.equals(redacted)) {
                msg = msg.replace(req.url, redacted);
            }
            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED,
                    "open_url failed for " + redacted + (msg != null && !msg.isEmpty() ? ": " + msg : ""));
        }
    }

    // ---------- HYD1_RPC_LAUNCH_APP (14) ----------

    private RpcOutcome handleLaunchApp(ShimLogic.LaunchAppReq req) {
        PackageManager pkgMgr = FakeContext.get().getPackageManager();
        Intent launch = pkgMgr.getLaunchIntentForPackage(req.pkg);
        if (launch == null) {
            launch = pkgMgr.getLeanbackLaunchIntentForPackage(req.pkg);
        }
        if (launch == null) {
            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED,
                    "app not found or not launchable: " + req.pkg);
        }
        launch.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        ActivityOptions opts = ActivityOptions.makeBasic();
        opts.setLaunchDisplayId(req.displayId);
        if (req.forceStop) {
            if (!BinderShim.activityManager().forceStopPackageChecked(req.pkg)) {
                return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED,
                        "force-stop failed for " + req.pkg);
            }
        }
        try {
            int rc = BinderShim.activityManager().startActivityWithResult(launch, opts.toBundle());
            if (rc >= 0) {
                return RpcOutcome.okJson("{\"ok\":true,\"package\":\""
                        + ShimLogic.escapeJsonString(req.pkg) + "\",\"result_code\":" + rc + "}");
            }
            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED,
                    "startActivity failed for " + req.pkg + " (rc=" + rc + ")");
        } catch (Throwable t) {
            String msg = t.getMessage();
            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED,
                    "launch_app failed for " + req.pkg + (msg != null && !msg.isEmpty() ? ": " + msg : ""));
        }
    }

    // ---------- HYD1_RPC_DEVICE_INFO (15) ----------

    private RpcOutcome handleDeviceInfo() {
        String abi = (Build.SUPPORTED_ABIS != null && Build.SUPPORTED_ABIS.length > 0
                && Build.SUPPORTED_ABIS[0] != null) ? Build.SUPPORTED_ABIS[0] : "";
        boolean screenOn = false;
        try {
            screenOn = BinderShim.powerManager().isScreenOn(0);
        } catch (Throwable ignored) {}

        int batteryPct = -1;
        boolean batteryCharging = false;
        int[] battery = readBatteryInfo();
        batteryPct = battery[0];
        batteryCharging = battery[1] != 0;

        String foregroundApp = queryForegroundPackage();
        long uptimeMs = SystemClock.elapsedRealtime();

        StringBuilder sb = new StringBuilder(512);
        sb.append("{\"model\":\"").append(ShimLogic.escapeJsonString(Build.MODEL))
          .append("\",\"manufacturer\":\"").append(ShimLogic.escapeJsonString(Build.MANUFACTURER))
          .append("\",\"brand\":\"").append(ShimLogic.escapeJsonString(Build.BRAND))
          .append("\",\"sdk\":").append(Build.VERSION.SDK_INT)
          .append(",\"release\":\"").append(ShimLogic.escapeJsonString(Build.VERSION.RELEASE))
          .append("\",\"abi\":\"").append(ShimLogic.escapeJsonString(abi))
          .append("\",\"screen_on\":").append(screenOn)
          .append(",\"battery_pct\":").append(batteryPct)
          .append(",\"battery_charging\":").append(batteryCharging)
          .append(",\"foreground_app\":\"").append(ShimLogic.escapeJsonString(foregroundApp))
          .append("\",\"uptime_ms\":").append(uptimeMs)
          .append(",\"displays\":[");
        try {
            int[] ids = BinderShim.displayManager().getDisplayIds();
            if (ids != null) {
                boolean wrote = false;
                for (int id : ids) {
                    BinderShim.DisplayInfo d = BinderShim.displayManager().getDisplayInfo(id);
                    if (d == null) { continue; }
                    if (wrote) { sb.append(','); }
                    wrote = true;
                    sb.append("{\"id\":").append(d.displayId)
                      .append(",\"width\":").append(d.width)
                      .append(",\"height\":").append(d.height)
                      .append(",\"dpi\":").append(d.dpi)
                      .append(",\"rotation\":").append(d.rotation)
                      .append(",\"name\":\"").append(ShimLogic.escapeJsonString(d.name)).append("\"}");
                }
            }
        } catch (Throwable ignored) {}
        sb.append("]}");
        return RpcOutcome.okJson(sb.toString());
    }

    private static int[] readBatteryInfo() {
        int pct = -1;
        boolean statusKnown = false;
        int charging = 0;
        try {
            Method getSvc = Class.forName("android.os.ServiceManager").getDeclaredMethod("getService", String.class);
            IBinder binder = (IBinder) getSvc.invoke(null, "batteryproperties");
            if (binder != null) {
                Object reg = Class.forName("android.os.IBatteryPropertiesRegistrar$Stub")
                        .getMethod("asInterface", IBinder.class).invoke(null, binder);
                Class<?> propCls = Class.forName("android.os.BatteryProperty");
                Method getProp = reg.getClass().getMethod("getProperty", int.class, propCls);
                Method getLong = propCls.getMethod("getLong");
                Object prop = propCls.getDeclaredConstructor().newInstance();
                Object rcCap = getProp.invoke(reg, BATTERY_PROP_CAPACITY, prop);
                if (rcCap instanceof Integer && ((Integer) rcCap) == 0) {
                    long val = (Long) getLong.invoke(prop);
                    if (val >= 0 && val <= 100) {
                        pct = (int) val;
                    }
                }
                Object rcStat = getProp.invoke(reg, BATTERY_PROP_STATUS, prop);
                if (rcStat instanceof Integer && ((Integer) rcStat) == 0) {
                    long status = (Long) getLong.invoke(prop);
                    charging = (status == BatteryManager.BATTERY_STATUS_CHARGING
                            || status == BatteryManager.BATTERY_STATUS_FULL) ? 1 : 0;
                    statusKnown = true;
                }
            }
        } catch (Throwable ignored) {}

        if (pct < 0) {
            String rawCap = readSmallFile(SYSFS_BATTERY_CAPACITY);
            Integer parsed = ShimLogic.parseIntOrNull(rawCap);
            if (parsed != null && parsed >= 0 && parsed <= 100) {
                pct = parsed;
            }
        }
        if (!statusKnown) {
            String rawStat = readSmallFile(SYSFS_BATTERY_STATUS);
            if (rawStat != null) {
                String lower = rawStat.trim().toLowerCase(Locale.ROOT);
                charging = ("charging".equals(lower) || "full".equals(lower)) ? 1 : 0;
            }
        }
        return new int[]{pct, charging};
    }

    private static String readSmallFile(String path) {
        byte[] buf = new byte[128];
        try (FileInputStream in = new FileInputStream(path)) {
            int n = in.read(buf);
            if (n <= 0) {
                return null;
            }
            return new String(buf, 0, n, StandardCharsets.UTF_8).trim();
        } catch (IOException ignored) {
            return null;
        }
    }

    private static String queryForegroundPackage() {
        try {
            Method getSvc = Class.forName("android.os.ServiceManager").getDeclaredMethod("getService", String.class);
            IBinder atmBinder = (IBinder) getSvc.invoke(null, "activity_task");
            if (atmBinder != null) {
                Object atm = Class.forName("android.app.IActivityTaskManager$Stub")
                        .getMethod("asInterface", IBinder.class).invoke(null, atmBinder);
                String pkg = topTaskPackage(atm);
                if (!pkg.isEmpty()) {
                    return pkg;
                }
            }
        } catch (Throwable ignored) {}
        try {
            Object am = Class.forName("android.app.ActivityManagerNative")
                    .getDeclaredMethod("getDefault").invoke(null);
            if (am != null) {
                return topTaskPackage(am);
            }
        } catch (Throwable ignored) {}
        return "";
    }

    private static String topTaskPackage(Object mgr) {
        Object res = null;
        try {
            res = mgr.getClass().getMethod("getTasks", int.class).invoke(mgr, 1);
        } catch (NoSuchMethodException e1) {
            try {
                res = mgr.getClass().getMethod("getTasks", int.class, boolean.class, boolean.class)
                        .invoke(mgr, 1, false, false);
            } catch (NoSuchMethodException e2) {
                try {
                    res = mgr.getClass().getMethod("getTasks", int.class, boolean.class, boolean.class, int.class)
                            .invoke(mgr, 1, false, false, 0);
                } catch (Throwable ignored) {
                    return "";
                }
            } catch (Throwable ignored) {
                return "";
            }
        } catch (Throwable ignored) {
            return "";
        }
        if (!(res instanceof List<?>)) {
            return "";
        }
        List<?> tasks = (List<?>) res;
        if (tasks.isEmpty() || tasks.get(0) == null) {
            return "";
        }
        Object task = tasks.get(0);
        try {
            Field f = task.getClass().getField("topActivity");
            Object cn = f.get(task);
            if (cn instanceof ComponentName) {
                String pkg = ((ComponentName) cn).getPackageName();
                return pkg != null ? pkg : "";
            }
        } catch (Throwable ignored) {}
        return "";
    }
}
