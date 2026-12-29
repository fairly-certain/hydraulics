// SPDX-License-Identifier: Apache-2.0
package com.hydraulics.server;

import android.accessibilityservice.AccessibilityServiceInfo;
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
import android.os.Bundle;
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
import android.view.accessibility.AccessibilityEvent;
import android.view.accessibility.AccessibilityNodeInfo;
import android.view.accessibility.AccessibilityWindowInfo;
import java.io.BufferedReader;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicLong;
import java.util.concurrent.locks.ReentrantLock;
import java.util.function.BooleanSupplier;

/**
 * Thread-safe Android Binder RPC handlers for the resident {@code hydraulics-daemon}
 * (opcodes {@code 10..=18}): headless snapshot, ref-indexed/compact accessibility UI tree,
 * direct input injection, URL launch, app launch, device info, event-driven waits,
 * live semantic actions, and atomic multi-step batch macros.
 */
@SuppressLint("PrivateApi,BlockedPrivateApi,SoonBlockedPrivateApi,DiscouragedPrivateApi")
final class AgentRpcBridge {

    private static final long SNAP_FALLBACK_TIMEOUT_MS = 1500L;
    private static final long UI_AUTO_INITIAL_RETRY_SLEEP_MS = 50L;
    private static final long UI_AUTO_IDLE_DISCONNECT_MS = ShimLogic.UI_AUTO_IDLE_DISCONNECT_MS;
    private static final long CRASH_LOGCAT_JOIN_TIMEOUT_MS = 500L;
    private static final int UI_TREE_MAX_BYTES = 8 * 1024 * 1024;
    private static final int UI_TREE_MAX_VISITED_SAFETY = 50_000;
    private static final int UI_SEARCH_MAX_DEPTH = 60;
    private static final int UI_FINGERPRINT_MAX_NODES = 5_000;
    private static final int VISUAL_FINGERPRINT_MAX_SIZE = 64;
    private static final long VISUAL_CHANGE_POLL_MS = 200L;
    private static final int SCROLL_TO_SWIPE_DURATION_MS = 250;
    private static final int SCROLL_TO_SETTLE_QUIET_MS = 120;
    private static final int SCROLL_TO_SETTLE_TIMEOUT_MS = 600;
    private static final int ERROR_UI_MAX_NODES = 500;
    private static final int BATTERY_PROP_CAPACITY = 4;
    private static final int BATTERY_PROP_STATUS = 6;
    private static final String SYSFS_BATTERY_CAPACITY = "/sys/class/power_supply/battery/capacity";
    private static final String SYSFS_BATTERY_STATUS = "/sys/class/power_supply/battery/status";
    private static final String SYSFS_BATTERY_TEMP = "/sys/class/power_supply/battery/temp";
    private static final int PROC_READ_POLL_SLICE_MS = 25;
    private static final long PROC_JOIN_TIMEOUT_MS = 250L;
    private static final int PIDOF_TIMEOUT_CAP_MS = 500;
    private static final int PIDOF_MAX_BYTES = 1024;
    private static final int DUMPSYS_BATTERY_MAX_BYTES = 16384;
    private static final File DEV_NULL = new File("/dev/null");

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
    private final ShimLogic.UiAutoCoordinator<UiAutomation> uiAutoCoordinator =
            new ShimLogic.UiAutoCoordinator<>(
                    uiAutoLock,
                    ShimLogic.UI_AUTO_PREWARM_MAX_ATTEMPTS,
                    ShimLogic.UI_AUTO_PREWARM_BACKOFF_MS);
    private final Object snapLock = new Object();
    private final ShimLogic.SnapFreshnessTracker snapFreshness = new ShimLogic.SnapFreshnessTracker();
    private final Object inputLock = new Object();
    private final Object swipeCancelLock = new Object();
    private final Object crashLock = new Object();
    private final Object vdisplayLock = new Object();
    private final Map<Integer, ManagedVirtualDisplay> managedDisplays = new LinkedHashMap<>();
    private HandlerThread vdDrainThread;
    private Handler vdDrainHandler;
    private final Runnable vdSweepTask = this::sweepExpiredManagedDisplays;
    private final ReentrantLock mutationLock = new ReentrantLock(true);
    private final ShimLogic.SnapshotCache snapshotCache = new ShimLogic.SnapshotCache(ShimLogic.MAX_SNAPSHOT_CACHE);
    private final CopyOnWriteArrayList<AccessibilityWaiter> waitListeners = new CopyOnWriteArrayList<>();
    private final CopyOnWriteArrayList<EventStreamSession> eventStreams = new CopyOnWriteArrayList<>();
    private volatile boolean closed;
    private volatile SnapPoolSlot activeSnapSlot;

    private HandlerThread uiAutoThread;
    private Handler uiAutoHandler;
    private Thread uiAutoPrewarmThread;
    private final Runnable uiAutoIdleTask = () -> {
        synchronized (uiAutoLock) {
            uiAutoCoordinator.runIdleDisconnectLocked(this::disconnectUiAutomationQuietly);
        }
    };
    private HandlerThread snapThread;
    private Handler snapHandler;
    private SnapPoolSlot snapPoolSlot;
    private KeyCharacterMap charMap;
    private int crashSubscribers;
    private long crashGen;
    private Process crashProc;
    private Thread crashThread;

    static final class EventStreamSession implements AutoCloseable {
        final ShimLogic.StreamEventsReq req;
        final ShimLogic.EventStreamQueue queue;
        private final AgentRpcBridge owner;
        private final AtomicBoolean closed = new AtomicBoolean();
        private final AtomicLong seq = new AtomicLong();
        boolean holdsUiAuto;
        Object displayListener;
        boolean holdsCrash;

        EventStreamSession(AgentRpcBridge owner, ShimLogic.StreamEventsReq req) {
            this.owner = owner;
            this.req = req;
            this.queue = new ShimLogic.EventStreamQueue(req.maxQueue);
        }

        long nextSeq() {
            return seq.incrementAndGet();
        }

        long droppedCount() {
            return queue.droppedCount();
        }

        boolean isClosed() {
            return closed.get() || queue.isClosed();
        }

        ShimLogic.StreamEventItem pollWait(long timeoutMs) {
            return queue.pollWait(timeoutMs);
        }

        void emit(String kind, String pkg, String activity, String summary) {
            if (!isClosed() && req.wants(kind)) {
                queue.offer(System.currentTimeMillis(), kind, pkg, activity, summary);
            }
        }

        @Override
        public void close() {
            if (!closed.compareAndSet(false, true)) {
                return;
            }
            owner.closeEventStream(this);
        }
    }

    private final class SnapPoolSlot {
        final ShimLogic.SnapPoolSpec spec;
        final ShimLogic.SnapPoolSlotState state;
        final Handler handler;
        final ImageReader reader;
        final VirtualDisplay vd;
        final Object displayListener;
        final int width;
        final int height;
        final ShimLogic.SnapPoolSlotState.FrameSource frameSource;
        final ShimLogic.SnapPoolSlotState.SlotResources resources;
        Bitmap reusableBmp;
        ByteArrayOutputStream reusableBaos;
        Runnable idleTask;

        SnapPoolSlot(ShimLogic.SnapPoolSpec spec, long createdDisplayGen, Handler handler,
                     ImageReader reader, VirtualDisplay vd, Object displayListener, int byteLen) {
            this.spec = spec;
            this.state = new ShimLogic.SnapPoolSlotState(
                    snapFreshness, createdDisplayGen, byteLen, SystemClock.elapsedRealtime());
            this.handler = handler;
            this.reader = reader;
            this.vd = vd;
            this.displayListener = displayListener;
            this.width = spec.targetW;
            this.height = spec.targetH;
            this.frameSource = () -> {
                Image image;
                try {
                    image = reader.acquireLatestImage();
                } catch (IllegalStateException ignored) {
                    return null;
                }
                if (image == null) {
                    return null;
                }
                Image.Plane[] planes;
                ByteBuffer buf;
                int pixelStride;
                int rowStride;
                int imgW;
                int imgH;
                long imgTsNs;
                try {
                    imgW = image.getWidth();
                    imgH = image.getHeight();
                    imgTsNs = image.getTimestamp();
                    planes = image.getPlanes();
                    if (planes == null || planes.length == 0 || planes[0] == null) {
                        image.close();
                        return null;
                    }
                    buf = planes[0].getBuffer();
                    if (buf == null) {
                        image.close();
                        return null;
                    }
                    pixelStride = planes[0].getPixelStride();
                    rowStride = planes[0].getRowStride();
                } catch (Throwable t) {
                    Log.d("SnapPoolSlot frame acquire failed: " + t.getMessage());
                    try { image.close(); } catch (Throwable ignored) {}
                    return null;
                }
                final Image acquired = image;
                return new ShimLogic.SnapPoolSlotState.Frame() {
                    @Override
                    public int width() {
                        return imgW;
                    }

                    @Override
                    public int height() {
                        return imgH;
                    }

                    @Override
                    public long imageTsNs() {
                        return imgTsNs;
                    }

                    @Override
                    public void copyInto(byte[] dst) {
                        buf.rewind();
                        ShimLogic.SnapPoolPolicy.packRgbaRows(
                                buf, imgW, imgH, width, height, pixelStride, rowStride, dst);
                    }

                    @Override
                    public void close() {
                        try { acquired.close(); } catch (Throwable ignored) {}
                    }
                };
            };
            this.resources = new ShimLogic.SnapPoolSlotState.SlotResources() {
                @Override
                public void removeIdleCallback() {
                    if (handler != null && idleTask != null) {
                        handler.removeCallbacks(idleTask);
                    }
                }

                @Override
                public void unregisterDisplayListener() {
                    if (displayListener != null) {
                        try { BinderShim.displayManager().unregisterDisplayListener(displayListener); }
                        catch (Throwable ignored) {}
                    }
                }

                @Override
                public void releaseReaderAndDisplay() {
                    try { reader.setOnImageAvailableListener(null, null); } catch (Throwable ignored) {}
                    try { vd.release(); } catch (Throwable ignored) {}
                    try { reader.close(); } catch (Throwable ignored) {}
                }

                @Override
                public void releaseBuffers() {
                    if (reusableBmp != null) {
                        try { reusableBmp.recycle(); } catch (Throwable ignored) {}
                        reusableBmp = null;
                    }
                    reusableBaos = null;
                }
            };
        }

        void markClosedAndNotify() {
            state.markClosedAndNotify();
        }

        void drainLatestImage() {
            try {
                state.drainLatestImage(frameSource, width, height, System::nanoTime);
            } catch (Throwable t) {
                Log.d("SnapPoolSlot frame copy failed: " + t.getMessage());
            }
        }
    }

    private static final class AcquiredUi {
        final UiAutomation uia;
        final boolean fresh;

        AcquiredUi(UiAutomation uia, boolean fresh) {
            this.uia = uia;
            this.fresh = fresh;
        }
    }

    private static final class AccessibilityWaiter {
        final Object monitor = new Object();
        boolean eventSeen;
        boolean windowStateEventSeen;
        boolean visualRelevantEventSeen;
        long lastRelevantEventMs;
        String lastWindowStatePkg = "";
        String lastWindowStateCls = "";
        volatile boolean cancelled;

        AccessibilityWaiter(long startMs) {
            this.lastRelevantEventMs = startMs;
        }

        void resetIdleBase(long nowMs) {
            synchronized (monitor) {
                this.lastRelevantEventMs = nowMs;
            }
        }

        void clearEventFlags() {
            synchronized (monitor) {
                eventSeen = false;
                windowStateEventSeen = false;
                visualRelevantEventSeen = false;
            }
        }

        void onEvent(int eventType, String pkg, String cls, long nowMs) {
            synchronized (monitor) {
                eventSeen = true;
                if ((eventType & AccessibilityEvent.TYPE_WINDOW_STATE_CHANGED) != 0) {
                    windowStateEventSeen = true;
                    if (!pkg.isEmpty()) {
                        lastWindowStatePkg = pkg;
                    }
                    if (!cls.isEmpty()) {
                        lastWindowStateCls = cls;
                    }
                }
                if (isIdleRelevantEvent(eventType)) {
                    visualRelevantEventSeen = true;
                    lastRelevantEventMs = nowMs;
                }
                monitor.notifyAll();
            }
        }

        int awaitSlice(long sliceMs, BooleanSupplier extCancelled, boolean shuttingDown)
                throws InterruptedException {
            synchronized (monitor) {
                if (!eventSeen && !cancelled && !shuttingDown
                        && !Thread.currentThread().isInterrupted()
                        && (extCancelled == null || !extCancelled.getAsBoolean())) {
                    monitor.wait(Math.max(1L, sliceMs));
                }
                int flags = 0;
                if (eventSeen) {
                    flags |= ShimLogic.WAIT_FLAG_EVENT;
                }
                if (windowStateEventSeen) {
                    flags |= ShimLogic.WAIT_FLAG_WINDOW_STATE;
                }
                if (visualRelevantEventSeen) {
                    flags |= ShimLogic.WAIT_FLAG_VISUAL_EVENT;
                }
                eventSeen = false;
                windowStateEventSeen = false;
                visualRelevantEventSeen = false;
                return flags;
            }
        }

        void cancel() {
            cancelled = true;
            synchronized (monitor) {
                monitor.notifyAll();
            }
        }
    }

    private static boolean isIdleRelevantEvent(int eventType) {
        return (eventType & (AccessibilityEvent.TYPE_WINDOW_STATE_CHANGED
                | AccessibilityEvent.TYPE_WINDOW_CONTENT_CHANGED
                | AccessibilityEvent.TYPE_WINDOWS_CHANGED
                | AccessibilityEvent.TYPE_VIEW_SCROLLED)) != 0;
    }

    AgentRpcBridge() {}

    private boolean isCancelled(BooleanSupplier cancelled) {
        return closed || Thread.currentThread().isInterrupted()
                || (cancelled != null && cancelled.getAsBoolean());
    }

    private String cancelCode() {
        return closed ? "rpc_failed" : "cancelled";
    }

    private String cancelMessage() {
        return closed ? "daemon shutting down" : "peer disconnected";
    }

    RpcOutcome dispatch(int opcode, byte[] body) {
        return dispatch(opcode, body, null);
    }

    RpcOutcome dispatch(int opcode, byte[] body, BooleanSupplier cancelled) {
        boolean obsOpcode = opcode == ShimLogic.HYD1_RPC_LOGCAT
                || opcode == ShimLogic.HYD1_RPC_APP_STATE;
        boolean structuredOpcode = obsOpcode
                || opcode == ShimLogic.HYD1_RPC_WAIT
                || opcode == ShimLogic.HYD1_RPC_SEMANTIC_ACTION
                || opcode == ShimLogic.HYD1_RPC_BATCH
                || opcode == ShimLogic.HYD1_RPC_DISPLAY
                || opcode == ShimLogic.HYD1_RPC_CLIPBOARD;
        if (isCancelled(cancelled)) {
            if (obsOpcode) {
                return RpcOutcome.okJson(obsErrorJson(cancelCode(), cancelMessage()));
            }
            if (structuredOpcode) {
                return RpcOutcome.okJson(structuredErrorJson(cancelCode(), false, 0L, cancelMessage()));
            }
            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, cancelMessage());
        }
        try {
            switch (opcode) {
                case ShimLogic.HYD1_RPC_SNAPSHOT:
                    return handleSnapshot(ShimLogic.parseSnapshotReq(body));
                case ShimLogic.HYD1_RPC_UI_TREE:
                    return handleUiTree(ShimLogic.parseUiTreeReq(body));
                case ShimLogic.HYD1_RPC_INPUT:
                    return handleInput(ShimLogic.parseInputReq(body), cancelled);
                case ShimLogic.HYD1_RPC_OPEN_URL:
                    return handleOpenUrl(ShimLogic.parseOpenUrlReq(body), cancelled);
                case ShimLogic.HYD1_RPC_LAUNCH_APP:
                    return handleLaunchApp(ShimLogic.parseLaunchAppReq(body), cancelled);
                case ShimLogic.HYD1_RPC_DEVICE_INFO:
                    ShimLogic.parseDeviceInfoReq(body);
                    return handleDeviceInfo();
                case ShimLogic.HYD1_RPC_WAIT:
                    return handleWait(ShimLogic.parseWaitReq(body), cancelled);
                case ShimLogic.HYD1_RPC_SEMANTIC_ACTION:
                    return handleSemanticAction(ShimLogic.parseSemanticActionReq(body), cancelled);
                case ShimLogic.HYD1_RPC_BATCH:
                    return handleBatch(ShimLogic.parseBatchReq(body), cancelled);
                case ShimLogic.HYD1_RPC_LOGCAT:
                    return handleLogcat(ShimLogic.parseLogcatReq(body), cancelled);
                case ShimLogic.HYD1_RPC_APP_STATE:
                    return handleAppState(ShimLogic.parseAppStateReq(body), cancelled);
                case ShimLogic.HYD1_RPC_DISPLAY:
                    return handleDisplay(ShimLogic.parseDisplayRpcReq(body));
                case ShimLogic.HYD1_RPC_CLIPBOARD:
                    return handleClipboard(ShimLogic.parseClipboardRpcReq(body));
                default:
                    return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, "unknown rpc opcode " + opcode);
            }
        } catch (IllegalArgumentException e) {
            if (obsOpcode) {
                return RpcOutcome.okJson(obsErrorJson("invalid_args", e.getMessage()));
            }
            if (structuredOpcode) {
                return RpcOutcome.okJson(structuredErrorJson("invalid_config", false, 0L, e.getMessage()));
            }
            return RpcOutcome.err(ShimLogic.HYD1_ERR_INVALID_CONFIG, e.getMessage());
        } catch (Throwable t) {
            Log.w("AgentRpcBridge opcode=" + opcode + " failed", t);
            String msg = t.getMessage();
            String safe = (msg != null && !msg.isEmpty()) ? msg : t.getClass().getSimpleName();
            if (obsOpcode) {
                return RpcOutcome.okJson(obsErrorJson("rpc_failed", safe));
            }
            if (structuredOpcode) {
                boolean failClosedDispatched = opcode == ShimLogic.HYD1_RPC_SEMANTIC_ACTION
                        || opcode == ShimLogic.HYD1_RPC_BATCH;
                return RpcOutcome.okJson(structuredErrorJson("rpc_failed", failClosedDispatched, 0L, safe));
            }
            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, safe);
        }
    }

    private static String obsErrorJson(String code, String error) {
        String safe = (error != null && !error.isEmpty()) ? error : code;
        return "{\"ok\":false,\"code\":\"" + ShimLogic.escapeJsonString(code)
                + "\",\"dispatched\":false,\"error\":\"" + ShimLogic.escapeJsonString(safe) + "\"}";
    }

    private static String structuredErrorJson(String code, boolean dispatched, long elapsedMs, String error) {
        String safe = (error != null && !error.isEmpty()) ? error : code;
        return "{\"ok\":false,\"code\":\"" + ShimLogic.escapeJsonString(code)
                + "\",\"dispatched\":" + dispatched
                + ",\"elapsed_ms\":" + elapsedMs
                + ",\"error\":\"" + ShimLogic.escapeJsonString(safe) + "\"}";
    }

    void startUiAutomationPrewarm() {
        if (!uiAutoCoordinator.beginPrewarmStart()) {
            return;
        }
        Thread t = new Thread(() -> {
            try {
                boolean ok = uiAutoCoordinator.runPrewarm(
                        this::connectUiAutomation,
                        this::disconnectUiAutomationQuietly,
                        this::scheduleUiAutoIdleLocked);
                if (ok && !closed) {
                    prewarmUiTreeCache();
                } else if (!ok && !closed) {
                    Log.d("UiAutomation pre-warm did not complete; foreground callers will retry");
                }
            } finally {
                UiAutomation lateUia = null;
                HandlerThread lateThreadToQuit = null;
                synchronized (uiAutoLock) {
                    if (uiAutoPrewarmThread == Thread.currentThread()) {
                        uiAutoPrewarmThread = null;
                    }
                    if (closed) {
                        lateUia = uiAutoCoordinator.clearLocked();
                        if (uiAutoThread != null) {
                            lateThreadToQuit = uiAutoThread;
                            uiAutoThread = null;
                        }
                    }
                }
                if (lateUia != null) {
                    disconnectUiAutomationQuietly(lateUia);
                }
                if (lateThreadToQuit != null) {
                    lateThreadToQuit.quitSafely();
                }
            }
        }, "hyd-uiauto-prewarm");
        t.setDaemon(true);
        t.setPriority(Thread.MIN_PRIORITY);
        boolean interruptNow;
        synchronized (uiAutoLock) {
            uiAutoPrewarmThread = t;
            interruptNow = closed;
        }
        if (interruptNow) {
            t.interrupt();
            return;
        }
        try {
            t.start();
        } catch (Throwable err) {
            Log.d("Failed to start UiAutomation pre-warm thread: " + err.getMessage());
        }
    }

    private void prewarmUiTreeCache() {
        if (closed || Thread.currentThread().isInterrupted()) {
            return;
        }
        try {
            BinderShim.displayManager().getDisplayInfo(0);
            AcquiredUi acquired = acquireUiAutomation();
            if (acquired == null) {
                return;
            }
            List<AccessibilityNodeInfo> roots = null;
            try {
                UiAutomation curUia;
                synchronized (uiAutoLock) {
                    if (closed || Thread.currentThread().isInterrupted()
                            || uiAutoCoordinator.activeUsersLocked() > 1) {
                        return;
                    }
                    curUia = uiAutoCoordinator.getLocked();
                }
                if (curUia != null) {
                    // Binder getWindows()/getWindowsOnAllDisplays() runs outside uiAutoLock so
                    // signalShutdown()/close() never block behind a slow accessibility query.
                    roots = collectRootsLocked(curUia, 0);
                }
                if ((roots == null || roots.isEmpty()) && !closed
                        && !Thread.currentThread().isInterrupted()) {
                    if (roots != null) {
                        for (AccessibilityNodeInfo r : roots) {
                            recycleQuietly(r);
                        }
                        roots = null;
                    }
                    try {
                        Thread.sleep(UI_AUTO_INITIAL_RETRY_SLEEP_MS);
                    } catch (InterruptedException ie) {
                        Thread.currentThread().interrupt();
                        return;
                    }
                    synchronized (uiAutoLock) {
                        if (closed || Thread.currentThread().isInterrupted()
                                || uiAutoCoordinator.activeUsersLocked() > 1) {
                            return;
                        }
                        curUia = uiAutoCoordinator.getLocked();
                    }
                    if (curUia != null) {
                        roots = collectRootsLocked(curUia, 0);
                    }
                }
                if (roots != null && !roots.isEmpty() && !closed
                        && !Thread.currentThread().isInterrupted()) {
                    ShimLogic.UiTreeReq warmReq = ShimLogic.parseUiTreeReq(
                            "{\"compact\":true,\"display_id\":0}".getBytes(StandardCharsets.UTF_8));
                    UiDumpState state = new UiDumpState();
                    StringBuilder scratch = new StringBuilder(512);
                    boolean wrote = false;
                    for (AccessibilityNodeInfo root : roots) {
                        if (root == null || closed || Thread.currentThread().isInterrupted()) {
                            break;
                        }
                        wrote = appendCompactUiNodes(scratch, root, 0, -1, -1, warmReq, state, wrote);
                    }
                    if (!closed && !Thread.currentThread().isInterrupted()) {
                        uiAutoCoordinator.markTreeReady(curUia);
                    }
                }
            } finally {
                if (roots != null) {
                    for (AccessibilityNodeInfo r : roots) {
                        recycleQuietly(r);
                    }
                }
                releaseUiAutomation();
            }
        } catch (Throwable ignored) {
            // Best-effort background warm-up; never disrupt daemon readiness or foreground RPCs.
        }
    }

    void signalShutdown() {
        closed = true;
        synchronized (swipeCancelLock) {
            swipeCancelLock.notifyAll();
        }
        for (AccessibilityWaiter waiter : waitListeners) {
            waiter.cancel();
        }
        SnapPoolSlot snap = activeSnapSlot;
        if (snap != null) {
            snap.markClosedAndNotify();
        }
        Thread prewarm;
        synchronized (uiAutoLock) {
            uiAutoCoordinator.signalShutdownLocked();
            prewarm = uiAutoPrewarmThread;
        }
        if (prewarm != null) {
            prewarm.interrupt();
        }
        for (EventStreamSession s : eventStreams) {
            s.close();
        }
        stopCrashMonitor(true);
    }

    void close() {
        signalShutdown();
        Thread prewarm;
        UiAutomation uia;
        synchronized (uiAutoLock) {
            prewarm = uiAutoPrewarmThread;
            if (uiAutoHandler != null) {
                uiAutoHandler.removeCallbacks(uiAutoIdleTask);
                uiAutoHandler = null;
            }
            uia = uiAutoCoordinator.clearLocked();
        }
        // Disconnect outside uiAutoLock before joining so an in-flight Binder query unblocks
        // immediately, and cap the daemon pre-warm join well below 500 ms.
        if (uia != null) {
            disconnectUiAutomationQuietly(uia);
        }
        if (prewarm != null && prewarm != Thread.currentThread()) {
            try {
                prewarm.join(ShimLogic.UI_AUTO_PREWARM_JOIN_MS);
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
            }
        }
        HandlerThread threadToQuit = null;
        synchronized (uiAutoLock) {
            if (uiAutoThread != null && (prewarm == null || !prewarm.isAlive())) {
                threadToQuit = uiAutoThread;
                uiAutoThread = null;
            }
        }
        if (threadToQuit != null) {
            threadToQuit.quitSafely();
        }
        synchronized (snapLock) {
            teardownSnapPoolLocked();
            if (snapThread != null) {
                snapThread.quitSafely();
                snapThread = null;
                snapHandler = null;
            }
        }
        teardownAllManagedDisplays();
        stopCrashMonitor(true);
    }

    private void recordMutation() {
        snapFreshness.recordMutation(System.nanoTime(), SystemClock.elapsedRealtimeNanos());
    }

    private static boolean isDisplayScreenOn(int displayId) {
        try {
            return BinderShim.powerManager().isScreenOn(displayId);
        } catch (Throwable ignored) {
            return true;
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
        int rotation = info != null ? info.rotation : 0;
        ShimLogic.SnapshotCapturePlan plan = ShimLogic.planSnapshotCapture(displayW, displayH, req);

        boolean screenOn = isDisplayScreenOn(req.displayId);
        if (!screenOn) {
            synchronized (snapLock) {
                teardownSnapPoolLocked();
            }
        } else if (ShimLogic.SnapPoolPolicy.isPoolEligible(
                req.crop != null, screenOn, displayW, displayH, plan.targetW, plan.targetH)) {
            byte[] pooled = captureViaSnapPool(req, displayW, displayH, rotation, plan.targetW, plan.targetH);
            if (pooled != null) {
                return RpcOutcome.ok(pooled);
            }
        }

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

    private byte[] captureViaSnapPool(ShimLogic.SnapshotReq req, int displayW, int displayH,
                                      int rotation, int targetW, int targetH) {
        ShimLogic.SnapPoolSpec spec = new ShimLogic.SnapPoolSpec(
                req.displayId, displayW, displayH, rotation, targetW, targetH);
        long byteLenLong = (long) targetW * (long) targetH * 4L;
        if (byteLenLong <= 0L || byteLenLong > Integer.MAX_VALUE) {
            return null;
        }
        synchronized (snapLock) {
            if (closed) {
                return null;
            }
            if (ShimLogic.SnapPoolPolicy.shouldInvalidate(
                    snapPoolSlot != null ? snapPoolSlot.spec : null,
                    spec,
                    snapPoolSlot != null && (snapPoolSlot.state.isInvalidated()
                            || snapPoolSlot.state.createdDisplayGen != snapFreshness.displayGen()),
                    true)) {
                teardownSnapPoolLocked();
            }
            SnapPoolSlot slot = snapPoolSlot;
            if (slot == null) {
                slot = createSnapPoolSlotLocked(spec, (int) byteLenLong);
                if (slot == null) {
                    return null;
                }
                snapPoolSlot = slot;
                activeSnapSlot = slot;
            }
            final SnapPoolSlot curSlot = slot;
            return curSlot.state.captureLocked(
                    curSlot.frameSource,
                    curSlot.width,
                    curSlot.height,
                    ShimLogic.SNAP_POOL_COLD_TIMEOUT_MS,
                    ShimLogic.SNAP_POOL_MUTATION_WAIT_MS,
                    ShimLogic.SNAP_POOL_IDLE_TTL_MS,
                    () -> closed,
                    SystemClock::elapsedRealtime,
                    System::nanoTime,
                    delayMs -> rescheduleSnapPoolIdleLocked(curSlot, delayMs),
                    rgba -> encodePooledRgbaResponse(curSlot, rgba, req.formatCode, req.quality),
                    this::teardownSnapPoolLocked);
        }
    }

    private SnapPoolSlot createSnapPoolSlotLocked(ShimLogic.SnapPoolSpec spec, int byteLen) {
        Handler handler = getSnapHandlerLocked();
        ImageReader reader = null;
        VirtualDisplay vd = null;
        Object displayListener = null;
        try {
            reader = ImageReader.newInstance(spec.targetW, spec.targetH, PixelFormat.RGBA_8888, 3);
            vd = BinderShim.displayManager().createVirtualDisplay(
                    "hyd-snap-pool", spec.targetW, spec.targetH, spec.displayId, reader.getSurface());
            if (vd == null) {
                reader.close();
                return null;
            }
            final long createdDisplayGen = snapFreshness.displayGen();
            final SnapPoolSlot[] slotRef = new SnapPoolSlot[1];
            displayListener = BinderShim.displayManager().registerDisplayListener(
                    spec.displayId,
                    () -> {
                        snapFreshness.invalidateDisplay();
                        SnapPoolSlot s = slotRef[0];
                        if (s == null) {
                            return;
                        }
                        s.state.markInvalidatedAndNotify();
                        handler.post(() -> {
                            synchronized (snapLock) {
                                if (snapPoolSlot == s && s.state.isInvalidated()) {
                                    teardownSnapPoolLocked();
                                }
                            }
                        });
                    },
                    handler);
            final VirtualDisplay vdFinal = vd;
            final ImageReader readerFinal = reader;
            if (!ShimLogic.SnapPoolPolicy.acceptDisplayListenerOrCleanup(displayListener, () -> {
                try { vdFinal.release(); } catch (Throwable ignored) {}
                try { readerFinal.close(); } catch (Throwable ignored) {}
            })) {
                Log.d("SnapPoolSlot unavailable: display listener registration returned null");
                return null;
            }
            final SnapPoolSlot slot = new SnapPoolSlot(
                    spec, createdDisplayGen, handler, reader, vd, displayListener, byteLen);
            slotRef[0] = slot;
            slot.idleTask = () -> {
                synchronized (snapLock) {
                    if (snapPoolSlot != slot) {
                        return;
                    }
                    slot.state.onIdleTimerLocked(
                            SystemClock.elapsedRealtime(),
                            ShimLogic.SNAP_POOL_IDLE_TTL_MS,
                            delayMs -> rescheduleSnapPoolIdleLocked(slot, delayMs),
                            this::teardownSnapPoolLocked);
                }
            };
            reader.setOnImageAvailableListener(r -> slot.drainLatestImage(), handler);
            rescheduleSnapPoolIdleLocked(slot, ShimLogic.SNAP_POOL_IDLE_TTL_MS);
            return slot;
        } catch (Throwable t) {
            Log.d("SnapPoolSlot unavailable, falling back: " + t.getMessage());
            if (displayListener != null) {
                try { BinderShim.displayManager().unregisterDisplayListener(displayListener); }
                catch (Throwable ignored) {}
            }
            if (vd != null) {
                try { vd.release(); } catch (Throwable ignored) {}
            }
            if (reader != null) {
                try { reader.close(); } catch (Throwable ignored) {}
            }
            return null;
        }
    }

    private void rescheduleSnapPoolIdleLocked(SnapPoolSlot slot, long delayMs) {
        if (slot != null && slot.handler != null && slot.idleTask != null) {
            slot.handler.removeCallbacks(slot.idleTask);
            slot.handler.postDelayed(slot.idleTask, Math.max(1L, delayMs));
        }
    }

    private void teardownSnapPoolLocked() {
        SnapPoolSlot slot = snapPoolSlot;
        snapPoolSlot = null;
        activeSnapSlot = null;
        if (slot == null) {
            return;
        }
        slot.state.teardownLocked(slot.resources);
    }

    private static byte[] encodePooledRgbaResponse(SnapPoolSlot slot, byte[] rgba,
                                                   int formatCode, int quality) {
        int outFormat = formatCode;
        if (formatCode == ShimLogic.HYD1_SNAP_FMT_RGBA) {
            if ((long) rgba.length <= ShimLogic.HYD1_MAX_RPC_BODY_LEN - ShimLogic.HYD1_SNAP_HEADER_LEN) {
                return ShimLogic.encodeSnapshotResponse(
                        slot.width, slot.height, ShimLogic.HYD1_SNAP_FMT_RGBA, rgba);
            }
            outFormat = ShimLogic.HYD1_SNAP_FMT_PNG;
        }
        if (outFormat == ShimLogic.HYD1_SNAP_FMT_PNG) {
            byte[] fastPng = NativeBridge.nativeEncodePngRgba(rgba, slot.width, slot.height, false);
            if (fastPng != null && fastPng.length > 0) {
                return ShimLogic.encodeSnapshotResponse(
                        slot.width, slot.height, ShimLogic.HYD1_SNAP_FMT_PNG, fastPng);
            }
        }
        if (slot.reusableBmp == null || slot.reusableBmp.isRecycled()) {
            slot.reusableBmp = Bitmap.createBitmap(slot.width, slot.height, Bitmap.Config.ARGB_8888);
        }
        slot.reusableBmp.copyPixelsFromBuffer(ByteBuffer.wrap(rgba));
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
        if (slot.reusableBaos == null) {
            slot.reusableBaos = new ByteArrayOutputStream(65536);
        } else {
            slot.reusableBaos.reset();
        }
        if (!slot.reusableBmp.compress(fmt, q, slot.reusableBaos)) {
            throw new IllegalStateException("Bitmap.compress failed");
        }
        return ShimLogic.encodeSnapshotResponse(
                slot.width, slot.height, outFormat, slot.reusableBaos.toByteArray());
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
        byte[] packed = new byte[w * h * 4];
        try {
            ShimLogic.SnapPoolPolicy.packRgbaRows(
                    buf, image.getWidth(), image.getHeight(), reqW, reqH, pixelStride, rowStride, packed);
            bmp.copyPixelsFromBuffer(ByteBuffer.wrap(packed));
            return bmp;
        } catch (RuntimeException e) {
            bmp.recycle();
            throw e;
        }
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

    private static final int UI_TREE_ENVELOPE_RESERVE_BYTES = 384;

    private static final class UiDumpState {
        int nodeCount;
        int visitedCount;
        int refSeq;
        int utf8Bytes = UI_TREE_ENVELOPE_RESERVE_BYTES;
        boolean truncated;
        final Rect bounds = new Rect();
        final Map<String, ShimLogic.CachedRefTarget> refMap = new LinkedHashMap<>();
        final Map<String, String> refSignatures = new LinkedHashMap<>();
        final Map<String, Integer> occurrenceCounts = new HashMap<>();
    }

    private RpcOutcome handleUiTree(ShimLogic.UiTreeReq req) {
        BinderShim.DisplayInfo info = BinderShim.displayManager().getDisplayInfo(req.displayId);
        int width = info != null ? info.width : 0;
        int height = info != null ? info.height : 0;

        AcquiredUi acquired = acquireUiAutomation();
        if (acquired == null) {
            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, "daemon shutting down");
        }
        try {
            UiAutomation curUia = acquired.uia;
            boolean fresh = acquired.fresh;
            for (int attempt = 0; attempt < 2; attempt++) {
                List<AccessibilityNodeInfo> roots = null;
                try {
                    synchronized (uiAutoLock) {
                        if (closed) {
                            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, "daemon shutting down");
                        }
                        curUia = uiAutoCoordinator.getLocked();
                    }
                    if (curUia == null) {
                        ShimLogic.UiAutoCoordinator.Lease<UiAutomation> ensured = ensureUiAutomationConnected();
                        if (ensured == null) {
                            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, "daemon shutting down");
                        }
                        curUia = ensured.instance;
                        fresh = ensured.fresh;
                    }
                    synchronized (uiAutoLock) {
                        if (closed) {
                            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, "daemon shutting down");
                        }
                        curUia = uiAutoCoordinator.getLocked();
                        if (curUia == null) {
                            throw new IllegalStateException("UiAutomation disconnected concurrently");
                        }
                        roots = collectRootsLocked(curUia, req.displayId);
                    }
                    if (fresh && roots.isEmpty()) {
                        for (AccessibilityNodeInfo r : roots) {
                            recycleQuietly(r);
                        }
                        roots = null;
                        SystemClock.sleep(UI_AUTO_INITIAL_RETRY_SLEEP_MS);
                        synchronized (uiAutoLock) {
                            if (closed) {
                                return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, "daemon shutting down");
                            }
                            UiAutomation retryUia = uiAutoCoordinator.getLocked();
                            if (retryUia != null) {
                                curUia = retryUia;
                                roots = collectRootsLocked(curUia, req.displayId);
                            } else {
                                roots = new ArrayList<>();
                            }
                        }
                    }
                    String json = serializeUiTree(req, width, height, roots);
                    if (!roots.isEmpty()) {
                        uiAutoCoordinator.markTreeReady(curUia);
                    }
                    return RpcOutcome.okJson(json);
                } catch (IllegalStateException | DeadObjectException e) {
                    reconnectUiAutomationIfCurrent(curUia);
                    if (attempt == 1) {
                        throw new IllegalStateException("UiAutomation failed after reconnect: " + e.getMessage(), e);
                    }
                    fresh = true;
                } catch (RuntimeException e) {
                    if (e.getCause() instanceof DeadObjectException) {
                        reconnectUiAutomationIfCurrent(curUia);
                        if (attempt == 1) {
                            throw e;
                        }
                        fresh = true;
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
            releaseUiAutomation();
        }
        return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, "ui_tree unavailable");
    }

    private AcquiredUi acquireUiAutomation() {
        ShimLogic.UiAutoCoordinator.Lease<UiAutomation> lease = uiAutoCoordinator.acquire(
                this::connectUiAutomation,
                this::disconnectUiAutomationQuietly,
                this::cancelUiAutoIdleLocked);
        return lease != null ? new AcquiredUi(lease.instance, lease.fresh) : null;
    }

    private ShimLogic.UiAutoCoordinator.Lease<UiAutomation> ensureUiAutomationConnected() {
        return uiAutoCoordinator.ensureConnected(
                this::connectUiAutomation,
                this::disconnectUiAutomationQuietly,
                this::cancelUiAutoIdleLocked);
    }

    private UiAutomation getOrEnsureUiAutomation() {
        synchronized (uiAutoLock) {
            if (closed) {
                return null;
            }
            UiAutomation cur = uiAutoCoordinator.getLocked();
            if (cur != null) {
                return cur;
            }
        }
        ShimLogic.UiAutoCoordinator.Lease<UiAutomation> ensured = ensureUiAutomationConnected();
        return ensured != null ? ensured.instance : null;
    }

    private void cancelUiAutoIdleLocked() {
        if (uiAutoHandler != null) {
            uiAutoHandler.removeCallbacks(uiAutoIdleTask);
        }
    }

    private void scheduleUiAutoIdleLocked() {
        if (uiAutoHandler != null) {
            uiAutoHandler.removeCallbacks(uiAutoIdleTask);
            uiAutoHandler.postDelayed(uiAutoIdleTask, UI_AUTO_IDLE_DISCONNECT_MS);
        }
    }

    private void releaseUiAutomation() {
        uiAutoCoordinator.release(this::scheduleUiAutoIdleLocked);
    }

    private void reconnectUiAutomationIfCurrent(UiAutomation failed) {
        boolean disconnected;
        synchronized (uiAutoLock) {
            disconnected = uiAutoCoordinator.disconnectIfCurrentLocked(
                    failed, this::disconnectUiAutomationQuietly);
        }
        if (disconnected) {
            handleUiAutomationDisconnectedForEventStreams();
        }
    }

    private void handleUiAutomationDisconnectedForEventStreams() {
        boolean hasUiAutoStreams = false;
        for (EventStreamSession s : eventStreams) {
            if (!s.isClosed() && s.req.needsUiAutomation()) {
                hasUiAutoStreams = true;
                break;
            }
        }
        boolean ok = ShimLogic.handleUiAutoDisconnectForStreams(
                closed,
                hasUiAutoStreams,
                () -> ensureUiAutomationConnected() != null,
                () -> {
                    Log.w("UiAutomation reconnect failed; closing affected event streams");
                    for (EventStreamSession s : eventStreams) {
                        if (s.req.needsUiAutomation()) {
                            s.close();
                        }
                    }
                });
        if (!ok) {
            Log.d("Closed UI-automation event streams after disconnect");
        }
    }

    private void onAccessibilityEvent(AccessibilityEvent event) {
        if (event == null || (waitListeners.isEmpty() && eventStreams.isEmpty())) {
            return;
        }
        int eventType = event.getEventType();
        String pkg = seqToString(event.getPackageName());
        String cls = seqToString(event.getClassName());
        long nowMs = SystemClock.elapsedRealtime();
        for (AccessibilityWaiter waiter : waitListeners) {
            waiter.onEvent(eventType, pkg, cls, nowMs);
        }
        if (eventStreams.isEmpty()) {
            return;
        }
        try {
            boolean isActivity = (eventType & AccessibilityEvent.TYPE_WINDOW_STATE_CHANGED) != 0;
            boolean isToastCandidate = (eventType & AccessibilityEvent.TYPE_NOTIFICATION_STATE_CHANGED) != 0;
            boolean isFocus = (eventType & (AccessibilityEvent.TYPE_VIEW_FOCUSED
                    | AccessibilityEvent.TYPE_VIEW_ACCESSIBILITY_FOCUSED)) != 0;
            if (!isActivity && !isToastCandidate && !isFocus) {
                return;
            }
            boolean wantActivity = false;
            boolean wantToast = false;
            boolean wantFocus = false;
            for (EventStreamSession s : eventStreams) {
                if (isActivity && s.req.wants("activity")) { wantActivity = true; }
                if (isToastCandidate && s.req.wants("toast")) { wantToast = true; }
                if (isFocus && s.req.wants("focus")) { wantFocus = true; }
            }
            if (!wantActivity && !wantToast && !wantFocus) {
                return;
            }
            boolean parcelableIsNotification = false;
            if (wantToast) {
                try {
                    parcelableIsNotification =
                            event.getParcelableData() instanceof android.app.Notification;
                } catch (Throwable ignored) {}
            }
            boolean emitToast = wantToast && ShimLogic.isToastEvent(
                    isToastCandidate, cls, parcelableIsNotification);
            if (!wantActivity && !emitToast && !wantFocus) {
                return;
            }
            boolean isPassword = event.isPassword();
            String joinedText = isPassword ? "" : joinEventText(event);
            if (wantActivity) {
                String actSummary = ShimLogic.extractSafeEventSummary(isPassword, joinedText, "");
                for (EventStreamSession s : eventStreams) {
                    s.emit("activity", pkg, cls, actSummary);
                }
            }
            if (emitToast) {
                String toastSummary = ShimLogic.extractSafeEventSummary(isPassword, joinedText, "");
                for (EventStreamSession s : eventStreams) {
                    s.emit("toast", pkg, cls, toastSummary);
                }
            }
            if (wantFocus) {
                String contentDesc = isPassword ? "" : seqToString(event.getContentDescription());
                String summary = ShimLogic.extractSafeEventSummary(isPassword, joinedText, contentDesc);
                for (EventStreamSession s : eventStreams) {
                    s.emit("focus", pkg, cls, summary);
                }
            }
        } catch (Throwable ignored) {
            // Never let event-stream extraction disrupt wait listeners.
        }
    }

    private static String joinEventText(AccessibilityEvent event) {
        List<CharSequence> texts = event.getText();
        if (texts == null || texts.isEmpty()) {
            return "";
        }
        StringBuilder sb = new StringBuilder(64);
        for (CharSequence cs : texts) {
            if (cs == null || cs.length() == 0) {
                continue;
            }
            if (sb.length() > 0) {
                sb.append(' ');
            }
            int remaining = ShimLogic.MAX_EVENT_SUMMARY_CHARS - sb.length();
            if (remaining <= 0) {
                break;
            }
            if (cs.length() > remaining) {
                sb.append(cs, 0, remaining);
                break;
            }
            sb.append(cs);
        }
        return sb.toString();
    }

    private UiAutomation connectUiAutomation() {
        Looper looper;
        synchronized (uiAutoLock) {
            if (closed || Thread.currentThread().isInterrupted()) {
                return null;
            }
            if (uiAutoThread == null || !uiAutoThread.isAlive()) {
                uiAutoThread = new HandlerThread("hyd-uiauto");
                uiAutoThread.setDaemon(true);
                uiAutoThread.start();
                uiAutoHandler = new Handler(uiAutoThread.getLooper());
            } else if (uiAutoHandler == null) {
                uiAutoHandler = new Handler(uiAutoThread.getLooper());
            }
            looper = uiAutoThread.getLooper();
        }
        // Connect OUTSIDE uiAutoLock so shutdown/close never deadlock on Binder connect().
        try {
            Class<?> connCls = Class.forName("android.app.UiAutomationConnection");
            Class<?> ifaceCls = Class.forName("android.app.IUiAutomationConnection");
            Object conn = connCls.getDeclaredConstructor().newInstance();
            Constructor<UiAutomation> ctor = UiAutomation.class.getDeclaredConstructor(Looper.class, ifaceCls);
            ctor.setAccessible(true);
            UiAutomation uia = ctor.newInstance(looper, conn);
            try {
                Method connectFlag = UiAutomation.class.getMethod("connect", int.class);
                connectFlag.invoke(uia, UiAutomation.FLAG_DONT_SUPPRESS_ACCESSIBILITY_SERVICES);
            } catch (NoSuchMethodException e) {
                UiAutomation.class.getMethod("connect").invoke(uia);
            }
            try {
                AccessibilityServiceInfo info = uia.getServiceInfo();
                if (info != null && info.eventTypes == 0) {
                    info.eventTypes = AccessibilityEvent.TYPES_ALL_MASK;
                    uia.setServiceInfo(info);
                }
            } catch (Throwable ignored) {}
            uia.setOnAccessibilityEventListener(this::onAccessibilityEvent);
            return uia;
        } catch (ReflectiveOperationException e) {
            Throwable cause = (e instanceof InvocationTargetException && e.getCause() != null)
                    ? e.getCause() : e;
            throw new IllegalStateException("failed to initialize UiAutomation: " + cause.getMessage(), cause);
        }
    }

    private void disconnectUiAutomationQuietly(UiAutomation uia) {
        if (uia == null) {
            return;
        }
        try {
            uia.setOnAccessibilityEventListener(null);
        } catch (Throwable ignored) {}
        try {
            UiAutomation.class.getMethod("disconnect").invoke(uia);
        } catch (Throwable ignored) {}
    }

    // ---------- HYD1_RPC_STREAM_EVENTS (21) ----------

    EventStreamSession openEventStream(ShimLogic.StreamEventsReq req) {
        if (closed) {
            throw new IllegalStateException("daemon shutting down");
        }
        EventStreamSession session = new EventStreamSession(this, req);
        try {
            if (req.needsUiAutomation()) {
                AcquiredUi acquired = acquireUiAutomation();
                if (acquired == null) {
                    throw new IllegalStateException("daemon shutting down");
                }
                session.holdsUiAuto = true;
            }
            if (req.wants("display")) {
                Handler handler;
                synchronized (snapLock) {
                    handler = getSnapHandlerLocked();
                }
                int initW = 0;
                int initH = 0;
                int initRot = 0;
                try {
                    BinderShim.DisplayInfo info = BinderShim.displayManager().getDisplayInfo(0);
                    if (info != null) {
                        initW = info.width;
                        initH = info.height;
                        initRot = info.rotation;
                    }
                } catch (Throwable ignored) {}
                int initScreenOn = isDisplayScreenOn(0) ? 1 : 0;
                final int[] lastState = new int[]{initW, initH, initRot, initScreenOn};
                Object listener = BinderShim.displayManager().registerDisplayListener(
                        0,
                        () -> {
                            if (session.isClosed()) {
                                return;
                            }
                            int w = 0;
                            int h = 0;
                            int rot = 0;
                            try {
                                BinderShim.DisplayInfo info = BinderShim.displayManager().getDisplayInfo(0);
                                if (info != null) {
                                    w = info.width;
                                    h = info.height;
                                    rot = info.rotation;
                                }
                            } catch (Throwable ignored) {}
                            int screenOnInt = isDisplayScreenOn(0) ? 1 : 0;
                            boolean changed;
                            synchronized (lastState) {
                                changed = (w != lastState[0] || h != lastState[1]
                                        || rot != lastState[2] || screenOnInt != lastState[3]);
                                if (changed) {
                                    lastState[0] = w;
                                    lastState[1] = h;
                                    lastState[2] = rot;
                                    lastState[3] = screenOnInt;
                                }
                            }
                            if (changed) {
                                String summary = w + "x" + h + " rot=" + rot
                                        + " screen_on=" + (screenOnInt != 0);
                                session.emit("display", "", "", summary);
                            }
                        },
                        handler);
                session.displayListener = ShimLogic.requireDisplayListener(listener);
            }
            if (req.wants("crash")) {
                addCrashSubscriber();
                session.holdsCrash = true;
            }
            eventStreams.add(session);
            if (closed) {
                throw new IllegalStateException("daemon shutting down");
            }
            return session;
        } catch (RuntimeException e) {
            session.close();
            throw e;
        } catch (Throwable t) {
            session.close();
            throw new IllegalStateException("failed to open event stream: " + t.getMessage(), t);
        }
    }

    private void closeEventStream(EventStreamSession session) {
        eventStreams.remove(session);
        session.queue.close();
        if (session.displayListener != null) {
            Object listener = session.displayListener;
            session.displayListener = null;
            try {
                BinderShim.displayManager().unregisterDisplayListener(listener);
            } catch (Throwable ignored) {}
        }
        if (session.holdsCrash) {
            session.holdsCrash = false;
            removeCrashSubscriber();
        }
        if (session.holdsUiAuto) {
            session.holdsUiAuto = false;
            releaseUiAutomation();
        }
    }

    private void addCrashSubscriber() {
        Thread toStart = null;
        synchronized (crashLock) {
            crashSubscribers++;
            if (crashSubscribers > 0 && !closed && crashThread == null) {
                final long myGen = ++crashGen;
                Thread t = new Thread(() -> runCrashLogcatMonitor(myGen), "hyd-crash-logcat");
                t.setDaemon(true);
                crashThread = t;
                toStart = t;
            }
        }
        if (toStart != null) {
            try {
                toStart.start();
            } catch (Throwable err) {
                synchronized (crashLock) {
                    if (crashThread == toStart) {
                        crashThread = null;
                    }
                }
                Log.w("Failed to start crash logcat monitor", err);
            }
        }
    }

    private void removeCrashSubscriber() {
        boolean shouldStop;
        synchronized (crashLock) {
            if (crashSubscribers > 0) {
                crashSubscribers--;
            }
            shouldStop = (crashSubscribers == 0);
        }
        if (shouldStop) {
            stopCrashMonitor(false);
        }
    }

    private void stopCrashMonitor(boolean force) {
        Process proc;
        Thread t;
        synchronized (crashLock) {
            if (!force && crashSubscribers > 0) {
                return;
            }
            crashGen++;
            proc = crashProc;
            t = crashThread;
            crashProc = null;
            crashThread = null;
            crashLock.notifyAll();
        }
        if (proc != null) {
            try { proc.destroyForcibly(); } catch (Throwable ignored) {}
            try { proc.getInputStream().close(); } catch (Throwable ignored) {}
            try { proc.getOutputStream().close(); } catch (Throwable ignored) {}
            try { proc.getErrorStream().close(); } catch (Throwable ignored) {}
        }
        if (t != null && t != Thread.currentThread()) {
            t.interrupt();
            try {
                t.join(CRASH_LOGCAT_JOIN_TIMEOUT_MS);
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
            }
        }
    }

    private void runCrashLogcatMonitor(long myGen) {
        int consecutiveFailures = 0;
        List<EventStreamSession> toCloseOnFailure = null;
        try {
            while (true) {
                synchronized (crashLock) {
                    if (closed || crashSubscribers == 0 || crashGen != myGen
                            || Thread.currentThread().isInterrupted()) {
                        return;
                    }
                }
                long attemptStartMs = SystemClock.elapsedRealtime();
                Process proc = null;
                try {
                    ProcessBuilder pb = new ProcessBuilder("logcat", "-b", "crash", "-v", "brief", "-T", "1");
                    pb.redirectErrorStream(false);
                    pb.redirectError(ProcessBuilder.Redirect.to(DEV_NULL));
                    proc = pb.start();
                    boolean stale;
                    synchronized (crashLock) {
                        stale = closed || crashSubscribers == 0 || crashGen != myGen;
                        if (!stale) {
                            crashProc = proc;
                        }
                    }
                    if (stale) {
                        return;
                    }
                    try (BufferedReader br = new BufferedReader(
                            new InputStreamReader(proc.getInputStream(), StandardCharsets.UTF_8))) {
                        String line;
                        while (!closed && !Thread.currentThread().isInterrupted()
                                && (line = br.readLine()) != null) {
                            synchronized (crashLock) {
                                if (crashSubscribers == 0 || crashGen != myGen) {
                                    break;
                                }
                            }
                            String[] parsed = ShimLogic.parseCrashLogcatLine(line);
                            if (parsed == null) {
                                continue;
                            }
                            for (EventStreamSession s : eventStreams) {
                                s.emit("crash", parsed[0], "", parsed[1]);
                            }
                        }
                    }
                } catch (IOException ignored) {
                    // Handled by restart/backoff policy below unless shutting down.
                } catch (Throwable t) {
                    Log.d("Crash logcat monitor exited: " + t.getMessage());
                } finally {
                    if (proc != null) {
                        try { proc.destroyForcibly(); } catch (Throwable ignored) {}
                        try { proc.getInputStream().close(); } catch (Throwable ignored) {}
                        try { proc.getOutputStream().close(); } catch (Throwable ignored) {}
                        try { proc.getErrorStream().close(); } catch (Throwable ignored) {}
                    }
                    synchronized (crashLock) {
                        if (crashGen == myGen && crashProc == proc) {
                            crashProc = null;
                        }
                    }
                }

                long runDurationMs = Math.max(0L, SystemClock.elapsedRealtime() - attemptStartMs);
                ShimLogic.CrashMonitorDecision decision;
                synchronized (crashLock) {
                    decision = ShimLogic.decideCrashMonitorRestart(
                            closed,
                            crashSubscribers,
                            crashGen == myGen,
                            Thread.currentThread().isInterrupted(),
                            runDurationMs,
                            consecutiveFailures,
                            ShimLogic.CRASH_LOGCAT_MAX_RESTARTS,
                            ShimLogic.CRASH_LOGCAT_BASE_BACKOFF_MS,
                            ShimLogic.CRASH_LOGCAT_MAX_BACKOFF_MS,
                            ShimLogic.CRASH_LOGCAT_HEALTHY_RUN_MS);
                    consecutiveFailures = decision.nextConsecutiveFailures;
                    if (!decision.shouldRestart) {
                        if (decision.terminalFailure) {
                            toCloseOnFailure = new ArrayList<>();
                            for (EventStreamSession s : eventStreams) {
                                if (s.req.wants("crash")) {
                                    toCloseOnFailure.add(s);
                                }
                            }
                        }
                        if (crashGen == myGen && crashThread == Thread.currentThread()) {
                            crashThread = null;
                        }
                        break;
                    }
                    if (decision.backoffMs > 0L) {
                        try {
                            crashLock.wait(decision.backoffMs);
                        } catch (InterruptedException ie) {
                            Thread.currentThread().interrupt();
                            if (crashGen == myGen && crashThread == Thread.currentThread()) {
                                crashThread = null;
                            }
                            return;
                        }
                    }
                }
            }
        } finally {
            synchronized (crashLock) {
                if (crashGen == myGen && crashThread == Thread.currentThread()) {
                    crashThread = null;
                }
            }
            if (toCloseOnFailure != null && !toCloseOnFailure.isEmpty()) {
                Log.w("Crash logcat monitor exited repeatedly; closing "
                        + toCloseOnFailure.size() + " affected event stream(s)");
                for (EventStreamSession s : toCloseOnFailure) {
                    s.close();
                }
            }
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

    private String serializeUiTree(ShimLogic.UiTreeReq req, int width, int height,
                                   List<AccessibilityNodeInfo> roots) {
        UiDumpState state = new UiDumpState();
        StringBuilder bodyJson = new StringBuilder(1024);
        boolean wroteItem = false;
        for (AccessibilityNodeInfo root : roots) {
            if (root == null) { continue; }
            if (state.nodeCount >= req.maxNodes || state.utf8Bytes >= UI_TREE_MAX_BYTES
                    || state.visitedCount >= UI_TREE_MAX_VISITED_SAFETY) {
                state.truncated = true;
                break;
            }
            if (req.compact) {
                wroteItem = appendCompactUiNodes(bodyJson, root, 0, -1, -1, req, state, wroteItem);
            } else {
                if (appendUiNode(bodyJson, root, 0, -1, -1, req, state, wroteItem)) {
                    wroteItem = true;
                }
            }
        }
        Map<String, ShimLogic.CachedRefTarget> finalRefs = new LinkedHashMap<>(state.refMap.size());
        for (Map.Entry<String, ShimLogic.CachedRefTarget> entry : state.refMap.entrySet()) {
            String ref = entry.getKey();
            ShimLogic.CachedRefTarget t = entry.getValue();
            String sig = state.refSignatures.get(ref);
            int total = (!state.truncated && sig != null && t.occurrenceIndex >= 0)
                    ? state.occurrenceCounts.getOrDefault(sig, -1)
                    : -1;
            finalRefs.put(ref, new ShimLogic.CachedRefTarget(
                    t.ref, t.displayId, t.left, t.top, t.right, t.bottom,
                    t.className, t.packageName, t.text, t.contentDesc, t.resourceId,
                    t.clickable, t.scrollable, t.editable, t.enabled,
                    t.occurrenceIndex, total, t.siblingCount, t.childIndex));
        }
        String snapshotId = snapshotCache.recordOrPeek(req.displayId, finalRefs, req.peek);
        long frameTsNs = SystemClock.elapsedRealtimeNanos();
        StringBuilder sb = new StringBuilder(bodyJson.length() + 224);
        sb.append("{\"display_id\":").append(req.displayId)
          .append(",\"width\":").append(width)
          .append(",\"height\":").append(height)
          .append(",\"frame_ts_ns\":").append(frameTsNs)
          .append(",\"snapshot_id\":\"").append(snapshotId).append('"');
        if (req.compact) {
            sb.append(",\"compact\":true")
              .append(",\"node_count\":").append(state.nodeCount)
              .append(",\"truncated\":").append(state.truncated)
              .append(",\"elements\":[").append(bodyJson).append("]}");
        } else {
            sb.append(",\"node_count\":").append(state.nodeCount)
              .append(",\"truncated\":").append(state.truncated)
              .append(",\"roots\":[").append(bodyJson).append("]}");
        }
        return sb.toString();
    }

    private static int nextOccurrenceIndex(UiDumpState state, String sig) {
        Integer prev = state.occurrenceCounts.get(sig);
        int idx = prev != null ? prev.intValue() : 0;
        state.occurrenceCounts.put(sig, Integer.valueOf(idx + 1));
        return idx;
    }

    private static boolean appendUiNode(StringBuilder sb, AccessibilityNodeInfo node, int depth,
                                        int siblingCount, int childIndex,
                                        ShimLogic.UiTreeReq req, UiDumpState state, boolean needComma) {
        if (state.nodeCount >= req.maxNodes || state.utf8Bytes >= UI_TREE_MAX_BYTES) {
            state.truncated = true;
            return false;
        }
        boolean visible = node.isVisibleToUser();
        if (!req.includeInvisible && !visible) {
            return false;
        }
        node.getBoundsInScreen(state.bounds);
        int left = state.bounds.left;
        int top = state.bounds.top;
        int right = state.bounds.right;
        int bottom = state.bounds.bottom;
        String cls = seqToString(node.getClassName());
        String pkg = seqToString(node.getPackageName());
        String text = seqToString(node.getText());
        String desc = seqToString(node.getContentDescription());
        String resId = seqToString(node.getViewIdResourceName());
        boolean clickable = node.isClickable();
        boolean scrollable = node.isScrollable();
        boolean enabled = node.isEnabled();
        boolean focused = node.isFocused();
        boolean selected = node.isSelected();
        boolean checked = node.isChecked();
        boolean editable = node.isEditable();

        boolean meaningful = ShimLogic.isMeaningfulUiNode(left, top, right, bottom,
                text, desc, resId, clickable, scrollable, focused, selected, checked, editable);
        String ref = meaningful ? ("@e" + (state.refSeq + 1)) : null;

        StringBuilder prefix = new StringBuilder(256);
        if (needComma) {
            prefix.append(',');
        }
        prefix.append('{');
        if (ref != null) {
            prefix.append("\"ref\":\"").append(ref).append("\",");
        }
        prefix.append("\"class\":\"").append(ShimLogic.escapeJsonString(cls))
              .append("\",\"package\":\"").append(ShimLogic.escapeJsonString(pkg))
              .append("\",\"text\":\"").append(ShimLogic.escapeJsonString(text))
              .append("\",\"content_desc\":\"").append(ShimLogic.escapeJsonString(desc))
              .append("\",\"resource_id\":\"").append(ShimLogic.escapeJsonString(resId))
              .append("\",\"bounds\":[").append(left).append(',').append(top)
              .append(',').append(right).append(',').append(bottom)
              .append("],\"clickable\":").append(clickable)
              .append(",\"scrollable\":").append(scrollable)
              .append(",\"enabled\":").append(enabled)
              .append(",\"focused\":").append(focused)
              .append(",\"selected\":").append(selected)
              .append(",\"checked\":").append(checked)
              .append(",\"editable\":").append(editable)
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
        state.visitedCount++;
        state.utf8Bytes += nodeBytes;
        if (ref != null) {
            state.refSeq++;
            String sig = null;
            int occ = -1;
            if (visible) {
                sig = ShimLogic.refIdentitySignature(cls, resId, text, desc, clickable, enabled);
                occ = nextOccurrenceIndex(state, sig);
                state.refSignatures.put(ref, sig);
            }
            state.refMap.put(ref, new ShimLogic.CachedRefTarget(
                    ref, req.displayId, left, top, right, bottom,
                    cls, pkg, text, desc, resId, clickable, scrollable, editable,
                    enabled, occ, -1, siblingCount, childIndex));
        }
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
                        if (appendUiNode(sb, child, depth + 1, childCount, i, req, state, wroteChild)) {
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

    private static boolean appendCompactUiNodes(StringBuilder sb, AccessibilityNodeInfo node, int depth,
                                                int siblingCount, int childIndex,
                                                ShimLogic.UiTreeReq req, UiDumpState state, boolean wroteItem) {
        if (state.nodeCount >= req.maxNodes || state.utf8Bytes >= UI_TREE_MAX_BYTES
                || state.visitedCount >= UI_TREE_MAX_VISITED_SAFETY) {
            state.truncated = true;
            return wroteItem;
        }
        boolean visible = node.isVisibleToUser();
        if (!req.includeInvisible && !visible) {
            return wroteItem;
        }
        state.visitedCount++;
        node.getBoundsInScreen(state.bounds);
        int left = state.bounds.left;
        int top = state.bounds.top;
        int right = state.bounds.right;
        int bottom = state.bounds.bottom;
        String cls = seqToString(node.getClassName());
        String pkg = seqToString(node.getPackageName());
        String text = seqToString(node.getText());
        String desc = seqToString(node.getContentDescription());
        String resId = seqToString(node.getViewIdResourceName());
        boolean clickable = node.isClickable();
        boolean scrollable = node.isScrollable();
        boolean enabled = node.isEnabled();
        boolean focused = node.isFocused();
        boolean selected = node.isSelected();
        boolean checked = node.isChecked();
        boolean editable = node.isEditable();

        boolean meaningful = ShimLogic.isMeaningfulUiNode(left, top, right, bottom,
                text, desc, resId, clickable, scrollable, focused, selected, checked, editable);
        if (meaningful) {
            String ref = "@e" + (state.refSeq + 1);
            StringBuilder elem = new StringBuilder(160);
            if (wroteItem) {
                elem.append(',');
            }
            elem.append("{\"ref\":\"").append(ref).append('"');
            if (!cls.isEmpty()) {
                elem.append(",\"class\":\"").append(ShimLogic.escapeJsonString(cls)).append('"');
            }
            if (!pkg.isEmpty()) {
                elem.append(",\"package\":\"").append(ShimLogic.escapeJsonString(pkg)).append('"');
            }
            if (!text.isEmpty()) {
                elem.append(",\"text\":\"").append(ShimLogic.escapeJsonString(text)).append('"');
            }
            if (!desc.isEmpty()) {
                elem.append(",\"content_desc\":\"").append(ShimLogic.escapeJsonString(desc)).append('"');
            }
            if (!resId.isEmpty()) {
                elem.append(",\"resource_id\":\"").append(ShimLogic.escapeJsonString(resId)).append('"');
            }
            elem.append(",\"bounds\":[").append(left).append(',').append(top)
                .append(',').append(right).append(',').append(bottom).append(']');
            if (clickable) { elem.append(",\"clickable\":true"); }
            if (scrollable) { elem.append(",\"scrollable\":true"); }
            if (!enabled) { elem.append(",\"enabled\":false"); }
            if (focused) { elem.append(",\"focused\":true"); }
            if (selected) { elem.append(",\"selected\":true"); }
            if (checked) { elem.append(",\"checked\":true"); }
            if (editable) { elem.append(",\"editable\":true"); }
            elem.append('}');
            String elemStr = elem.toString();
            int elemBytes = elemStr.getBytes(StandardCharsets.UTF_8).length;
            if (state.utf8Bytes + elemBytes > UI_TREE_MAX_BYTES) {
                state.truncated = true;
                return wroteItem;
            }
            state.nodeCount++;
            state.refSeq++;
            state.utf8Bytes += elemBytes;
            int occ = -1;
            if (visible) {
                String sig = ShimLogic.refIdentitySignature(cls, resId, text, desc, clickable, enabled);
                occ = nextOccurrenceIndex(state, sig);
                state.refSignatures.put(ref, sig);
            }
            state.refMap.put(ref, new ShimLogic.CachedRefTarget(
                    ref, req.displayId, left, top, right, bottom,
                    cls, pkg, text, desc, resId, clickable, scrollable, editable,
                    enabled, occ, -1, siblingCount, childIndex));
            sb.append(elemStr);
            wroteItem = true;
        }

        int childCount = node.getChildCount();
        if (childCount > 0) {
            if (depth + 1 >= req.maxDepth) {
                state.truncated = true;
            } else {
                for (int i = 0; i < childCount; i++) {
                    if (state.nodeCount >= req.maxNodes || state.utf8Bytes >= UI_TREE_MAX_BYTES
                            || state.visitedCount >= UI_TREE_MAX_VISITED_SAFETY) {
                        state.truncated = true;
                        break;
                    }
                    AccessibilityNodeInfo child = node.getChild(i);
                    if (child == null) { continue; }
                    try {
                        wroteItem = appendCompactUiNodes(sb, child, depth + 1, childCount, i, req, state, wroteItem);
                    } finally {
                        recycleQuietly(child);
                    }
                }
            }
        }
        return wroteItem;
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

    // ---------- Shared live selector resolution ----------

    private static final class LiveNodeMatch {
        AccessibilityNodeInfo node; // owned by caller when keepNode == true; always recycle!
        final String ref;
        final String snapshotId;
        final String className;
        final String packageName;
        final String text;
        final String contentDesc;
        final String resourceId;
        final int left;
        final int top;
        final int right;
        final int bottom;
        final boolean clickable;
        final boolean scrollable;
        final boolean enabled;
        final boolean focused;
        final boolean selected;
        final boolean checked;
        final boolean editable;
        final boolean showingHint;

        LiveNodeMatch(AccessibilityNodeInfo node, String ref, String snapshotId,
                      ShimLogic.UiNodeSnapshot snap, boolean showingHint) {
            this.node = node;
            this.ref = ref;
            this.snapshotId = snapshotId;
            this.className = snap.className;
            this.packageName = snap.packageName;
            this.text = snap.text;
            this.contentDesc = snap.contentDesc;
            this.resourceId = snap.resourceId;
            this.left = snap.left;
            this.top = snap.top;
            this.right = snap.right;
            this.bottom = snap.bottom;
            this.clickable = snap.clickable;
            this.scrollable = snap.scrollable;
            this.enabled = snap.enabled;
            this.focused = snap.focused;
            this.selected = snap.selected;
            this.checked = snap.checked;
            this.editable = snap.editable;
            this.showingHint = showingHint;
        }

        int centerX() {
            return left + (right - left) / 2;
        }

        int centerY() {
            return top + (bottom - top) / 2;
        }

        String toTargetJson(int displayW, int displayH) {
            int cx = clampCoord(centerX(), displayW);
            int cy = clampCoord(centerY(), displayH);
            StringBuilder sb = new StringBuilder(192);
            sb.append("{\"ref\":");
            if (ref != null && !ref.isEmpty()) {
                sb.append('"').append(ShimLogic.escapeJsonString(ref)).append('"');
            } else {
                sb.append("null");
            }
            sb.append(",\"class\":\"").append(ShimLogic.escapeJsonString(className))
              .append("\",\"text\":\"").append(ShimLogic.escapeJsonString(text))
              .append("\",\"content_desc\":\"").append(ShimLogic.escapeJsonString(contentDesc))
              .append("\",\"resource_id\":\"").append(ShimLogic.escapeJsonString(resourceId))
              .append("\",\"bounds\":[").append(left).append(',').append(top)
              .append(',').append(right).append(',').append(bottom)
              .append("],\"center\":[").append(cx).append(',').append(cy).append("]}");
            return sb.toString();
        }
    }

    private static int clampCoord(int coord, int maxDim) {
        if (maxDim <= 0) {
            return Math.max(0, coord);
        }
        if (coord < 0) {
            return 0;
        }
        return Math.min(coord, maxDim - 1);
    }

    private static final class ResolveResult {
        final boolean ok;
        final String code;
        final String error;
        final LiveNodeMatch match;
        final boolean rootsEmpty;

        private ResolveResult(boolean ok, String code, String error, LiveNodeMatch match, boolean rootsEmpty) {
            this.ok = ok;
            this.code = code;
            this.error = error;
            this.match = match;
            this.rootsEmpty = rootsEmpty;
        }

        static ResolveResult found(LiveNodeMatch match) {
            return new ResolveResult(true, null, null, match, false);
        }

        static ResolveResult missing(String code, String error, boolean rootsEmpty) {
            return new ResolveResult(false, code, error, null, rootsEmpty);
        }
    }

    private static final class SearchState {
        final Rect bounds = new Rect();
        int visited;
        int matchIdx;
        LiveNodeMatch best;
        List<AccessibilityNodeInfo> deferred;
        final List<ShimLogic.UiNodeSnapshot> matchingSnaps = new ArrayList<>();
        final List<AccessibilityNodeInfo> matchingNodes = new ArrayList<>();
    }

    private static ShimLogic.UiNodeSnapshot snapshotOf(AccessibilityNodeInfo node, Rect bounds,
                                                       int siblingCount, int childIndex) {
        node.getBoundsInScreen(bounds);
        return new ShimLogic.UiNodeSnapshot(
                bounds.left, bounds.top, bounds.right, bounds.bottom,
                seqToString(node.getClassName()),
                seqToString(node.getPackageName()),
                seqToString(node.getText()),
                seqToString(node.getContentDescription()),
                seqToString(node.getViewIdResourceName()),
                node.isClickable(),
                node.isScrollable(),
                node.isEnabled(),
                node.isFocused(),
                node.isSelected(),
                node.isChecked(),
                node.isEditable(),
                siblingCount,
                childIndex);
    }

    private static boolean isShowingHint(AccessibilityNodeInfo node) {
        if (Build.VERSION.SDK_INT >= 26) {
            return node.isShowingHintText();
        }
        return false;
    }

    private ResolveResult resolveLiveSelector(int displayId, ShimLogic.UiSelector sel,
                                              boolean keepNode, boolean retryIfEmptyOnFresh) {
        if (sel.ref != null) {
            ShimLogic.RefLookupResult lookup = snapshotCache.resolve(displayId, sel.snapshotId, sel.ref);
            if (!lookup.ok) {
                return ResolveResult.missing(lookup.code, lookup.error, false);
            }
            return resolveLiveWithCachedRef(displayId, sel, lookup, keepNode, retryIfEmptyOnFresh);
        }
        return resolveLiveByPredicate(displayId, sel, keepNode, retryIfEmptyOnFresh);
    }

    private ResolveResult resolveLiveWithCachedRef(int displayId, ShimLogic.UiSelector sel,
                                                   ShimLogic.RefLookupResult lookup,
                                                   boolean keepNode, boolean retryIfEmptyOnFresh) {
        for (int attempt = 0; attempt < 2; attempt++) {
            UiAutomation curUia = null;
            List<AccessibilityNodeInfo> roots = null;
            SearchState st = new SearchState();
            if (keepNode) {
                st.deferred = new ArrayList<>();
            }
            boolean transferred = false;
            boolean deferredHasRoots = false;
            try {
                curUia = getOrEnsureUiAutomation();
                if (curUia == null) {
                    return ResolveResult.missing("rpc_failed", "daemon shutting down", false);
                }
                synchronized (uiAutoLock) {
                    if (closed) {
                        return ResolveResult.missing("rpc_failed", "daemon shutting down", false);
                    }
                    curUia = uiAutoCoordinator.getLocked();
                    if (curUia == null) {
                        throw new IllegalStateException("UiAutomation disconnected concurrently");
                    }
                    roots = collectRootsLocked(curUia, displayId);
                    if (retryIfEmptyOnFresh && attempt == 0 && roots.isEmpty()) {
                        // Retry once after cold connect.
                    } else {
                        if (st.deferred != null) {
                            st.deferred.addAll(roots);
                            deferredHasRoots = true;
                        }
                        String targetSig = ShimLogic.refIdentitySignature(
                                lookup.target.className, lookup.target.resourceId,
                                lookup.target.text, lookup.target.contentDesc,
                                lookup.target.clickable, lookup.target.enabled);
                        for (AccessibilityNodeInfo root : roots) {
                            if (root == null || st.visited >= UI_TREE_MAX_VISITED_SAFETY) {
                                continue;
                            }
                            searchCachedRefLocked(root, 0, -1, -1, lookup.target, targetSig, keepNode, st);
                        }
                        ShimLogic.RefMatchResult picked = ShimLogic.selectCachedRefIndex(
                                lookup.target, st.matchingSnaps, sel);
                        if (picked.ok()) {
                            AccessibilityNodeInfo pickedNode = keepNode ? st.matchingNodes.get(picked.index) : null;
                            ShimLogic.UiNodeSnapshot pickedSnap = st.matchingSnaps.get(picked.index);
                            st.best = new LiveNodeMatch(pickedNode, lookup.target.ref, lookup.snapshotId,
                                    pickedSnap, keepNode && isShowingHint(pickedNode));
                            transferred = true;
                            return ResolveResult.found(st.best);
                        }
                        return ResolveResult.missing(picked.code, picked.error, roots.isEmpty());
                    }
                }
                if (roots != null) {
                    for (AccessibilityNodeInfo r : roots) {
                        recycleQuietly(r);
                    }
                    roots = null;
                }
                SystemClock.sleep(UI_AUTO_INITIAL_RETRY_SLEEP_MS);
            } catch (IllegalStateException | DeadObjectException e) {
                reconnectUiAutomationIfCurrent(curUia);
                if (attempt == 1) {
                    return ResolveResult.missing("rpc_failed",
                            "UiAutomation failed: " + e.getMessage(), false);
                }
            } catch (RuntimeException e) {
                if (e.getCause() instanceof DeadObjectException && attempt == 0) {
                    reconnectUiAutomationIfCurrent(curUia);
                } else {
                    throw e;
                }
            } finally {
                AccessibilityNodeInfo keptNode = (transferred && st.best != null) ? st.best.node : null;
                if (st.deferred != null) {
                    for (AccessibilityNodeInfo n : st.deferred) {
                        if (n != null && n != keptNode) {
                            recycleQuietly(n);
                        }
                    }
                    st.deferred.clear();
                } else if (!transferred && st.best != null && st.best.node != null) {
                    recycleQuietly(st.best.node);
                    st.best.node = null;
                }
                if (roots != null && !deferredHasRoots) {
                    for (AccessibilityNodeInfo r : roots) {
                        if (r != null && r != keptNode) {
                            recycleQuietly(r);
                        }
                    }
                }
                if (!transferred && st.best != null) {
                    st.best.node = null;
                }
            }
        }
        return ResolveResult.missing("ref_vanished", "ref '" + sel.ref + "' unavailable", true);
    }

    private static void searchCachedRefLocked(AccessibilityNodeInfo node, int depth,
                                              int siblingCount, int childIndex,
                                              ShimLogic.CachedRefTarget target,
                                              String targetSig,
                                              boolean keepNode, SearchState st) {
        if (st.visited >= UI_TREE_MAX_VISITED_SAFETY || !node.isVisibleToUser()) {
            return;
        }
        st.visited++;
        ShimLogic.UiNodeSnapshot snap = snapshotOf(node, st.bounds, siblingCount, childIndex);
        if (snap.right > snap.left && snap.bottom > snap.top
                && ShimLogic.isMeaningfulUiNode(snap.left, snap.top, snap.right, snap.bottom,
                        snap.text, snap.contentDesc, snap.resourceId,
                        snap.clickable, snap.scrollable, snap.focused,
                        snap.selected, snap.checked, snap.editable)) {
            String sig = ShimLogic.refIdentitySignature(snap.className, snap.resourceId,
                    snap.text, snap.contentDesc, snap.clickable, snap.enabled);
            if (targetSig.equals(sig)
                    && (target.packageName.isEmpty() || target.packageName.equals(snap.packageName))) {
                st.matchingSnaps.add(snap);
                st.matchingNodes.add(keepNode ? node : null);
            }
        }
        if (depth + 1 >= UI_SEARCH_MAX_DEPTH) {
            return;
        }
        int childCount = node.getChildCount();
        for (int i = 0; i < childCount; i++) {
            if (st.visited >= UI_TREE_MAX_VISITED_SAFETY) {
                break;
            }
            AccessibilityNodeInfo child = node.getChild(i);
            if (child == null) { continue; }
            if (st.deferred != null) {
                st.deferred.add(child);
                searchCachedRefLocked(child, depth + 1, childCount, i, target, targetSig, keepNode, st);
            } else {
                try {
                    searchCachedRefLocked(child, depth + 1, childCount, i, target, targetSig, keepNode, st);
                } finally {
                    recycleQuietly(child);
                }
            }
        }
    }

    private ResolveResult resolveLiveByPredicate(int displayId, ShimLogic.UiSelector sel,
                                                 boolean keepNode, boolean retryIfEmptyOnFresh) {
        for (int attempt = 0; attempt < 2; attempt++) {
            UiAutomation curUia = null;
            List<AccessibilityNodeInfo> roots = null;
            SearchState st = new SearchState();
            boolean transferred = false;
            try {
                curUia = getOrEnsureUiAutomation();
                if (curUia == null) {
                    return ResolveResult.missing("rpc_failed", "daemon shutting down", false);
                }
                synchronized (uiAutoLock) {
                    if (closed) {
                        return ResolveResult.missing("rpc_failed", "daemon shutting down", false);
                    }
                    curUia = uiAutoCoordinator.getLocked();
                    if (curUia == null) {
                        throw new IllegalStateException("UiAutomation disconnected concurrently");
                    }
                    roots = collectRootsLocked(curUia, displayId);
                    if (retryIfEmptyOnFresh && attempt == 0 && roots.isEmpty()) {
                        // Retry once after cold connect.
                    } else {
                        for (AccessibilityNodeInfo root : roots) {
                            if (root == null || st.best != null || st.visited >= UI_TREE_MAX_VISITED_SAFETY) {
                                continue;
                            }
                            searchByPredicateLocked(root, 0, sel, keepNode, st);
                        }
                        if (st.best != null) {
                            transferred = true;
                            return ResolveResult.found(st.best);
                        }
                        return ResolveResult.missing("not_found",
                                "no live node matched selector (index=" + sel.index + ")",
                                roots.isEmpty());
                    }
                }
                if (roots != null) {
                    for (AccessibilityNodeInfo r : roots) {
                        recycleQuietly(r);
                    }
                    roots = null;
                }
                SystemClock.sleep(UI_AUTO_INITIAL_RETRY_SLEEP_MS);
            } catch (IllegalStateException | DeadObjectException e) {
                reconnectUiAutomationIfCurrent(curUia);
                if (attempt == 1) {
                    return ResolveResult.missing("rpc_failed",
                            "UiAutomation failed: " + e.getMessage(), false);
                }
            } catch (RuntimeException e) {
                if (e.getCause() instanceof DeadObjectException && attempt == 0) {
                    reconnectUiAutomationIfCurrent(curUia);
                } else {
                    throw e;
                }
            } finally {
                AccessibilityNodeInfo keptNode = (transferred && st.best != null) ? st.best.node : null;
                if (!transferred && st.best != null && st.best.node != null) {
                    recycleQuietly(st.best.node);
                    st.best.node = null;
                }
                if (roots != null) {
                    for (AccessibilityNodeInfo r : roots) {
                        if (r != null && r != keptNode) {
                            recycleQuietly(r);
                        }
                    }
                }
            }
        }
        return ResolveResult.missing("not_found", "no live node matched selector", true);
    }

    private static void searchByPredicateLocked(AccessibilityNodeInfo node, int depth,
                                                ShimLogic.UiSelector sel,
                                                boolean keepNode, SearchState st) {
        if (st.best != null || st.visited >= UI_TREE_MAX_VISITED_SAFETY || !node.isVisibleToUser()) {
            return;
        }
        st.visited++;
        ShimLogic.UiNodeSnapshot snap = snapshotOf(node, st.bounds, -1, -1);
        if (snap.right > snap.left && snap.bottom > snap.top
                && ShimLogic.matchesSelector(sel, snap.className, snap.text, snap.contentDesc,
                        snap.resourceId, snap.clickable, snap.enabled)) {
            if (st.matchIdx == sel.index) {
                st.best = new LiveNodeMatch(keepNode ? node : null, null, null, snap,
                        keepNode && isShowingHint(node));
                return;
            }
            st.matchIdx++;
        }
        if (depth + 1 >= UI_SEARCH_MAX_DEPTH) {
            return;
        }
        int childCount = node.getChildCount();
        for (int i = 0; i < childCount; i++) {
            if (st.best != null || st.visited >= UI_TREE_MAX_VISITED_SAFETY) {
                break;
            }
            AccessibilityNodeInfo child = node.getChild(i);
            if (child == null) { continue; }
            try {
                searchByPredicateLocked(child, depth + 1, sel, keepNode, st);
            } finally {
                if (st.best == null || st.best.node != child) {
                    recycleQuietly(child);
                }
            }
        }
    }

    private long computeUiTreeFingerprint(int displayId) {
        for (int attempt = 0; attempt < 2; attempt++) {
            UiAutomation curUia = null;
            List<AccessibilityNodeInfo> roots = null;
            try {
                curUia = getOrEnsureUiAutomation();
                if (curUia == null) {
                    return 0L;
                }
                synchronized (uiAutoLock) {
                    if (closed) {
                        return 0L;
                    }
                    curUia = uiAutoCoordinator.getLocked();
                    if (curUia == null) {
                        throw new IllegalStateException("UiAutomation disconnected concurrently");
                    }
                    roots = collectRootsLocked(curUia, displayId);
                    ShimLogic.Fnv1a64 hasher = new ShimLogic.Fnv1a64();
                    Rect bounds = new Rect();
                    int[] visited = new int[]{0};
                    for (AccessibilityNodeInfo root : roots) {
                        if (root == null || visited[0] >= UI_FINGERPRINT_MAX_NODES) {
                            continue;
                        }
                        hashUiNodeLocked(root, 0, bounds, visited, hasher);
                    }
                    return hasher.digest();
                }
            } catch (IllegalStateException | DeadObjectException e) {
                reconnectUiAutomationIfCurrent(curUia);
                if (attempt == 1) {
                    throw new IllegalStateException("UiAutomation fingerprint failed: " + e.getMessage(), e);
                }
            } catch (RuntimeException e) {
                if (e.getCause() instanceof DeadObjectException && attempt == 0) {
                    reconnectUiAutomationIfCurrent(curUia);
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
        return 0L;
    }

    private static void hashUiNodeLocked(AccessibilityNodeInfo node, int depth, Rect bounds,
                                         int[] visited, ShimLogic.Fnv1a64 hasher) {
        if (visited[0] >= UI_FINGERPRINT_MAX_NODES || !node.isVisibleToUser()) {
            return;
        }
        visited[0]++;
        node.getBoundsInScreen(bounds);
        hasher.updateInt(depth);
        hasher.updateString(seqToString(node.getClassName()));
        hasher.updateString(seqToString(node.getText()));
        hasher.updateString(seqToString(node.getContentDescription()));
        hasher.updateString(seqToString(node.getViewIdResourceName()));
        hasher.updateInt(bounds.left);
        hasher.updateInt(bounds.top);
        hasher.updateInt(bounds.right);
        hasher.updateInt(bounds.bottom);
        hasher.updateBool(node.isClickable());
        hasher.updateBool(node.isEnabled());
        hasher.updateBool(node.isFocused());
        hasher.updateBool(node.isChecked());
        hasher.updateBool(node.isSelected());
        if (depth + 1 >= UI_SEARCH_MAX_DEPTH) {
            return;
        }
        int childCount = node.getChildCount();
        for (int i = 0; i < childCount; i++) {
            if (visited[0] >= UI_FINGERPRINT_MAX_NODES) {
                break;
            }
            AccessibilityNodeInfo child = node.getChild(i);
            if (child == null) { continue; }
            try {
                hashUiNodeLocked(child, depth + 1, bounds, visited, hasher);
            } finally {
                recycleQuietly(child);
            }
        }
    }

    @TargetApi(29)
    private Long captureVisualFingerprint(int displayId) {
        if (displayId != 0 || Build.VERSION.SDK_INT < 29) {
            return null;
        }
        IBinder token = primaryPhysicalDisplayToken();
        if (token == null) {
            return null;
        }
        BinderShim.DisplayInfo info = BinderShim.displayManager().getDisplayInfo(displayId);
        int displayW = (info != null && info.width > 0) ? info.width : 0;
        int displayH = (info != null && info.height > 0) ? info.height : 0;
        int reqW = 0;
        int reqH = 0;
        float reqScale = 1.0f;
        if (displayW > 0 && displayH > 0) {
            int[] sz = ShimLogic.computeScaledSize(displayW, displayH, VISUAL_FINGERPRINT_MAX_SIZE);
            reqW = sz[0];
            reqH = sz[1];
            reqScale = ShimLogic.computeFrameScale(displayW, displayH, VISUAL_FINGERPRINT_MAX_SIZE);
        }
        String[] classes = Build.VERSION.SDK_INT >= 34
                ? new String[]{"android.window.ScreenCapture", "android.view.SurfaceControl"}
                : new String[]{"android.view.SurfaceControl", "android.window.ScreenCapture"};
        for (String clsName : classes) {
            Bitmap rawBmp = null;
            Bitmap scaledBmp = null;
            try {
                Class<?> capCls = Class.forName(clsName);
                Class<?> argsCls = Class.forName(clsName + "$DisplayCaptureArgs");
                Class<?> builderCls = Class.forName(clsName + "$DisplayCaptureArgs$Builder");
                rawBmp = captureDisplayBitmap(capCls, argsCls, builderCls, token, null, reqW, reqH, reqScale);
                if (rawBmp == null || rawBmp.getWidth() <= 0 || rawBmp.getHeight() <= 0) {
                    continue;
                }
                scaledBmp = maybeScaleBitmap(rawBmp, VISUAL_FINGERPRINT_MAX_SIZE);
                int w = scaledBmp.getWidth();
                int h = scaledBmp.getHeight();
                long byteCount = (long) w * (long) h * 4L;
                if (w <= 0 || h <= 0 || byteCount <= 0L || byteCount > 64L * 64L * 4L * 4L) {
                    continue;
                }
                ByteBuffer bb = ByteBuffer.allocate((int) byteCount);
                scaledBmp.copyPixelsToBuffer(bb);
                ShimLogic.Fnv1a64 hasher = new ShimLogic.Fnv1a64();
                hasher.updateInt(w);
                hasher.updateInt(h);
                byte[] pixels = bb.array();
                hasher.updateBytes(pixels, 0, pixels.length);
                return Long.valueOf(hasher.digest());
            } catch (Throwable ignored) {
                // Visual change fallback is best-effort.
            } finally {
                if (scaledBmp != null && scaledBmp != rawBmp) {
                    scaledBmp.recycle();
                }
                if (rawBmp != null) {
                    rawBmp.recycle();
                }
            }
        }
        return null;
    }

    // ---------- HYD1_RPC_WAIT (16) ----------

    private static final class WaitOutcome {
        final boolean ok;
        final String code;
        final String error;
        final String json;

        WaitOutcome(boolean ok, String code, String error, String json) {
            this.ok = ok;
            this.code = code;
            this.error = error;
            this.json = json;
        }
    }

    private RpcOutcome handleWait(ShimLogic.WaitReq req, BooleanSupplier cancelled) {
        WaitOutcome out = executeWait(req, 0L, cancelled);
        return RpcOutcome.okJson(out.json);
    }

    private WaitOutcome executeWait(ShimLogic.WaitReq req, long deadlineOverrideMs, BooleanSupplier cancelled) {
        long startMs = SystemClock.elapsedRealtime();
        if (isCancelled(cancelled)) {
            return waitError(req.mode, cancelCode(), startMs, cancelMessage());
        }
        long timeoutMs = req.timeoutMs;
        if (deadlineOverrideMs > 0L) {
            timeoutMs = Math.min(timeoutMs, Math.max(0L, deadlineOverrideMs - startMs));
        }
        if (timeoutMs <= 0L) {
            return waitError(req.mode, "timeout", startMs, "wait timeout budget exhausted");
        }
        long deadlineMs = startMs + timeoutMs;

        AcquiredUi acquired = acquireUiAutomation();
        if (acquired == null) {
            return waitError(req.mode, "rpc_failed", startMs, "daemon shutting down");
        }
        AccessibilityWaiter waiter = new AccessibilityWaiter(startMs);
        waitListeners.add(waiter);
        try {
            if ("for".equals(req.mode)) {
                return executeWaitFor(req, startMs, deadlineMs, acquired.fresh, waiter, cancelled);
            } else if ("idle".equals(req.mode)) {
                return executeWaitIdle(req, startMs, deadlineMs, waiter, cancelled);
            } else {
                return executeWaitChange(req, startMs, deadlineMs, acquired.fresh, waiter, cancelled);
            }
        } finally {
            waitListeners.remove(waiter);
            releaseUiAutomation();
        }
    }

    private WaitOutcome executeWaitFor(ShimLogic.WaitReq req, long startMs, long deadlineMs,
                                       boolean fresh, AccessibilityWaiter waiter, BooleanSupplier cancelled) {
        if (fresh) {
            // Give a freshly connected UiAutomation one short window before trusting an empty tree (e.g. gone).
            long rem = deadlineMs - SystemClock.elapsedRealtime();
            if (rem > 0L && !isCancelled(cancelled)) {
                try {
                    waiter.awaitSlice(Math.min(rem, UI_AUTO_INITIAL_RETRY_SLEEP_MS), cancelled, closed);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    return waitError(req.mode, "cancelled", startMs, "wait cancelled");
                }
            }
            waiter.clearEventFlags();
        }

        boolean hasSelector = req.selector != null;
        boolean hasActivity = req.activity != null && !req.activity.isEmpty();
        final String[] lastFgComponent = new String[]{""};
        final ResolveResult[] lastSelRes = new ResolveResult[]{null};

        ShimLogic.WaitLoopResult loopRes = ShimLogic.runWaitForLoop(
                hasSelector,
                hasActivity,
                startMs,
                deadlineMs,
                SystemClock::elapsedRealtime,
                () -> isCancelled(cancelled),
                new ShimLogic.WaitForDriver() {
                    @Override
                    public ShimLogic.WaitCheckResult checkSelector() {
                        ResolveResult res = resolveLiveSelector(req.displayId, req.selector, false, false);
                        lastSelRes[0] = res;
                        if ("stale_ref".equals(res.code)) {
                            return ShimLogic.WaitCheckResult.fail("stale_ref", res.error);
                        }
                        if ("rpc_failed".equals(res.code)) {
                            return ShimLogic.WaitCheckResult.fail("rpc_failed", res.error);
                        }
                        switch (req.condition) {
                            case "present":
                                return ShimLogic.WaitCheckResult.ok(res.ok);
                            case "gone":
                                return ShimLogic.WaitCheckResult.ok(!res.ok);
                            case "enabled":
                                return ShimLogic.WaitCheckResult.ok(res.ok && res.match.enabled);
                            case "focused":
                                return ShimLogic.WaitCheckResult.ok(res.ok && res.match.focused);
                            default:
                                return ShimLogic.WaitCheckResult.fail("invalid_config",
                                        "unsupported wait condition: " + req.condition);
                        }
                    }

                    @Override
                    public ShimLogic.WaitCheckResult checkActivity() {
                        ComponentName fgCn = queryForegroundComponentName();
                        String fgComponent = "";
                        String fgShort = "";
                        if (fgCn != null) {
                            String fgPkg = fgCn.getPackageName();
                            String fgCls = fgCn.getClassName();
                            if (fgPkg != null && !fgPkg.isEmpty()) {
                                fgComponent = (fgCls != null && !fgCls.isEmpty())
                                        ? (fgPkg + "/" + fgCls) : fgPkg;
                            }
                            String s = fgCn.flattenToShortString();
                            if (s != null) {
                                fgShort = s;
                            }
                        }
                        lastFgComponent[0] = fgComponent;
                        String lastPkg;
                        String lastCls;
                        synchronized (waiter.monitor) {
                            lastPkg = waiter.lastWindowStatePkg;
                            lastCls = waiter.lastWindowStateCls;
                        }
                        boolean ok = ShimLogic.matchesActivity(
                                fgComponent, fgShort, lastPkg, lastCls, req.activity);
                        return ShimLogic.WaitCheckResult.ok(ok);
                    }

                    @Override
                    public int awaitSlice(long sliceMs) throws InterruptedException {
                        return waiter.awaitSlice(sliceMs, cancelled, closed);
                    }

                    @Override
                    public void cleanup() {
                        waitListeners.remove(waiter);
                    }
                });

        if (!loopRes.ok) {
            String errCode = (closed && "cancelled".equals(loopRes.code)) ? "rpc_failed" : loopRes.code;
            String errMsg = (closed && "cancelled".equals(loopRes.code)) ? "daemon shutting down" : loopRes.error;
            return waitError(req.mode, errCode, startMs, errMsg);
        }
        StringBuilder sb = new StringBuilder(192);
        sb.append("{\"ok\":true,\"dispatched\":false,\"mode\":\"for\",\"matched\":true,\"elapsed_ms\":")
          .append(loopRes.elapsedMs)
          .append(",\"condition\":\"").append(ShimLogic.escapeJsonString(req.condition)).append('"');
        if (hasActivity) {
            String act = !lastFgComponent[0].isEmpty() ? lastFgComponent[0] : req.activity;
            sb.append(",\"activity\":\"").append(ShimLogic.escapeJsonString(act)).append('"');
        }
        ResolveResult res = lastSelRes[0];
        if (res != null && res.ok && res.match != null) {
            BinderShim.DisplayInfo d = BinderShim.displayManager().getDisplayInfo(req.displayId);
            int dw = d != null ? d.width : 0;
            int dh = d != null ? d.height : 0;
            sb.append(",\"target\":").append(res.match.toTargetJson(dw, dh));
        }
        sb.append('}');
        return new WaitOutcome(true, null, null, sb.toString());
    }

    private WaitOutcome executeWaitIdle(ShimLogic.WaitReq req, long startMs, long deadlineMs,
                                        AccessibilityWaiter waiter, BooleanSupplier cancelled) {
        waiter.resetIdleBase(SystemClock.elapsedRealtime());
        while (true) {
            if (isCancelled(cancelled)) {
                return waitError(req.mode, cancelCode(), startMs, cancelMessage());
            }
            long now = SystemClock.elapsedRealtime();
            if (now >= deadlineMs) {
                return waitError(req.mode, "timeout", startMs,
                        "timed out waiting for " + req.quietMs + "ms idle window");
            }
            long lastEv;
            synchronized (waiter.monitor) {
                lastEv = waiter.lastRelevantEventMs;
            }
            long quietElapsed = now - lastEv;
            if (quietElapsed >= req.quietMs) {
                long elapsed = Math.max(0L, now - startMs);
                String json = "{\"ok\":true,\"dispatched\":false,\"mode\":\"idle\",\"matched\":true,\"elapsed_ms\":"
                        + elapsed + ",\"quiet_ms\":" + req.quietMs + "}";
                return new WaitOutcome(true, null, null, json);
            }
            long remQuiet = req.quietMs - quietElapsed;
            long remTotal = deadlineMs - now;
            long waitMs = Math.min(Math.min(remQuiet, remTotal), ShimLogic.WAIT_CANCEL_POLL_SLICE_MS);
            synchronized (waiter.monitor) {
                if (!waiter.cancelled && !closed && !Thread.currentThread().isInterrupted()
                        && (cancelled == null || !cancelled.getAsBoolean())
                        && waiter.lastRelevantEventMs == lastEv) {
                    try {
                        waiter.monitor.wait(Math.max(1L, waitMs));
                    } catch (InterruptedException e) {
                        Thread.currentThread().interrupt();
                        return waitError(req.mode, "cancelled", startMs, "wait cancelled");
                    }
                }
                waiter.eventSeen = false;
                waiter.windowStateEventSeen = false;
                waiter.visualRelevantEventSeen = false;
            }
        }
    }

    private WaitOutcome executeWaitChange(ShimLogic.WaitReq req, long startMs, long deadlineMs,
                                          boolean fresh, AccessibilityWaiter waiter, BooleanSupplier cancelled) {
        if (fresh) {
            long rem = deadlineMs - SystemClock.elapsedRealtime();
            if (rem > 0L && !isCancelled(cancelled)) {
                try {
                    waiter.awaitSlice(Math.min(rem, UI_AUTO_INITIAL_RETRY_SLEEP_MS), cancelled, closed);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    return waitError(req.mode, "cancelled", startMs, "wait cancelled");
                }
            }
            waiter.clearEventFlags();
        }
        if (isCancelled(cancelled)) {
            return waitError(req.mode, cancelCode(), startMs, cancelMessage());
        }
        if (SystemClock.elapsedRealtime() >= deadlineMs) {
            return waitError(req.mode, "timeout", startMs, "timed out waiting for UI or visual change");
        }
        final long baseUiHash = computeUiTreeFingerprint(req.displayId);
        if (isCancelled(cancelled)) {
            return waitError(req.mode, cancelCode(), startMs, cancelMessage());
        }
        if (SystemClock.elapsedRealtime() >= deadlineMs) {
            return waitError(req.mode, "timeout", startMs, "timed out waiting for UI or visual change");
        }
        final Long baseVisualHash = captureVisualFingerprint(req.displayId);

        ShimLogic.WaitLoopResult loopRes = ShimLogic.runWaitChangeLoop(
                startMs,
                deadlineMs,
                VISUAL_CHANGE_POLL_MS,
                SystemClock::elapsedRealtime,
                () -> isCancelled(cancelled),
                new ShimLogic.WaitChangeDriver() {
                    @Override
                    public boolean uiChanged() {
                        return computeUiTreeFingerprint(req.displayId) != baseUiHash;
                    }

                    @Override
                    public boolean hasVisualBaseline() {
                        return baseVisualHash != null;
                    }

                    @Override
                    public boolean visualChanged() {
                        Long cur = captureVisualFingerprint(req.displayId);
                        return cur != null && !cur.equals(baseVisualHash);
                    }

                    @Override
                    public int awaitSlice(long sliceMs) throws InterruptedException {
                        return waiter.awaitSlice(sliceMs, cancelled, closed);
                    }

                    @Override
                    public void cleanup() {
                        waitListeners.remove(waiter);
                    }
                });

        if (!loopRes.ok) {
            String errCode = (closed && "cancelled".equals(loopRes.code)) ? "rpc_failed" : loopRes.code;
            String errMsg = (closed && "cancelled".equals(loopRes.code)) ? "daemon shutting down" : loopRes.error;
            return waitError(req.mode, errCode, startMs, errMsg);
        }
        String reason = loopRes.reason != null ? loopRes.reason : "ui_tree";
        String json = "{\"ok\":true,\"dispatched\":false,\"mode\":\"change\",\"matched\":true,\"elapsed_ms\":"
                + loopRes.elapsedMs + ",\"reason\":\"" + ShimLogic.escapeJsonString(reason) + "\"}";
        return new WaitOutcome(true, null, null, json);
    }

    private static WaitOutcome waitError(String mode, String code, long startMs, String error) {
        long elapsed = Math.max(0L, SystemClock.elapsedRealtime() - startMs);
        String safe = (error != null && !error.isEmpty()) ? error : code;
        String json = "{\"ok\":false,\"code\":\"" + ShimLogic.escapeJsonString(code)
                + "\",\"dispatched\":false,\"mode\":\"" + ShimLogic.escapeJsonString(mode)
                + "\",\"matched\":false,\"elapsed_ms\":" + elapsed
                + ",\"error\":\"" + ShimLogic.escapeJsonString(safe) + "\"}";
        return new WaitOutcome(false, code, safe, json);
    }

    private static String semanticResolveErrorCode(String code) {
        return "ref_vanished".equals(code) ? "stale_ref" : code;
    }

    // ---------- HYD1_RPC_SEMANTIC_ACTION (17) ----------

    private static final class SemanticOutcome {
        final boolean ok;
        final boolean dispatched;
        final String code;
        final String error;
        final String json;

        SemanticOutcome(boolean ok, boolean dispatched, String code, String error, String json) {
            this.ok = ok;
            this.dispatched = dispatched;
            this.code = code;
            this.error = error;
            this.json = json;
        }
    }

    private RpcOutcome handleSemanticAction(ShimLogic.SemanticActionReq req, BooleanSupplier cancelled) {
        long startMs = SystemClock.elapsedRealtime();
        long lockDeadlineMs = startMs + ShimLogic.DEFAULT_MUTATION_LOCK_TIMEOUT_MS;
        String lockErr = ShimLogic.acquireLockWithDeadline(
                mutationLock, lockDeadlineMs, SystemClock::elapsedRealtime, () -> isCancelled(cancelled));
        if (lockErr != null) {
            String code = "cancelled".equals(lockErr) ? cancelCode() : lockErr;
            String msg = "cancelled".equals(lockErr) ? cancelMessage() : "mutation lock timeout";
            return RpcOutcome.okJson(semanticError(req.action, code, false, startMs, 0, msg).json);
        }
        try {
            return RpcOutcome.okJson(executeSemanticActionLocked(req, 0L, cancelled).json);
        } finally {
            mutationLock.unlock();
        }
    }

    private static boolean supportsSetText(AccessibilityNodeInfo node) {
        if (node == null) {
            return false;
        }
        List<AccessibilityNodeInfo.AccessibilityAction> actions = node.getActionList();
        if (actions != null) {
            for (AccessibilityNodeInfo.AccessibilityAction action : actions) {
                if (action != null && action.getId() == AccessibilityNodeInfo.ACTION_SET_TEXT) {
                    return true;
                }
            }
        }
        return false;
    }

    private SemanticOutcome executeSemanticActionLocked(ShimLogic.SemanticActionReq req,
                                                        long deadlineOverrideMs,
                                                        BooleanSupplier cancelled) {
        long startMs = SystemClock.elapsedRealtime();
        boolean dispatched = false;
        if (isCancelled(cancelled)) {
            return semanticError(req.action, cancelCode(), false, startMs, 0, cancelMessage());
        }
        if (deadlineOverrideMs > 0L && startMs >= deadlineOverrideMs) {
            return semanticError(req.action, "timeout", false, startMs, 0,
                    "batch deadline exceeded before " + req.action);
        }
        AcquiredUi acquired = acquireUiAutomation();
        if (acquired == null) {
            return semanticError(req.action, "rpc_failed", false, startMs, 0, "daemon shutting down");
        }
        try {
            BinderShim.DisplayInfo d = BinderShim.displayManager().getDisplayInfo(req.displayId);
            int displayW = d != null ? d.width : 0;
            int displayH = d != null ? d.height : 0;
            switch (req.action) {
                case "tap": {
                    ResolveResult res = resolveLiveSelector(req.displayId, req.selector, false, acquired.fresh);
                    if (!res.ok) {
                        return semanticError(req.action, semanticResolveErrorCode(res.code), false, startMs, 0, res.error);
                    }
                    if (isCancelled(cancelled)) {
                        return semanticError(req.action, cancelCode(), false, startMs, 0, cancelMessage());
                    }
                    if (deadlineOverrideMs > 0L && SystemClock.elapsedRealtime() >= deadlineOverrideMs) {
                        return semanticError(req.action, "timeout", false, startMs, 0,
                                "batch deadline exceeded before tap");
                    }
                    if (res.match.snapshotId != null
                            && !snapshotCache.isLatest(req.displayId, res.match.snapshotId)) {
                        return semanticError(req.action, "stale_ref", false, startMs, 0,
                                "snapshot '" + res.match.snapshotId + "' became stale before tap");
                    }
                    int cx = clampCoord(res.match.centerX(), displayW);
                    int cy = clampCoord(res.match.centerY(), displayH);
                    synchronized (inputLock) {
                        if (isCancelled(cancelled)) {
                            return semanticError(req.action, cancelCode(), false, startMs, 0, cancelMessage());
                        }
                        if (deadlineOverrideMs > 0L && SystemClock.elapsedRealtime() >= deadlineOverrideMs) {
                            return semanticError(req.action, "timeout", false, startMs, 0,
                                    "batch deadline exceeded before tap");
                        }
                        dispatched = true;
                        String err = performTapLocked(cx, cy, req.displayId);
                        if (err != null) {
                            return semanticError(req.action, "rpc_failed", true, startMs, 0, err);
                        }
                    }
                    return semanticOk(req.action, true, startMs, 0, res.match.toTargetJson(displayW, displayH));
                }
                case "long_press": {
                    ResolveResult res = resolveLiveSelector(req.displayId, req.selector, false, acquired.fresh);
                    if (!res.ok) {
                        return semanticError(req.action, semanticResolveErrorCode(res.code), false, startMs, 0, res.error);
                    }
                    long rem = deadlineOverrideMs > 0L
                            ? (deadlineOverrideMs - SystemClock.elapsedRealtime()) : Long.MAX_VALUE;
                    String budgetErr = ShimLogic.checkGestureBudget(
                            rem, req.durationMs, deadlineOverrideMs > 0L, isCancelled(cancelled));
                    if (budgetErr != null) {
                        String errCode = "cancelled".equals(budgetErr) ? cancelCode() : "timeout";
                        String errMsg = "cancelled".equals(budgetErr)
                                ? cancelMessage() : "insufficient deadline budget for long_press";
                        return semanticError(req.action, errCode, false, startMs, 0, errMsg);
                    }
                    if (res.match.snapshotId != null
                            && !snapshotCache.isLatest(req.displayId, res.match.snapshotId)) {
                        return semanticError(req.action, "stale_ref", false, startMs, 0,
                                "snapshot '" + res.match.snapshotId + "' became stale before long_press");
                    }
                    int cx = clampCoord(res.match.centerX(), displayW);
                    int cy = clampCoord(res.match.centerY(), displayH);
                    synchronized (inputLock) {
                        long remLocked = deadlineOverrideMs > 0L
                                ? (deadlineOverrideMs - SystemClock.elapsedRealtime()) : Long.MAX_VALUE;
                        String lockedBudgetErr = ShimLogic.checkGestureBudget(
                                remLocked, req.durationMs, deadlineOverrideMs > 0L, isCancelled(cancelled));
                        if (lockedBudgetErr != null) {
                            String errCode = "cancelled".equals(lockedBudgetErr) ? cancelCode() : "timeout";
                            String errMsg = "cancelled".equals(lockedBudgetErr)
                                    ? cancelMessage() : "insufficient deadline budget for long_press";
                            return semanticError(req.action, errCode, false, startMs, 0, errMsg);
                        }
                        dispatched = true;
                        String err = performLongPressLocked(cx, cy, req.durationMs, req.displayId,
                                deadlineOverrideMs, cancelled);
                        if (err != null) {
                            String errCode = "timeout".equals(err) ? "timeout"
                                    : ("cancelled".equals(err) ? cancelCode() : "rpc_failed");
                            return semanticError(req.action, errCode, true, startMs, 0, err);
                        }
                    }
                    return semanticOk(req.action, true, startMs, 0, res.match.toTargetJson(displayW, displayH));
                }
                case "fill": {
                    ResolveResult res = resolveLiveSelector(req.displayId, req.selector, true, acquired.fresh);
                    if (!res.ok) {
                        return semanticError(req.action, semanticResolveErrorCode(res.code), false, startMs, 0, res.error);
                    }
                    final LiveNodeMatch match = res.match;
                    final AccessibilityNodeInfo fillNode = match.node;
                    final boolean canSetText = supportsSetText(fillNode);
                    final int cx = clampCoord(match.centerX(), displayW);
                    final int cy = clampCoord(match.centerY(), displayH);
                    final KeyEvent[][] preparedEvents = new KeyEvent[1][];
                    BooleanSupplier refStillValid = (match.snapshotId != null)
                            ? () -> snapshotCache.isLatest(req.displayId, match.snapshotId)
                            : null;
                    ShimLogic.FillOutcome fillOut;
                    try {
                        fillOut = ShimLogic.executeFill(
                                canSetText,
                                match.focused,
                                req.clear,
                                match.showingHint,
                                match.text,
                                req.value,
                                deadlineOverrideMs,
                                SystemClock::elapsedRealtime,
                                () -> isCancelled(cancelled),
                                refStillValid,
                                new ShimLogic.FillOps() {
                                    @Override
                                    public void focus() {
                                        fillNode.performAction(AccessibilityNodeInfo.ACTION_FOCUS);
                                    }

                                    @Override
                                    public boolean setText(String targetText) {
                                        Bundle args = new Bundle();
                                        args.putCharSequence(
                                                AccessibilityNodeInfo.ACTION_ARGUMENT_SET_TEXT_CHARSEQUENCE,
                                                targetText);
                                        return fillNode.performAction(
                                                AccessibilityNodeInfo.ACTION_SET_TEXT, args);
                                    }

                                    @Override
                                    public String checkFallbackTextMappable(String value) {
                                        synchronized (inputLock) {
                                            KeyEvent[] evs = prepareTextEventsLocked(value);
                                            if (evs == null) {
                                                return "unmappable character in text";
                                            }
                                            preparedEvents[0] = evs;
                                            return null;
                                        }
                                    }

                                    @Override
                                    public String tap() {
                                        synchronized (inputLock) {
                                            return performTapLocked(cx, cy, req.displayId);
                                        }
                                    }

                                    @Override
                                    public String selectAllAndDelete() {
                                        synchronized (inputLock) {
                                            if (!injectKeyChordLocked(KeyEvent.KEYCODE_A,
                                                    KeyEvent.META_CTRL_ON, req.displayId)) {
                                                return "injectInputEvent rejected select-all";
                                            }
                                            if (!BinderShim.pressReleaseKey(KeyEvent.KEYCODE_DEL,
                                                    req.displayId, BinderShim.INJECT_ASYNC)) {
                                                return "injectInputEvent rejected delete";
                                            }
                                            return null;
                                        }
                                    }

                                    @Override
                                    public String injectText(String value) {
                                        synchronized (inputLock) {
                                            KeyEvent[] evs = preparedEvents[0];
                                            if (evs == null) {
                                                evs = prepareTextEventsLocked(value);
                                            }
                                            if (evs == null) {
                                                return "unmappable character in text";
                                            }
                                            return injectPreparedEventsLocked(evs, req.displayId);
                                        }
                                    }
                                });
                    } finally {
                        if (match.node != null) {
                            recycleQuietly(match.node);
                            match.node = null;
                        }
                    }
                    dispatched = fillOut.dispatched;
                    if (fillOut.ok) {
                        return semanticOk(req.action, fillOut.dispatched, startMs, 0,
                                match.toTargetJson(displayW, displayH));
                    }
                    String errCode = (closed && "cancelled".equals(fillOut.code)) ? "rpc_failed" : fillOut.code;
                    String errMsg = (closed && "cancelled".equals(fillOut.code))
                            ? "daemon shutting down" : fillOut.error;
                    return semanticError(req.action, errCode, fillOut.dispatched, startMs, 0, errMsg);
                }
                case "scroll_to": {
                    ResolveResult initial = resolveLiveSelector(req.displayId, req.selector, false, acquired.fresh);
                    if (initial.ok) {
                        return semanticOk(req.action, false, startMs, 0,
                                initial.match.toTargetJson(displayW, displayH));
                    }
                    String initCode = semanticResolveErrorCode(initial.code);
                    if ("stale_ref".equals(initCode) || "rpc_failed".equals(initCode)) {
                        return semanticError(req.action, initCode, false, startMs, 0, initial.error);
                    }
                    if (displayW <= 0 || displayH <= 0) {
                        return semanticError(req.action, "rpc_failed", false, startMs, 0,
                                "display dimensions unavailable for scroll_to");
                    }
                    int x1;
                    int y1;
                    int x2;
                    int y2;
                    switch (req.direction) {
                        case "down":
                            x1 = displayW / 2; y1 = (displayH * 3) / 4;
                            x2 = displayW / 2; y2 = displayH / 4;
                            break;
                        case "up":
                            x1 = displayW / 2; y1 = displayH / 4;
                            x2 = displayW / 2; y2 = (displayH * 3) / 4;
                            break;
                        case "right":
                            x1 = (displayW * 3) / 4; y1 = displayH / 2;
                            x2 = displayW / 4; y2 = displayH / 2;
                            break;
                        case "left":
                            x1 = displayW / 4; y1 = displayH / 2;
                            x2 = (displayW * 3) / 4; y2 = displayH / 2;
                            break;
                        default:
                            return semanticError(req.action, "invalid_config", false, startMs, 0,
                                    "unsupported direction: " + req.direction);
                    }
                    ShimLogic.WaitReq settleReq = new ShimLogic.WaitReq(
                            "idle", req.displayId, SCROLL_TO_SETTLE_TIMEOUT_MS,
                            SCROLL_TO_SETTLE_QUIET_MS, "present", null, null);
                    int performed = 0;
                    for (int s = 1; s <= req.maxScrolls; s++) {
                        long rem = deadlineOverrideMs > 0L
                                ? (deadlineOverrideMs - SystemClock.elapsedRealtime()) : Long.MAX_VALUE;
                        String budgetErr = ShimLogic.checkGestureBudget(
                                rem, SCROLL_TO_SWIPE_DURATION_MS, deadlineOverrideMs > 0L, isCancelled(cancelled));
                        if (budgetErr != null) {
                            String errCode = "cancelled".equals(budgetErr) ? cancelCode() : "timeout";
                            String errMsg = "cancelled".equals(budgetErr)
                                    ? cancelMessage() : "insufficient deadline budget during scroll_to";
                            return semanticError(req.action, errCode, dispatched, startMs, performed, errMsg);
                        }
                        synchronized (inputLock) {
                            long remLocked = deadlineOverrideMs > 0L
                                    ? (deadlineOverrideMs - SystemClock.elapsedRealtime()) : Long.MAX_VALUE;
                            String lockedBudgetErr = ShimLogic.checkGestureBudget(
                                    remLocked, SCROLL_TO_SWIPE_DURATION_MS,
                                    deadlineOverrideMs > 0L, isCancelled(cancelled));
                            if (lockedBudgetErr != null) {
                                String errCode = "cancelled".equals(lockedBudgetErr) ? cancelCode() : "timeout";
                                String errMsg = "cancelled".equals(lockedBudgetErr)
                                        ? cancelMessage() : "insufficient deadline budget during scroll_to";
                                return semanticError(req.action, errCode, dispatched, startMs, performed, errMsg);
                            }
                            dispatched = true;
                            performed = s;
                            String swipeErr = performSwipeLocked(x1, y1, x2, y2,
                                    SCROLL_TO_SWIPE_DURATION_MS, req.displayId, deadlineOverrideMs, cancelled);
                            if (swipeErr != null) {
                                String errCode = "timeout".equals(swipeErr) ? "timeout"
                                        : ("cancelled".equals(swipeErr) ? cancelCode() : "rpc_failed");
                                String errMsg = "timeout".equals(swipeErr)
                                        ? "batch deadline exceeded during scroll_to"
                                        : ("cancelled".equals(swipeErr) ? cancelMessage() : swipeErr);
                                return semanticError(req.action, errCode, true, startMs, performed, errMsg);
                            }
                        }
                        executeWait(settleReq, deadlineOverrideMs, cancelled);
                        if (isCancelled(cancelled)) {
                            return semanticError(req.action, cancelCode(), true, startMs, performed, cancelMessage());
                        }
                        ResolveResult check = resolveLiveSelector(req.displayId, req.selector, false, false);
                        if (check.ok) {
                            return semanticOk(req.action, true, startMs, performed,
                                    check.match.toTargetJson(displayW, displayH));
                        }
                        String checkCode = semanticResolveErrorCode(check.code);
                        if ("stale_ref".equals(checkCode) || "rpc_failed".equals(checkCode)) {
                            return semanticError(req.action, checkCode, true, startMs, performed, check.error);
                        }
                    }
                    return semanticError(req.action, "not_found", true, startMs, performed,
                            "target not found after " + performed + " scrolls");
                }
                default:
                    return semanticError(req.action, "invalid_config", false, startMs, 0,
                            "unsupported semantic action: " + req.action);
            }
        } catch (Throwable t) {
            String msg = t.getMessage();
            String safe = (msg != null && !msg.isEmpty()) ? msg : t.getClass().getSimpleName();
            return semanticError(req.action, "rpc_failed", dispatched, startMs, 0, safe);
        } finally {
            if (dispatched) {
                recordMutation();
            }
            releaseUiAutomation();
        }
    }

    private static SemanticOutcome semanticOk(String action, boolean dispatched, long startMs,
                                              int scrolls, String targetJson) {
        long elapsed = Math.max(0L, SystemClock.elapsedRealtime() - startMs);
        String json = "{\"ok\":true,\"dispatched\":" + dispatched
                + ",\"action\":\"" + ShimLogic.escapeJsonString(action)
                + "\",\"elapsed_ms\":" + elapsed
                + ",\"scrolls\":" + scrolls
                + ",\"target\":" + targetJson + "}";
        return new SemanticOutcome(true, dispatched, null, null, json);
    }

    private static SemanticOutcome semanticError(String action, String code, boolean dispatched,
                                                 long startMs, int scrolls, String error) {
        long elapsed = Math.max(0L, SystemClock.elapsedRealtime() - startMs);
        String safe = (error != null && !error.isEmpty()) ? error : code;
        String json = "{\"ok\":false,\"code\":\"" + ShimLogic.escapeJsonString(code)
                + "\",\"dispatched\":" + dispatched
                + ",\"action\":\"" + ShimLogic.escapeJsonString(action)
                + "\",\"scrolls\":" + scrolls
                + ",\"elapsed_ms\":" + elapsed
                + ",\"error\":\"" + ShimLogic.escapeJsonString(safe) + "\"}";
        return new SemanticOutcome(false, dispatched, code, safe, json);
    }

    // ---------- HYD1_RPC_BATCH (18) ----------

    private RpcOutcome handleBatch(ShimLogic.BatchReq req, BooleanSupplier cancelled) {
        long startMs = SystemClock.elapsedRealtime();
        long deadlineMs = startMs + req.timeoutMs;
        boolean needMutationLock = ShimLogic.batchContainsMutation(req);
        boolean lockHeld = false;
        if (needMutationLock) {
            String lockErr = ShimLogic.acquireLockWithDeadline(
                    mutationLock, deadlineMs, SystemClock::elapsedRealtime, () -> isCancelled(cancelled));
            if (lockErr != null) {
                String code = "cancelled".equals(lockErr) ? cancelCode() : "timeout";
                String msg = "cancelled".equals(lockErr)
                        ? cancelMessage() : "batch deadline exceeded waiting for mutation lock";
                long elapsed = Math.max(0L, SystemClock.elapsedRealtime() - startMs);
                return RpcOutcome.okJson(structuredErrorJson(code, false, elapsed, msg));
            }
            lockHeld = true;
        }
        try {
            return executeBatchLocked(req, startMs, deadlineMs, cancelled);
        } finally {
            if (lockHeld) {
                mutationLock.unlock();
            }
        }
    }

    private RpcOutcome executeBatchLocked(ShimLogic.BatchReq req, long startMs, long deadlineMs,
                                          BooleanSupplier cancelled) {
        boolean anyDispatched = false;
        int failedStep = -1;
        String failCode = null;
        String failError = null;
        StringBuilder stepsJson = new StringBuilder(512);
        ShimLogic.BatchResponseBudget budget =
                new ShimLogic.BatchResponseBudget(ShimLogic.BATCH_STEPS_BYTE_BUDGET);

        for (int i = 0; i < req.steps.size(); i++) {
            ShimLogic.BatchStep step = req.steps.get(i);
            long stepStartMs = SystemClock.elapsedRealtime();
            boolean stepOk = false;
            boolean[] stepDispatchedRef = new boolean[]{false};
            String[] stepCodeOverride = new String[]{null};
            String stepCode = null;
            String stepError = null;
            String stepResultJson = null;

            if (isCancelled(cancelled)) {
                stepCode = cancelCode();
                stepError = cancelMessage();
            } else if (stepStartMs >= deadlineMs) {
                stepCode = "timeout";
                stepError = "batch deadline exceeded before step " + i;
            } else {
                try {
                    switch (step.op) {
                        case "tap":
                        case "swipe":
                        case "key":
                        case "text": {
                            RpcOutcome inOut = handleInputLocked(
                                    step.inputReq, deadlineMs, cancelled, stepDispatchedRef, stepCodeOverride);
                            if (inOut.status == 0) {
                                stepOk = true;
                                stepResultJson = new String(inOut.payload, StandardCharsets.UTF_8);
                            } else {
                                String payloadStr = new String(inOut.payload, StandardCharsets.UTF_8);
                                if (stepCodeOverride[0] != null) {
                                    stepCode = stepCodeOverride[0];
                                    stepError = payloadStr;
                                } else if ("timeout".equals(payloadStr)) {
                                    stepCode = "timeout";
                                    stepError = "batch deadline exceeded during " + step.op;
                                } else if ("cancelled".equals(payloadStr)) {
                                    stepCode = cancelCode();
                                    stepError = cancelMessage();
                                } else {
                                    stepCode = outcomeErrorCode(inOut.status);
                                    stepError = payloadStr;
                                }
                            }
                            break;
                        }
                        case "semantic": {
                            SemanticOutcome sem = executeSemanticActionLocked(
                                    step.semanticReq, deadlineMs, cancelled);
                            stepDispatchedRef[0] = sem.dispatched;
                            stepOk = sem.ok;
                            stepCode = sem.code;
                            stepError = sem.error;
                            stepResultJson = sem.json;
                            break;
                        }
                        case "open": {
                            RpcOutcome openOut = handleOpenUrlLocked(
                                    step.openUrlReq, deadlineMs, cancelled, stepDispatchedRef, stepCodeOverride);
                            if (openOut.status == 0) {
                                stepOk = true;
                                stepResultJson = new String(openOut.payload, StandardCharsets.UTF_8);
                            } else {
                                stepCode = stepCodeOverride[0] != null
                                        ? stepCodeOverride[0] : outcomeErrorCode(openOut.status);
                                stepError = new String(openOut.payload, StandardCharsets.UTF_8);
                            }
                            break;
                        }
                        case "launch": {
                            RpcOutcome launchOut = handleLaunchAppLocked(
                                    step.launchAppReq, deadlineMs, cancelled, stepDispatchedRef, stepCodeOverride);
                            if (launchOut.status == 0) {
                                stepOk = true;
                                stepResultJson = new String(launchOut.payload, StandardCharsets.UTF_8);
                            } else {
                                stepCode = stepCodeOverride[0] != null
                                        ? stepCodeOverride[0] : outcomeErrorCode(launchOut.status);
                                stepError = new String(launchOut.payload, StandardCharsets.UTF_8);
                            }
                            break;
                        }
                        case "wait": {
                            WaitOutcome waitOut = executeWait(step.waitReq, deadlineMs, cancelled);
                            stepOk = waitOut.ok;
                            stepCode = waitOut.code;
                            stepError = waitOut.error;
                            stepResultJson = waitOut.json;
                            break;
                        }
                        case "ui": {
                            RpcOutcome uiOut = handleUiTree(step.uiTreeReq);
                            if (uiOut.status == 0) {
                                stepOk = true;
                                stepResultJson = new String(uiOut.payload, StandardCharsets.UTF_8);
                            } else {
                                stepCode = outcomeErrorCode(uiOut.status);
                                stepError = new String(uiOut.payload, StandardCharsets.UTF_8);
                            }
                            break;
                        }
                        case "shot": {
                            RpcOutcome snapOut = handleSnapshot(step.snapshotReq);
                            if (snapOut.status == 0 && snapOut.payload.length >= ShimLogic.HYD1_SNAP_HEADER_LEN) {
                                int w = ShimLogic.getI32Be(snapOut.payload, 0);
                                int h = ShimLogic.getI32Be(snapOut.payload, 4);
                                int fmtCode = snapOut.payload[8] & 0xFF;
                                int imgLen = snapOut.payload.length - ShimLogic.HYD1_SNAP_HEADER_LEN;
                                long estB64Len = ((long) imgLen + 2L) / 3L * 4L;
                                if (estB64Len + 256L > budget.remaining()) {
                                    stepCode = "response_too_large";
                                    stepError = "batch response exceeded "
                                            + ShimLogic.MAX_BATCH_RESPONSE_BYTES + " byte budget";
                                } else {
                                    String fmtName = ShimLogic.snapshotFormatName(fmtCode);
                                    String b64 = ShimLogic.encodeBase64(snapOut.payload,
                                            ShimLogic.HYD1_SNAP_HEADER_LEN, imgLen);
                                    stepOk = true;
                                    stepResultJson = "{\"width\":" + w
                                            + ",\"height\":" + h
                                            + ",\"format\":\"" + fmtName
                                            + "\",\"bytes\":" + imgLen
                                            + ",\"data_b64\":\"" + b64 + "\"}";
                                }
                            } else {
                                stepCode = outcomeErrorCode(snapOut.status);
                                stepError = snapOut.status == 0
                                        ? "truncated snapshot payload"
                                        : new String(snapOut.payload, StandardCharsets.UTF_8);
                            }
                            break;
                        }
                        default:
                            stepCode = "invalid_config";
                            stepError = "unsupported batch op: " + step.op;
                            break;
                    }
                } catch (Throwable t) {
                    String msg = t.getMessage();
                    stepCode = (t instanceof IllegalArgumentException) ? "invalid_config" : "rpc_failed";
                    stepError = (msg != null && !msg.isEmpty()) ? msg : t.getClass().getSimpleName();
                }
            }

            boolean stepDispatched = stepDispatchedRef[0];
            anyDispatched |= stepDispatched;
            long stepElapsed = Math.max(0L, SystemClock.elapsedRealtime() - stepStartMs);
            StringBuilder stepFrag = new StringBuilder(stepResultJson != null ? stepResultJson.length() + 128 : 192);
            if (i > 0) {
                stepFrag.append(',');
            }
            stepFrag.append("{\"step_index\":").append(i)
                    .append(",\"op\":\"").append(ShimLogic.escapeJsonString(step.op))
                    .append("\",\"ok\":").append(stepOk)
                    .append(",\"elapsed_ms\":").append(stepElapsed)
                    .append(",\"dispatched\":").append(stepDispatched);
            if (stepOk) {
                if (stepResultJson != null) {
                    stepFrag.append(",\"result\":").append(stepResultJson);
                }
            } else {
                String safeCode = (stepCode != null && !stepCode.isEmpty()) ? stepCode : "rpc_failed";
                String safeErr = (stepError != null && !stepError.isEmpty()) ? stepError : safeCode;
                stepFrag.append(",\"code\":\"").append(ShimLogic.escapeJsonString(safeCode))
                        .append("\",\"error\":\"").append(ShimLogic.escapeJsonString(safeErr)).append('"');
                failedStep = i;
                failCode = safeCode;
                failError = safeErr;
            }
            stepFrag.append('}');

            String fragStr = stepFrag.toString();
            if (stepOk && !budget.tryAppendUtf8(stepsJson, fragStr)) {
                stepOk = false;
                failedStep = i;
                failCode = "response_too_large";
                failError = "batch response exceeded " + ShimLogic.MAX_BATCH_RESPONSE_BYTES + " byte budget";
                StringBuilder overflowFrag = new StringBuilder(192);
                if (i > 0) {
                    overflowFrag.append(',');
                }
                overflowFrag.append("{\"step_index\":").append(i)
                            .append(",\"op\":\"").append(ShimLogic.escapeJsonString(step.op))
                            .append("\",\"ok\":false,\"elapsed_ms\":").append(stepElapsed)
                            .append(",\"dispatched\":").append(stepDispatched)
                            .append(",\"code\":\"response_too_large\",\"error\":\"")
                            .append(ShimLogic.escapeJsonString(failError)).append("\"}");
                stepsJson.append(overflowFrag);
                break;
            } else if (!stepOk) {
                stepsJson.append(fragStr);
                break;
            }
        }

        int stepsBytes = stepsJson.toString().getBytes(StandardCharsets.UTF_8).length;
        String errorUiJson = null;
        String errorShotB64 = null;
        if (failedStep >= 0) {
            final int[] remBudget = new int[]{Math.max(0, ShimLogic.MAX_BATCH_RESPONSE_BYTES - stepsBytes - 1024)};
            final String[] uiHolder = new String[]{null};
            final String[] shotHolder = new String[]{null};
            ShimLogic.runCaptureOnError(
                    req.captureOnError,
                    deadlineMs,
                    SystemClock::elapsedRealtime,
                    () -> isCancelled(cancelled),
                    new ShimLogic.ErrorDiagnosticOps() {
                        @Override
                        public void captureUi() {
                            try {
                                RpcOutcome uiOut = handleUiTree(
                                        new ShimLogic.UiTreeReq(req.displayId, 48, ERROR_UI_MAX_NODES, false, true));
                                if (uiOut.status == 0
                                        && ShimLogic.shouldCaptureOnError(true, deadlineMs,
                                                SystemClock::elapsedRealtime, () -> isCancelled(cancelled))) {
                                    String candidate = new String(uiOut.payload, StandardCharsets.UTF_8);
                                    int uiBytes = candidate.getBytes(StandardCharsets.UTF_8).length + 16;
                                    if (uiBytes <= remBudget[0]) {
                                        uiHolder[0] = candidate;
                                        remBudget[0] -= uiBytes;
                                    }
                                }
                            } catch (Throwable ignored) {}
                        }

                        @Override
                        public void captureShot() {
                            if (remBudget[0] <= 64) {
                                return;
                            }
                            try {
                                RpcOutcome snapOut = handleSnapshot(new ShimLogic.SnapshotReq(
                                        req.displayId, ShimLogic.HYD1_SNAP_FMT_JPEG, 75, 720, null));
                                if (snapOut.status == 0
                                        && snapOut.payload.length > ShimLogic.HYD1_SNAP_HEADER_LEN
                                        && ShimLogic.shouldCaptureOnError(true, deadlineMs,
                                                SystemClock::elapsedRealtime, () -> isCancelled(cancelled))) {
                                    int imgLen = snapOut.payload.length - ShimLogic.HYD1_SNAP_HEADER_LEN;
                                    long estB64Len = ((long) imgLen + 2L) / 3L * 4L;
                                    if (estB64Len + 32L <= remBudget[0]) {
                                        shotHolder[0] = ShimLogic.encodeBase64(snapOut.payload,
                                                ShimLogic.HYD1_SNAP_HEADER_LEN, imgLen);
                                    }
                                }
                            } catch (Throwable ignored) {}
                        }
                    });
            errorUiJson = uiHolder[0];
            errorShotB64 = shotHolder[0];
        }

        long totalElapsed = Math.max(0L, SystemClock.elapsedRealtime() - startMs);
        StringBuilder out = new StringBuilder(stepsJson.length()
                + (errorUiJson != null ? errorUiJson.length() : 0)
                + (errorShotB64 != null ? errorShotB64.length() : 0)
                + 192);
        out.append("{\"ok\":").append(failedStep < 0)
           .append(",\"dispatched\":").append(anyDispatched)
           .append(",\"elapsed_ms\":").append(totalElapsed)
           .append(",\"steps\":[").append(stepsJson).append(']');
        if (failedStep >= 0) {
            out.append(",\"failed_step\":").append(failedStep)
               .append(",\"code\":\"").append(ShimLogic.escapeJsonString(failCode))
               .append("\",\"error\":\"").append(ShimLogic.escapeJsonString(failError)).append('"');
            if (errorUiJson != null) {
                out.append(",\"error_ui\":").append(errorUiJson);
            }
            if (errorShotB64 != null) {
                out.append(",\"error_shot_b64\":\"").append(errorShotB64).append('"');
            }
        }
        out.append('}');
        return RpcOutcome.okJson(out.toString());
    }

    private static String outcomeErrorCode(int status) {
        if (status == ShimLogic.HYD1_ERR_INVALID_CONFIG) {
            return "invalid_config";
        }
        if (status == ShimLogic.HYD1_ERR_DISPLAY_GONE) {
            return "display_gone";
        }
        return "rpc_failed";
    }

    // ---------- HYD1_RPC_INPUT (12) ----------

    private RpcOutcome handleInput(ShimLogic.InputReq req, BooleanSupplier cancelled) {
        long lockDeadlineMs = SystemClock.elapsedRealtime() + ShimLogic.DEFAULT_MUTATION_LOCK_TIMEOUT_MS;
        String lockErr = ShimLogic.acquireLockWithDeadline(
                mutationLock, lockDeadlineMs, SystemClock::elapsedRealtime, () -> isCancelled(cancelled));
        if (lockErr != null) {
            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED,
                    "cancelled".equals(lockErr) ? cancelMessage() : "mutation lock timeout");
        }
        try {
            return handleInputLocked(req, 0L, cancelled, new boolean[]{false}, new String[]{null});
        } finally {
            mutationLock.unlock();
        }
    }

    private RpcOutcome handleInputLocked(ShimLogic.InputReq req, long deadlineOverrideMs,
                                         BooleanSupplier cancelled, boolean[] dispatchedOut,
                                         String[] codeOut) {
        if (isCancelled(cancelled)) {
            codeOut[0] = cancelCode();
            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, cancelMessage());
        }
        if (deadlineOverrideMs > 0L && SystemClock.elapsedRealtime() >= deadlineOverrideMs) {
            codeOut[0] = "timeout";
            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, "timeout");
        }
        synchronized (inputLock) {
            if (isCancelled(cancelled)) {
                codeOut[0] = cancelCode();
                return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, cancelMessage());
            }
            if (deadlineOverrideMs > 0L && SystemClock.elapsedRealtime() >= deadlineOverrideMs) {
                codeOut[0] = "timeout";
                return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, "timeout");
            }
            try {
                switch (req.kind) {
                    case "tap": {
                        dispatchedOut[0] = true;
                        String err = performTapLocked(req.x, req.y, req.displayId);
                        if (err != null) {
                            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, err);
                        }
                        return RpcOutcome.okJson("{\"ok\":true}");
                    }
                    case "swipe": {
                        long rem = deadlineOverrideMs > 0L
                                ? (deadlineOverrideMs - SystemClock.elapsedRealtime()) : Long.MAX_VALUE;
                        String budgetErr = ShimLogic.checkGestureBudget(
                                rem, req.durationMs, deadlineOverrideMs > 0L, isCancelled(cancelled));
                        if (budgetErr != null) {
                            codeOut[0] = "cancelled".equals(budgetErr) ? cancelCode() : "timeout";
                            String msg = "cancelled".equals(budgetErr) ? cancelMessage() : "timeout";
                            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, msg);
                        }
                        dispatchedOut[0] = true;
                        String err = performSwipeLocked(req.x1, req.y1, req.x2, req.y2,
                                req.durationMs, req.displayId, deadlineOverrideMs, cancelled);
                        if (err != null) {
                            if ("timeout".equals(err)) {
                                codeOut[0] = "timeout";
                            } else if ("cancelled".equals(err)) {
                                codeOut[0] = cancelCode();
                            }
                            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, err);
                        }
                        return RpcOutcome.okJson("{\"ok\":true}");
                    }
                    case "key": {
                        dispatchedOut[0] = true;
                        if (!BinderShim.pressReleaseKey(req.keycode, req.displayId, BinderShim.INJECT_ASYNC)) {
                            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, "injectInputEvent rejected by Android");
                        }
                        return RpcOutcome.okJson("{\"ok\":true}");
                    }
                    case "text": {
                        final KeyEvent[][] prepared = new KeyEvent[1][];
                        ShimLogic.ActionOutcome textOut = ShimLogic.executeTextInput(
                                req.text,
                                deadlineOverrideMs,
                                SystemClock::elapsedRealtime,
                                () -> isCancelled(cancelled),
                                new ShimLogic.TextInputOps() {
                                    @Override
                                    public boolean hasMappableEvents(String text) {
                                        KeyEvent[] evs = prepareTextEventsLocked(text);
                                        if (evs == null) {
                                            return false;
                                        }
                                        prepared[0] = evs;
                                        return true;
                                    }

                                    @Override
                                    public String injectPreparedEvents() {
                                        dispatchedOut[0] = true;
                                        return injectPreparedEventsLocked(prepared[0], req.displayId);
                                    }
                                });
                        dispatchedOut[0] = textOut.dispatched;
                        if (!textOut.ok) {
                            codeOut[0] = (closed && "cancelled".equals(textOut.code)) ? "rpc_failed" : textOut.code;
                            String msg = (closed && "cancelled".equals(textOut.code))
                                    ? "daemon shutting down" : textOut.error;
                            int errStatus = "invalid_config".equals(textOut.code)
                                    ? ShimLogic.HYD1_ERR_INVALID_CONFIG : ShimLogic.HYD1_ERR_RPC_FAILED;
                            return RpcOutcome.err(errStatus, msg);
                        }
                        return RpcOutcome.okJson("{\"ok\":true}");
                    }
                    default:
                        codeOut[0] = "invalid_config";
                        return RpcOutcome.err(ShimLogic.HYD1_ERR_INVALID_CONFIG, "unsupported input kind: " + req.kind);
                }
            } finally {
                if (dispatchedOut[0]) {
                    recordMutation();
                }
            }
        }
    }

    private static String performTapLocked(float x, float y, int displayId) {
        long downTime = SystemClock.uptimeMillis();
        if (!injectTouch(downTime, downTime, MotionEvent.ACTION_DOWN, x, y, displayId)) {
            return "injectInputEvent rejected by Android";
        }
        if (!injectTouch(downTime, SystemClock.uptimeMillis(), MotionEvent.ACTION_UP, x, y, displayId)) {
            return "injectInputEvent rejected by Android";
        }
        return null;
    }

    private String performLongPressLocked(float x, float y, int durationMs, int displayId,
                                          long deadlineOverrideMs, BooleanSupplier cancelled) {
        if (isCancelled(cancelled)) {
            return "cancelled";
        }
        long downTime = SystemClock.uptimeMillis();
        if (!injectTouch(downTime, downTime, MotionEvent.ACTION_DOWN, x, y, displayId)) {
            return "injectInputEvent rejected by Android";
        }
        boolean aborted = false;
        boolean timedOut = false;
        boolean upOk = false;
        try {
            long targetMs = downTime + durationMs;
            synchronized (swipeCancelLock) {
                while (!isCancelled(cancelled)) {
                    long waitMs = targetMs - SystemClock.uptimeMillis();
                    if (waitMs <= 0L) {
                        break;
                    }
                    if (deadlineOverrideMs > 0L) {
                        long remDl = deadlineOverrideMs - SystemClock.elapsedRealtime();
                        if (remDl <= 0L) {
                            timedOut = true;
                            break;
                        }
                        waitMs = Math.min(waitMs, remDl);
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
            if (!timedOut && isCancelled(cancelled)) {
                aborted = true;
            }
        } finally {
            upOk = injectTouch(downTime, SystemClock.uptimeMillis(), MotionEvent.ACTION_UP, x, y, displayId);
        }
        if (timedOut) {
            return "timeout";
        }
        if (aborted) {
            return "cancelled";
        }
        return upOk ? null : "injectInputEvent rejected by Android";
    }

    private String performSwipeLocked(int x1, int y1, int x2, int y2, int durationMs,
                                      int displayId, long deadlineOverrideMs, BooleanSupplier cancelled) {
        if (isCancelled(cancelled)) {
            return "cancelled";
        }
        if (deadlineOverrideMs > 0L && SystemClock.elapsedRealtime() >= deadlineOverrideMs) {
            return "timeout";
        }
        long startMs = SystemClock.uptimeMillis();
        int steps = Math.max(1, (durationMs + 15) / 16);
        if (!injectTouch(startMs, startMs, MotionEvent.ACTION_DOWN, x1, y1, displayId)) {
            return "injectInputEvent rejected by Android";
        }
        boolean sentUp = false;
        boolean aborted = false;
        boolean timedOut = false;
        float lastX = x1;
        float lastY = y1;
        try {
            for (int i = 1; i <= steps; i++) {
                if (isCancelled(cancelled)) {
                    aborted = true;
                    break;
                }
                if (deadlineOverrideMs > 0L && SystemClock.elapsedRealtime() >= deadlineOverrideMs) {
                    timedOut = true;
                    break;
                }
                long targetMs = startMs + ((long) durationMs * i) / steps;
                synchronized (swipeCancelLock) {
                    while (!isCancelled(cancelled)) {
                        long waitMs = targetMs - SystemClock.uptimeMillis();
                        if (waitMs <= 0L) {
                            break;
                        }
                        if (deadlineOverrideMs > 0L) {
                            long remDl = deadlineOverrideMs - SystemClock.elapsedRealtime();
                            if (remDl <= 0L) {
                                timedOut = true;
                                break;
                            }
                            waitMs = Math.min(waitMs, remDl);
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
                if (timedOut) {
                    break;
                }
                if (aborted || isCancelled(cancelled)) {
                    aborted = true;
                    break;
                }
                float frac = (float) i / (float) steps;
                float x = x1 + (x2 - x1) * frac;
                float y = y1 + (y2 - y1) * frac;
                lastX = x;
                lastY = y;
                int action = (i == steps) ? MotionEvent.ACTION_UP : MotionEvent.ACTION_MOVE;
                if (!injectTouch(startMs, SystemClock.uptimeMillis(), action, x, y, displayId)) {
                    return "injectInputEvent rejected by Android";
                }
                if (i == steps) {
                    sentUp = true;
                }
            }
        } finally {
            if (!sentUp) {
                injectTouch(startMs, SystemClock.uptimeMillis(), MotionEvent.ACTION_UP,
                        lastX, lastY, displayId);
            }
        }
        if (timedOut) {
            return "timeout";
        }
        return aborted ? "cancelled" : null;
    }

    private KeyEvent[] prepareTextEventsLocked(String text) {
        if (text == null || text.isEmpty()) {
            return null;
        }
        if (charMap == null) {
            charMap = KeyCharacterMap.load(KeyCharacterMap.VIRTUAL_KEYBOARD);
        }
        KeyEvent[] events = charMap.getEvents(text.toCharArray());
        if (events == null || events.length == 0) {
            return null;
        }
        for (KeyEvent ev : events) {
            if (ev == null) {
                return null;
            }
        }
        return events;
    }

    private static String injectPreparedEventsLocked(KeyEvent[] events, int displayId) {
        for (KeyEvent ev : events) {
            if (!BinderShim.injectEvent(ev, displayId, BinderShim.INJECT_ASYNC)) {
                return "injectInputEvent rejected by Android";
            }
        }
        return null;
    }

    private static boolean injectKeyChordLocked(int keycode, int metaState, int displayId) {
        long now = SystemClock.uptimeMillis();
        KeyEvent down = new KeyEvent(now, now, KeyEvent.ACTION_DOWN, keycode, 0, metaState);
        if (!BinderShim.injectEvent(down, displayId, BinderShim.INJECT_ASYNC)) {
            return false;
        }
        long upTime = SystemClock.uptimeMillis();
        KeyEvent up = new KeyEvent(now, upTime, KeyEvent.ACTION_UP, keycode, 0, metaState);
        return BinderShim.injectEvent(up, displayId, BinderShim.INJECT_ASYNC);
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

    private RpcOutcome handleOpenUrl(ShimLogic.OpenUrlReq req, BooleanSupplier cancelled) {
        long lockDeadlineMs = SystemClock.elapsedRealtime() + ShimLogic.DEFAULT_MUTATION_LOCK_TIMEOUT_MS;
        String lockErr = ShimLogic.acquireLockWithDeadline(
                mutationLock, lockDeadlineMs, SystemClock::elapsedRealtime, () -> isCancelled(cancelled));
        if (lockErr != null) {
            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED,
                    "cancelled".equals(lockErr) ? cancelMessage() : "mutation lock timeout");
        }
        try {
            return handleOpenUrlLocked(req, 0L, cancelled, new boolean[]{false}, new String[]{null});
        } finally {
            mutationLock.unlock();
        }
    }

    private RpcOutcome handleOpenUrlLocked(ShimLogic.OpenUrlReq req, long deadlineOverrideMs,
                                           BooleanSupplier cancelled, boolean[] dispatchedOut,
                                           String[] codeOut) {
        String redacted = ShimLogic.redactUrl(req.url);
        try {
            Intent intent = new Intent(Intent.ACTION_VIEW, Uri.parse(req.url));
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            ActivityOptions opts = ActivityOptions.makeBasic();
            opts.setLaunchDisplayId(req.displayId);
            if (isCancelled(cancelled)) {
                codeOut[0] = cancelCode();
                return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, cancelMessage());
            }
            if (deadlineOverrideMs > 0L && SystemClock.elapsedRealtime() >= deadlineOverrideMs) {
                codeOut[0] = "timeout";
                return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, "batch deadline exceeded before open");
            }
            dispatchedOut[0] = true;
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
        } finally {
            if (dispatchedOut[0]) {
                recordMutation();
            }
        }
    }

    // ---------- HYD1_RPC_DISPLAY (22) & HYD1_RPC_CLIPBOARD (23) ----------

    private static final long VD_SWEEP_INTERVAL_MS = 5_000L;

    private static final class ManagedVirtualDisplay {
        final int displayId;
        final String name;
        final int width;
        final int height;
        final int dpi;
        final long expiresAtElapsedMs;
        final VirtualDisplay vd;
        final ImageReader reader;

        ManagedVirtualDisplay(int displayId, String name, int width, int height, int dpi,
                              long expiresAtElapsedMs, VirtualDisplay vd, ImageReader reader) {
            this.displayId = displayId;
            this.name = name;
            this.width = width;
            this.height = height;
            this.dpi = dpi;
            this.expiresAtElapsedMs = expiresAtElapsedMs;
            this.vd = vd;
            this.reader = reader;
        }

        void releaseQuietly() {
            try { reader.setOnImageAvailableListener(null, null); } catch (Throwable ignored) {}
            try { vd.release(); } catch (Throwable ignored) {}
            try { reader.close(); } catch (Throwable ignored) {}
        }
    }

    private Handler ensureVdDrainHandlerLocked() {
        if (vdDrainHandler == null) {
            vdDrainThread = new HandlerThread("hyd-vd-drain");
            vdDrainThread.start();
            vdDrainHandler = new Handler(vdDrainThread.getLooper());
        }
        return vdDrainHandler;
    }

    private void scheduleVdSweepLocked() {
        if (closed || managedDisplays.isEmpty()) {
            return;
        }
        Handler h = ensureVdDrainHandlerLocked();
        h.removeCallbacks(vdSweepTask);
        h.postDelayed(vdSweepTask, VD_SWEEP_INTERVAL_MS);
    }

    private void sweepExpiredManagedDisplays() {
        List<ManagedVirtualDisplay> expired = new ArrayList<>();
        long nowMs = SystemClock.elapsedRealtime();
        synchronized (vdisplayLock) {
            Iterator<Map.Entry<Integer, ManagedVirtualDisplay>> it = managedDisplays.entrySet().iterator();
            while (it.hasNext()) {
                ManagedVirtualDisplay mvd = it.next().getValue();
                if (mvd.expiresAtElapsedMs <= nowMs) {
                    it.remove();
                    expired.add(mvd);
                }
            }
            if (!closed && !managedDisplays.isEmpty()) {
                scheduleVdSweepLocked();
            }
        }
        for (ManagedVirtualDisplay mvd : expired) {
            mvd.releaseQuietly();
        }
    }

    private void teardownAllManagedDisplays() {
        List<ManagedVirtualDisplay> toClose;
        HandlerThread threadToQuit;
        synchronized (vdisplayLock) {
            if (vdDrainHandler != null) {
                vdDrainHandler.removeCallbacks(vdSweepTask);
                vdDrainHandler = null;
            }
            threadToQuit = vdDrainThread;
            vdDrainThread = null;
            toClose = new ArrayList<>(managedDisplays.values());
            managedDisplays.clear();
        }
        for (ManagedVirtualDisplay mvd : toClose) {
            mvd.releaseQuietly();
        }
        if (threadToQuit != null) {
            threadToQuit.quitSafely();
        }
    }

    private static String displayDestroyErrorJson(String code, int displayId, String error) {
        String safe = (error != null && !error.isEmpty()) ? error : code;
        return "{\"ok\":false,\"destroyed\":false,\"display_id\":" + displayId
                + ",\"code\":\"" + ShimLogic.escapeJsonString(code)
                + "\",\"dispatched\":false,\"error\":\"" + ShimLogic.escapeJsonString(safe) + "\"}";
    }

    private RpcOutcome handleDisplay(ShimLogic.DisplayRpcReq req) {
        sweepExpiredManagedDisplays();
        switch (req.action) {
            case "list": {
                StringBuilder sb = new StringBuilder(128);
                sb.append("{\"ok\":true,\"displays\":[");
                synchronized (vdisplayLock) {
                    boolean first = true;
                    for (ManagedVirtualDisplay mvd : managedDisplays.values()) {
                        if (!first) { sb.append(','); }
                        first = false;
                        sb.append("{\"display_id\":").append(mvd.displayId)
                          .append(",\"name\":\"").append(ShimLogic.escapeJsonString(mvd.name))
                          .append("\",\"width\":").append(mvd.width)
                          .append(",\"height\":").append(mvd.height)
                          .append(",\"dpi\":").append(mvd.dpi).append('}');
                    }
                }
                sb.append("]}");
                return RpcOutcome.okJson(sb.toString());
            }
            case "create": {
                synchronized (vdisplayLock) {
                    if (closed) {
                        return RpcOutcome.okJson(structuredErrorJson("rpc_failed", false, 0L, "daemon shutting down"));
                    }
                    if (managedDisplays.size() >= ShimLogic.MAX_MANAGED_VDISPLAYS) {
                        return RpcOutcome.okJson(structuredErrorJson("capacity_exceeded", false, 0L,
                                "maximum managed virtual displays reached (" + ShimLogic.MAX_MANAGED_VDISPLAYS + ")"));
                    }
                    ImageReader reader = null;
                    VirtualDisplay vd = null;
                    try {
                        Handler drainH = ensureVdDrainHandlerLocked();
                        reader = ImageReader.newInstance(req.width, req.height, PixelFormat.RGBA_8888, 2);
                        reader.setOnImageAvailableListener(r -> {
                            Image img = null;
                            try {
                                img = r.acquireLatestImage();
                            } catch (Throwable ignored) {
                            } finally {
                                if (img != null) {
                                    try { img.close(); } catch (Throwable ignored) {}
                                }
                            }
                        }, drainH);
                        int flags = android.hardware.display.DisplayManager.VIRTUAL_DISPLAY_FLAG_PUBLIC
                                | android.hardware.display.DisplayManager.VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY
                                | android.hardware.display.DisplayManager.VIRTUAL_DISPLAY_FLAG_PRESENTATION;
                        vd = BinderShim.displayManager().createNewVirtualDisplay(
                                req.name, req.width, req.height, req.dpi, reader.getSurface(), flags);
                        if (vd == null || vd.getDisplay() == null) {
                            if (vd != null) { try { vd.release(); } catch (Throwable ignored) {} }
                            try { reader.close(); } catch (Throwable ignored) {}
                            return RpcOutcome.okJson(structuredErrorJson("unsupported", false, 0L,
                                    "VirtualDisplay creation returned null display"));
                        }
                        int displayId = vd.getDisplay().getDisplayId();
                        if (displayId <= 0) {
                            try { vd.release(); } catch (Throwable ignored) {}
                            try { reader.close(); } catch (Throwable ignored) {}
                            return RpcOutcome.okJson(structuredErrorJson("unsupported", false, 0L,
                                    "VirtualDisplay returned invalid display_id " + displayId));
                        }
                        long ttlMs = req.ttlMs > 0L ? req.ttlMs : ShimLogic.DEFAULT_VDISPLAY_TTL_MS;
                        long expiresAtMs = SystemClock.elapsedRealtime() + ttlMs;
                        managedDisplays.put(Integer.valueOf(displayId), new ManagedVirtualDisplay(
                                displayId, req.name, req.width, req.height, req.dpi, expiresAtMs, vd, reader));
                        scheduleVdSweepLocked();
                        return RpcOutcome.okJson("{\"ok\":true,\"display_id\":" + displayId
                                + ",\"name\":\"" + ShimLogic.escapeJsonString(req.name)
                                + "\",\"width\":" + req.width
                                + ",\"height\":" + req.height
                                + ",\"dpi\":" + req.dpi
                                + ",\"ttl_ms\":" + ttlMs + "}");
                    } catch (Throwable t) {
                        Throwable cause = (t instanceof InvocationTargetException && t.getCause() != null)
                                ? t.getCause() : t;
                        if (vd != null) { try { vd.release(); } catch (Throwable ignored) {} }
                        if (reader != null) { try { reader.close(); } catch (Throwable ignored) {} }
                        String msg = cause.getMessage();
                        String safe = (msg != null && !msg.isEmpty()) ? msg : cause.getClass().getSimpleName();
                        String errCode = (cause instanceof SecurityException
                                || cause instanceof NoSuchMethodException
                                || cause instanceof UnsupportedOperationException)
                                ? "unsupported" : "rpc_failed";
                        return RpcOutcome.okJson(structuredErrorJson(errCode, false, 0L,
                                "VirtualDisplay create failed: " + safe));
                    }
                }
            }
            case "destroy": {
                ManagedVirtualDisplay removed;
                synchronized (vdisplayLock) {
                    removed = managedDisplays.remove(Integer.valueOf(req.displayId));
                }
                if (removed == null) {
                    return RpcOutcome.okJson(displayDestroyErrorJson("not_found", req.displayId,
                            "managed virtual display " + req.displayId + " not found"));
                }
                removed.releaseQuietly();
                return RpcOutcome.okJson("{\"ok\":true,\"destroyed\":true,\"display_id\":" + req.displayId + "}");
            }
            default:
                return RpcOutcome.okJson(structuredErrorJson("invalid_config", false, 0L,
                        "unsupported display action: " + req.action));
        }
    }

    boolean hasActiveManagedDisplays() {
        sweepExpiredManagedDisplays();
        synchronized (vdisplayLock) {
            return !managedDisplays.isEmpty();
        }
    }

    private RpcOutcome handleClipboard(ShimLogic.ClipboardRpcReq req) {
        BinderShim.ClipboardManager cm = BinderShim.clipboardManager();
        if (cm == null) {
            return RpcOutcome.okJson(structuredErrorJson("unsupported", false, 0L,
                    "Android ClipboardManager unavailable"));
        }
        if ("get".equals(req.op)) {
            try {
                String text = cm.getTextChecked();
                return RpcOutcome.okJson("{\"ok\":true,\"op\":\"get\",\"text\":\""
                        + ShimLogic.escapeJsonString(text) + "\"}");
            } catch (Throwable t) {
                String msg = t.getMessage();
                String safe = (msg != null && !msg.isEmpty()) ? msg : t.getClass().getSimpleName();
                return RpcOutcome.okJson(structuredErrorJson("rpc_failed", false, 0L,
                        "clipboard get failed: " + safe));
            }
        }
        if ("set".equals(req.op)) {
            try {
                boolean changed = cm.setTextChecked(req.text);
                return RpcOutcome.okJson("{\"ok\":true,\"op\":\"set\",\"changed\":" + changed + "}");
            } catch (Throwable t) {
                String msg = t.getMessage();
                String safe = (msg != null && !msg.isEmpty()) ? msg : t.getClass().getSimpleName();
                return RpcOutcome.okJson(structuredErrorJson("rpc_failed", true, 0L,
                        "clipboard set failed: " + safe));
            }
        }
        return RpcOutcome.okJson(structuredErrorJson("invalid_config", false, 0L,
                "unsupported clipboard op: " + req.op));
    }

    // ---------- HYD1_RPC_LAUNCH_APP (14) ----------

    private RpcOutcome handleLaunchApp(ShimLogic.LaunchAppReq req, BooleanSupplier cancelled) {
        long lockDeadlineMs = SystemClock.elapsedRealtime() + ShimLogic.DEFAULT_MUTATION_LOCK_TIMEOUT_MS;
        String lockErr = ShimLogic.acquireLockWithDeadline(
                mutationLock, lockDeadlineMs, SystemClock::elapsedRealtime, () -> isCancelled(cancelled));
        if (lockErr != null) {
            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED,
                    "cancelled".equals(lockErr) ? cancelMessage() : "mutation lock timeout");
        }
        try {
            return handleLaunchAppLocked(req, 0L, cancelled, new boolean[]{false}, new String[]{null});
        } finally {
            mutationLock.unlock();
        }
    }

    private RpcOutcome handleLaunchAppLocked(ShimLogic.LaunchAppReq req, long deadlineOverrideMs,
                                             BooleanSupplier cancelled, boolean[] dispatchedOut,
                                             String[] codeOut) {
        final Intent[] resolvedLaunch = new Intent[1];
        final int[] resultCode = new int[1];
        ShimLogic.ActionOutcome out = ShimLogic.executeLaunchApp(
                req.pkg,
                req.forceStop,
                deadlineOverrideMs,
                SystemClock::elapsedRealtime,
                () -> isCancelled(cancelled),
                new ShimLogic.LaunchAppOps() {
                    @Override
                    public boolean resolveLaunchIntent(String pkg) {
                        PackageManager pkgMgr = FakeContext.get().getPackageManager();
                        Intent launch = pkgMgr.getLaunchIntentForPackage(pkg);
                        if (launch == null) {
                            launch = pkgMgr.getLeanbackLaunchIntentForPackage(pkg);
                        }
                        if (launch == null) {
                            return false;
                        }
                        launch.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                        resolvedLaunch[0] = launch;
                        return true;
                    }

                    @Override
                    public boolean forceStop(String pkg) {
                        dispatchedOut[0] = true;
                        return BinderShim.activityManager().forceStopPackageChecked(pkg);
                    }

                    @Override
                    public String startActivity(String pkg) {
                        dispatchedOut[0] = true;
                        try {
                            ActivityOptions opts = ActivityOptions.makeBasic();
                            opts.setLaunchDisplayId(req.displayId);
                            int rc = BinderShim.activityManager()
                                    .startActivityWithResult(resolvedLaunch[0], opts.toBundle());
                            resultCode[0] = rc;
                            if (rc >= 0) {
                                return null;
                            }
                            return "startActivity failed for " + pkg + " (rc=" + rc + ")";
                        } catch (Throwable t) {
                            String msg = t.getMessage();
                            return "launch_app failed for " + pkg
                                    + (msg != null && !msg.isEmpty() ? ": " + msg : "");
                        }
                    }
                });
        dispatchedOut[0] = out.dispatched;
        if (dispatchedOut[0]) {
            recordMutation();
        }
        if (!out.ok) {
            codeOut[0] = (closed && "cancelled".equals(out.code)) ? "rpc_failed" : out.code;
            String msg = (closed && "cancelled".equals(out.code)) ? "daemon shutting down" : out.error;
            return RpcOutcome.err(ShimLogic.HYD1_ERR_RPC_FAILED, msg);
        }
        return RpcOutcome.okJson("{\"ok\":true,\"package\":\""
                + ShimLogic.escapeJsonString(req.pkg) + "\",\"result_code\":" + resultCode[0] + "}");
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
        ComponentName cn = queryForegroundComponentName();
        if (cn == null) {
            return "";
        }
        String pkg = cn.getPackageName();
        return pkg != null ? pkg : "";
    }

    private static ComponentName queryForegroundComponentName() {
        try {
            Method getSvc = Class.forName("android.os.ServiceManager").getDeclaredMethod("getService", String.class);
            IBinder atmBinder = (IBinder) getSvc.invoke(null, "activity_task");
            if (atmBinder != null) {
                Object atm = Class.forName("android.app.IActivityTaskManager$Stub")
                        .getMethod("asInterface", IBinder.class).invoke(null, atmBinder);
                ComponentName cn = topTaskComponent(atm);
                if (cn != null) {
                    return cn;
                }
            }
        } catch (Throwable ignored) {}
        try {
            Object am = Class.forName("android.app.ActivityManagerNative")
                    .getDeclaredMethod("getDefault").invoke(null);
            if (am != null) {
                return topTaskComponent(am);
            }
        } catch (Throwable ignored) {}
        return null;
    }

    private static ComponentName topTaskComponent(Object mgr) {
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
                    return null;
                }
            } catch (Throwable ignored) {
                return null;
            }
        } catch (Throwable ignored) {
            return null;
        }
        if (!(res instanceof List<?>)) {
            return null;
        }
        List<?> tasks = (List<?>) res;
        if (tasks.isEmpty() || tasks.get(0) == null) {
            return null;
        }
        Object task = tasks.get(0);
        try {
            Field f = task.getClass().getField("topActivity");
            Object cn = f.get(task);
            if (cn instanceof ComponentName) {
                return (ComponentName) cn;
            }
        } catch (Throwable ignored) {}
        return null;
    }

    // ---------- Bounded subprocess runner (Wave 3 read-only observability) ----------

    private static final class ProcessResult {
        final boolean timedOut;
        final boolean cancelled;
        final boolean truncated;
        final int exitCode;
        final byte[] stdout;

        ProcessResult(boolean timedOut, boolean cancelled, boolean truncated, int exitCode, byte[] stdout) {
            this.timedOut = timedOut;
            this.cancelled = cancelled;
            this.truncated = truncated;
            this.exitCode = exitCode;
            this.stdout = stdout;
        }
    }

    private ProcessResult runBoundedProcess(List<String> argv, int maxBytes,
                                            long deadlineMs, BooleanSupplier cancelled) throws IOException {
        if (isCancelled(cancelled)) {
            return new ProcessResult(false, true, false, -1, new byte[0]);
        }
        if (SystemClock.elapsedRealtime() >= deadlineMs) {
            return new ProcessResult(true, false, false, -1, new byte[0]);
        }
        ProcessBuilder pb = new ProcessBuilder(argv);
        pb.redirectErrorStream(false);
        pb.redirectError(ProcessBuilder.Redirect.to(DEV_NULL));
        final Process proc = pb.start();
        final ByteArrayOutputStream outBuf = new ByteArrayOutputStream(Math.min(maxBytes, 8192));
        final AtomicBoolean truncated = new AtomicBoolean();
        final InputStream stdout = proc.getInputStream();
        Thread reader = new Thread(() -> {
            byte[] chunk = new byte[4096];
            int total = 0;
            try {
                while (total < maxBytes) {
                    int want = Math.min(chunk.length, maxBytes - total);
                    int n = stdout.read(chunk, 0, want);
                    if (n < 0) {
                        return;
                    }
                    if (n > 0) {
                        synchronized (outBuf) {
                            outBuf.write(chunk, 0, n);
                        }
                        total += n;
                    }
                }
                if (stdout.read() >= 0) {
                    truncated.set(true);
                }
            } catch (IOException ignored) {
                // Expected if process is killed on timeout/cancel/cap.
            }
        }, "hyd-proc-read");
        reader.setDaemon(true);
        reader.start();

        boolean timedOut = false;
        boolean wasCancelled = false;
        int exitCode = -1;
        try {
            while (reader.isAlive()) {
                if (isCancelled(cancelled)) {
                    wasCancelled = true;
                    break;
                }
                long rem = deadlineMs - SystemClock.elapsedRealtime();
                if (rem <= 0L) {
                    timedOut = true;
                    break;
                }
                try {
                    reader.join(Math.min(rem, PROC_READ_POLL_SLICE_MS));
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    wasCancelled = true;
                    break;
                }
            }
            if (!wasCancelled && !timedOut && !truncated.get()) {
                while (true) {
                    if (isCancelled(cancelled)) {
                        wasCancelled = true;
                        break;
                    }
                    long rem = deadlineMs - SystemClock.elapsedRealtime();
                    if (rem <= 0L) {
                        timedOut = true;
                        break;
                    }
                    try {
                        if (proc.waitFor(Math.min(rem, PROC_READ_POLL_SLICE_MS), TimeUnit.MILLISECONDS)) {
                            exitCode = proc.exitValue();
                            break;
                        }
                    } catch (InterruptedException e) {
                        Thread.currentThread().interrupt();
                        wasCancelled = true;
                        break;
                    }
                }
            }
        } finally {
            if (proc.isAlive()) {
                proc.destroyForcibly();
            }
            try { stdout.close(); } catch (Throwable ignored) {}
            try { proc.getOutputStream().close(); } catch (Throwable ignored) {}
            try { proc.getErrorStream().close(); } catch (Throwable ignored) {}
            if (reader.isAlive()) {
                try {
                    reader.join(PROC_JOIN_TIMEOUT_MS);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                }
            }
        }
        byte[] collected;
        synchronized (outBuf) {
            collected = outBuf.toByteArray();
        }
        return new ProcessResult(timedOut, wasCancelled, truncated.get(), exitCode, collected);
    }

    // ---------- HYD1_RPC_LOGCAT (19) ----------

    private static final class RedactedLogSlice {
        final List<String> lines;
        final int bytes;
        final boolean truncated;

        RedactedLogSlice(List<String> lines, int bytes, boolean truncated) {
            this.lines = lines;
            this.bytes = bytes;
            this.truncated = truncated;
        }
    }

    private static RedactedLogSlice redactAndCapLines(byte[] stdout, int maxLines, boolean streamTruncated) {
        if (stdout == null || stdout.length == 0) {
            return new RedactedLogSlice(new ArrayList<>(), 0, streamTruncated);
        }
        String raw = new String(stdout, StandardCharsets.UTF_8);
        String[] split = raw.split("\\r?\\n");
        int count = split.length;
        if (count > 0 && split[count - 1].isEmpty()) {
            count--;
        }
        boolean truncated = streamTruncated;
        int start = 0;
        if (count > maxLines) {
            start = count - maxLines;
            truncated = true;
        }
        int kept = count - start;
        List<String> lines = new ArrayList<>(kept);
        int totalBytes = 0;
        for (int i = start; i < count; i++) {
            String redacted = ShimLogic.redactLogLine(split[i]);
            lines.add(redacted);
            totalBytes += redacted.getBytes(StandardCharsets.UTF_8).length;
            if (i + 1 < count) {
                totalBytes += 1;
            }
        }
        return new RedactedLogSlice(lines, totalBytes, truncated);
    }

    private static void appendJsonStringArray(StringBuilder sb, List<String> items) {
        sb.append('[');
        for (int i = 0; i < items.size(); i++) {
            if (i > 0) {
                sb.append(',');
            }
            sb.append('"').append(ShimLogic.escapeJsonString(items.get(i))).append('"');
        }
        sb.append(']');
    }

    private RpcOutcome handleLogcat(ShimLogic.LogcatReq req, BooleanSupplier cancelled) {
        long deadlineMs = SystemClock.elapsedRealtime() + req.timeoutMs;
        if (isCancelled(cancelled)) {
            return RpcOutcome.okJson(obsErrorJson(cancelCode(), cancelMessage()));
        }
        int resolvedPid = req.pid;
        if (resolvedPid <= 0 && req.packageName != null) {
            resolvedPid = resolvePackagePid(req.packageName, deadlineMs, cancelled);
            if (isCancelled(cancelled)) {
                return RpcOutcome.okJson(obsErrorJson(cancelCode(), cancelMessage()));
            }
            if (SystemClock.elapsedRealtime() >= deadlineMs && resolvedPid <= 0) {
                return RpcOutcome.okJson(obsErrorJson("timeout", "logcat pid lookup timed out"));
            }
            if (resolvedPid <= 0) {
                return RpcOutcome.okJson(buildEmptyLogcatJson(req));
            }
        }
        List<String> argv = ShimLogic.buildLogcatCommand(req, resolvedPid);
        ProcessResult res;
        try {
            res = runBoundedProcess(argv, req.maxBytes, deadlineMs, cancelled);
        } catch (IOException e) {
            return RpcOutcome.okJson(obsErrorJson("rpc_failed", "logcat exec failed: " + e.getMessage()));
        }
        if (res.cancelled) {
            return RpcOutcome.okJson(obsErrorJson(cancelCode(), cancelMessage()));
        }
        if (res.timedOut) {
            return RpcOutcome.okJson(obsErrorJson("timeout", "logcat timed out after " + req.timeoutMs + "ms"));
        }
        if (!res.truncated && res.exitCode != 0) {
            return RpcOutcome.okJson(obsErrorJson("rpc_failed", "logcat exited with code " + res.exitCode));
        }
        RedactedLogSlice slice = redactAndCapLines(res.stdout, req.lines, res.truncated);
        List<String> crashLines = null;
        if ("crash".equals(req.buffer)) {
            crashLines = slice.lines;
        } else if ("all".equals(req.buffer)) {
            crashLines = fetchCrashSlice(req, resolvedPid, deadlineMs, cancelled);
            if (isCancelled(cancelled)) {
                return RpcOutcome.okJson(obsErrorJson(cancelCode(), cancelMessage()));
            }
        }

        StringBuilder sb = new StringBuilder(256 + slice.bytes);
        sb.append("{\"ok\":true,\"dispatched\":false,\"buffer\":\"").append(ShimLogic.escapeJsonString(req.buffer))
          .append("\",\"level\":\"").append(ShimLogic.escapeJsonString(req.level))
          .append("\",\"lines_count\":").append(slice.lines.size())
          .append(",\"bytes\":").append(slice.bytes)
          .append(",\"truncated\":").append(slice.truncated)
          .append(",\"lines\":");
        appendJsonStringArray(sb, slice.lines);
        if (crashLines != null) {
            sb.append(",\"crash_lines\":");
            appendJsonStringArray(sb, crashLines);
        }
        sb.append('}');
        return RpcOutcome.okJson(sb.toString());
    }

    private List<String> fetchCrashSlice(ShimLogic.LogcatReq req, int resolvedPid,
                                         long deadlineMs, BooleanSupplier cancelled) {
        long rem = deadlineMs - SystemClock.elapsedRealtime();
        if (rem < ShimLogic.MIN_OBS_COLLECTOR_BUDGET_MS || isCancelled(cancelled)) {
            return new ArrayList<>();
        }
        int crashLinesLimit = Math.min(req.lines, ShimLogic.LOGCAT_CRASH_SLICE_LINES);
        int crashMaxBytes = Math.min(req.maxBytes, ShimLogic.LOGCAT_CRASH_SLICE_MAX_BYTES);
        List<String> argv = ShimLogic.buildLogcatCommand(
                "crash", crashLinesLimit, req.tag, req.level, req.sinceMs, resolvedPid);
        try {
            ProcessResult res = runBoundedProcess(argv, crashMaxBytes, deadlineMs, cancelled);
            if (res.cancelled || res.timedOut) {
                return new ArrayList<>();
            }
            return redactAndCapLines(res.stdout, crashLinesLimit, res.truncated).lines;
        } catch (IOException ignored) {
            return new ArrayList<>();
        }
    }

    private static String buildEmptyLogcatJson(ShimLogic.LogcatReq req) {
        StringBuilder sb = new StringBuilder(176);
        sb.append("{\"ok\":true,\"dispatched\":false,\"buffer\":\"").append(ShimLogic.escapeJsonString(req.buffer))
          .append("\",\"level\":\"").append(ShimLogic.escapeJsonString(req.level))
          .append("\",\"lines_count\":0,\"bytes\":0,\"truncated\":false,\"lines\":[]");
        if ("crash".equals(req.buffer) || "all".equals(req.buffer)) {
            sb.append(",\"crash_lines\":[]");
        }
        sb.append('}');
        return sb.toString();
    }

    private int resolvePackagePid(String pkg, long deadlineMs, BooleanSupplier cancelled) {
        int binderPid = queryPackagePidBinder(pkg);
        if (binderPid > 0) {
            return binderPid;
        }
        long rem = deadlineMs - SystemClock.elapsedRealtime();
        if (rem <= 0L || isCancelled(cancelled)) {
            return 0;
        }
        long pidofDeadline = SystemClock.elapsedRealtime() + Math.min(rem, PIDOF_TIMEOUT_CAP_MS);
        List<String> argv = new ArrayList<>(2);
        argv.add("pidof");
        argv.add(pkg);
        try {
            ProcessResult res = runBoundedProcess(argv, PIDOF_MAX_BYTES, pidofDeadline, cancelled);
            if (res.cancelled || res.timedOut || res.stdout.length == 0) {
                return 0;
            }
            return ShimLogic.parseFirstPid(new String(res.stdout, StandardCharsets.UTF_8));
        } catch (IOException ignored) {
            return 0;
        }
    }

    private static int queryPackagePidBinder(String pkg) {
        try {
            Object am = Class.forName("android.app.ActivityManagerNative")
                    .getDeclaredMethod("getDefault").invoke(null);
            if (am == null) {
                return 0;
            }
            Object procsObj = am.getClass().getMethod("getRunningAppProcesses").invoke(am);
            if (!(procsObj instanceof List<?>)) {
                return 0;
            }
            int fallbackPid = 0;
            for (Object item : (List<?>) procsObj) {
                if (item == null) {
                    continue;
                }
                Class<?> cls = item.getClass();
                int pid = cls.getField("pid").getInt(item);
                if (pid <= 0) {
                    continue;
                }
                Object procNameObj = cls.getField("processName").get(item);
                if (pkg.equals(procNameObj)) {
                    return pid;
                }
                if (fallbackPid == 0) {
                    Object pkgListObj = cls.getField("pkgList").get(item);
                    if (pkgListObj instanceof String[]) {
                        for (String p : (String[]) pkgListObj) {
                            if (pkg.equals(p)) {
                                fallbackPid = pid;
                                break;
                            }
                        }
                    }
                }
            }
            return fallbackPid;
        } catch (Throwable ignored) {
            return 0;
        }
    }

    // ---------- HYD1_RPC_APP_STATE (20) ----------

    private RpcOutcome handleAppState(ShimLogic.AppStateReq req, BooleanSupplier cancelled) {
        long deadlineMs = SystemClock.elapsedRealtime() + req.timeoutMs;
        if (isCancelled(cancelled)) {
            return RpcOutcome.okJson(obsErrorJson(cancelCode(), cancelMessage()));
        }

        ComponentName fgCn = queryForegroundComponentName();
        String fgPkg = (fgCn != null && fgCn.getPackageName() != null) ? fgCn.getPackageName() : "";
        String fgActivity = "";
        if (fgCn != null) {
            String shortName = fgCn.flattenToShortString();
            fgActivity = shortName != null ? shortName : "";
        }

        boolean screenOn = false;
        try {
            screenOn = BinderShim.powerManager().isScreenOn(0);
        } catch (Throwable ignored) {}

        boolean locked = queryScreenLocked();

        int displayW = 0;
        int displayH = 0;
        int rotation = 0;
        try {
            BinderShim.DisplayInfo info = BinderShim.displayManager().getDisplayInfo(0);
            if (info != null) {
                displayW = info.width;
                displayH = info.height;
                rotation = info.rotation;
            }
        } catch (Throwable ignored) {}

        if (isCancelled(cancelled)) {
            return RpcOutcome.okJson(obsErrorJson(cancelCode(), cancelMessage()));
        }
        ShimLogic.BatteryInfo battery = readAppStateBattery(deadlineMs, cancelled);
        if (isCancelled(cancelled)) {
            return RpcOutcome.okJson(obsErrorJson(cancelCode(), cancelMessage()));
        }
        String thermalStatus = queryThermalStatus();

        ShimLogic.GfxInfo gfx = null;
        if (req.includeGfxinfo) {
            String targetPkg = (req.packageName != null && !req.packageName.isEmpty())
                    ? req.packageName : fgPkg;
            gfx = queryGfxinfo(targetPkg, deadlineMs, cancelled);
            if (isCancelled(cancelled)) {
                return RpcOutcome.okJson(obsErrorJson(cancelCode(), cancelMessage()));
            }
        }

        ShimLogic.NotificationsResult notifications = null;
        if (req.includeNotifications) {
            notifications = queryNotificationsSummary(deadlineMs, cancelled);
            if (isCancelled(cancelled)) {
                return RpcOutcome.okJson(obsErrorJson(cancelCode(), cancelMessage()));
            }
        }

        double tempC = Double.isFinite(battery.temperatureC) ? battery.temperatureC : 0.0;
        StringBuilder sb = new StringBuilder(512);
        sb.append("{\"ok\":true,\"dispatched\":false")
          .append(",\"foreground_package\":\"").append(ShimLogic.escapeJsonString(fgPkg))
          .append("\",\"foreground_activity\":\"").append(ShimLogic.escapeJsonString(fgActivity))
          .append("\",\"screen_on\":").append(screenOn)
          .append(",\"locked\":").append(locked)
          .append(",\"display_w\":").append(displayW)
          .append(",\"display_h\":").append(displayH)
          .append(",\"rotation\":").append(rotation)
          .append(",\"battery\":{\"available\":").append(battery.available)
          .append(",\"level\":").append(battery.level)
          .append(",\"charging\":").append(battery.charging)
          .append(",\"temperature_c\":").append(String.format(Locale.ROOT, "%.1f", tempC));
        if (!battery.available && !battery.error.isEmpty()) {
            sb.append(",\"error\":\"").append(ShimLogic.escapeJsonString(battery.error)).append('"');
        }
        sb.append("},\"thermal_status\":\"").append(ShimLogic.escapeJsonString(thermalStatus)).append('"');
        if (gfx != null) {
            sb.append(",\"gfxinfo\":{\"package\":\"").append(ShimLogic.escapeJsonString(gfx.packageName))
              .append("\",\"available\":").append(gfx.available)
              .append(",\"total_frames\":").append(gfx.totalFrames)
              .append(",\"janky_frames\":").append(gfx.jankyFrames)
              .append(",\"p50_ms\":").append(formatFiniteDouble(gfx.p50Ms))
              .append(",\"p90_ms\":").append(formatFiniteDouble(gfx.p90Ms))
              .append(",\"p95_ms\":").append(formatFiniteDouble(gfx.p95Ms))
              .append(",\"p99_ms\":").append(formatFiniteDouble(gfx.p99Ms));
            if (!gfx.available && !gfx.error.isEmpty()) {
                sb.append(",\"error\":\"").append(ShimLogic.escapeJsonString(gfx.error)).append('"');
            }
            sb.append('}');
        }
        if (notifications != null) {
            sb.append(",\"notifications_available\":").append(notifications.available);
            if (!notifications.available && !notifications.error.isEmpty()) {
                sb.append(",\"notifications_error\":\"")
                  .append(ShimLogic.escapeJsonString(notifications.error)).append('"');
            }
            sb.append(",\"notifications\":[");
            for (int i = 0; i < notifications.items.size(); i++) {
                ShimLogic.NotificationSummary n = notifications.items.get(i);
                if (i > 0) {
                    sb.append(',');
                }
                sb.append("{\"package\":\"").append(ShimLogic.escapeJsonString(n.packageName))
                  .append("\",\"tag\":\"").append(ShimLogic.escapeJsonString(n.tag))
                  .append("\",\"id\":").append(n.id)
                  .append(",\"post_time\":").append(n.postTime)
                  .append('}');
            }
            sb.append(']');
        }
        sb.append('}');
        return RpcOutcome.okJson(sb.toString());
    }

    private static String formatFiniteDouble(double v) {
        return Double.isFinite(v) ? Double.toString(v) : "0.0";
    }

    private static boolean queryScreenLocked() {
        try {
            Method getSvc = Class.forName("android.os.ServiceManager").getDeclaredMethod("getService", String.class);
            IBinder wmBinder = (IBinder) getSvc.invoke(null, "window");
            if (wmBinder != null) {
                Object wm = Class.forName("android.view.IWindowManager$Stub")
                        .getMethod("asInterface", IBinder.class).invoke(null, wmBinder);
                Object locked = wm.getClass().getMethod("isKeyguardLocked").invoke(wm);
                if (locked instanceof Boolean) {
                    return (Boolean) locked;
                }
            }
        } catch (Throwable ignored) {}
        try {
            Object km = FakeContext.get().getSystemService("keyguard");
            if (km != null) {
                Object locked = km.getClass().getMethod("isKeyguardLocked").invoke(km);
                if (locked instanceof Boolean) {
                    return (Boolean) locked;
                }
            }
        } catch (Throwable ignored) {}
        return false;
    }

    private static String ioErrorMessage(IOException e) {
        String msg = e.getMessage();
        return (msg != null && !msg.isEmpty()) ? ShimLogic.stripLogControlChars(msg) : e.getClass().getSimpleName();
    }

    private ShimLogic.BatteryInfo readAppStateBattery(long deadlineMs, BooleanSupplier cancelled) {
        int[] fast = readBatteryInfo();
        int level = fast[0];
        boolean charging = fast[1] != 0;
        boolean hasTemp = false;
        double tempC = 0.0;
        Integer rawTenths = ShimLogic.parseIntOrNull(readSmallFile(SYSFS_BATTERY_TEMP));
        if (rawTenths != null) {
            tempC = rawTenths.intValue() / 10.0;
            hasTemp = true;
        }
        if (level >= 0 && hasTemp) {
            return new ShimLogic.BatteryInfo(level, charging, tempC, true, "");
        }
        if (isCancelled(cancelled)) {
            return ShimLogic.BatteryInfo.unavailable(level, charging, tempC, "dumpsys battery cancelled");
        }
        long rem = deadlineMs - SystemClock.elapsedRealtime();
        if (rem < ShimLogic.MIN_OBS_COLLECTOR_BUDGET_MS) {
            return ShimLogic.BatteryInfo.unavailable(
                    level, charging, tempC, "dumpsys battery skipped: timeout budget exhausted");
        }
        List<String> argv = new ArrayList<>(2);
        argv.add("dumpsys");
        argv.add("battery");
        try {
            ProcessResult res = runBoundedProcess(argv, DUMPSYS_BATTERY_MAX_BYTES, deadlineMs, cancelled);
            return ShimLogic.resolveBatteryFallback(level, charging, hasTemp, tempC,
                    res.timedOut, res.cancelled, res.truncated, res.exitCode, res.stdout);
        } catch (IOException e) {
            return ShimLogic.BatteryInfo.unavailable(
                    level, charging, tempC, "dumpsys battery exec failed: " + ioErrorMessage(e));
        }
    }

    private static String queryThermalStatus() {
        try {
            Method getSvc = Class.forName("android.os.ServiceManager").getDeclaredMethod("getService", String.class);
            IBinder binder = (IBinder) getSvc.invoke(null, "thermalservice");
            if (binder != null) {
                Object svc = Class.forName("android.os.IThermalService$Stub")
                        .getMethod("asInterface", IBinder.class).invoke(null, binder);
                Object status = svc.getClass().getMethod("getCurrentThermalStatus").invoke(svc);
                if (status instanceof Integer) {
                    return ShimLogic.thermalStatusName((Integer) status);
                }
            }
        } catch (Throwable ignored) {}
        if (Build.VERSION.SDK_INT >= 29) {
            try {
                Object pm = FakeContext.get().getSystemService("power");
                if (pm != null) {
                    Object status = pm.getClass().getMethod("getCurrentThermalStatus").invoke(pm);
                    if (status instanceof Integer) {
                        return ShimLogic.thermalStatusName((Integer) status);
                    }
                }
            } catch (Throwable ignored) {}
        }
        return "none";
    }

    private ShimLogic.GfxInfo queryGfxinfo(String targetPkg, long deadlineMs, BooleanSupplier cancelled) {
        if (targetPkg == null || targetPkg.isEmpty()) {
            return ShimLogic.GfxInfo.unavailable("", "no target package");
        }
        String validated;
        try {
            validated = ShimLogic.validateStrictPackageName(targetPkg, "package");
        } catch (IllegalArgumentException ignored) {
            return ShimLogic.GfxInfo.unavailable(targetPkg, "invalid package name");
        }
        if (isCancelled(cancelled)) {
            return ShimLogic.GfxInfo.unavailable(validated, "dumpsys gfxinfo cancelled");
        }
        long rem = deadlineMs - SystemClock.elapsedRealtime();
        if (rem < ShimLogic.MIN_OBS_COLLECTOR_BUDGET_MS) {
            return ShimLogic.GfxInfo.unavailable(validated, "dumpsys gfxinfo skipped: timeout budget exhausted");
        }
        List<String> argv = new ArrayList<>(3);
        argv.add("dumpsys");
        argv.add("gfxinfo");
        argv.add(validated);
        try {
            ProcessResult res = runBoundedProcess(argv, ShimLogic.MAX_GFXINFO_BYTES, deadlineMs, cancelled);
            return ShimLogic.resolveGfxinfoResult(validated,
                    res.timedOut, res.cancelled, res.truncated, res.exitCode, res.stdout);
        } catch (IOException e) {
            return ShimLogic.GfxInfo.unavailable(validated, "dumpsys gfxinfo exec failed: " + ioErrorMessage(e));
        }
    }

    private ShimLogic.NotificationsResult queryNotificationsSummary(long deadlineMs,
                                                                    BooleanSupplier cancelled) {
        if (isCancelled(cancelled)) {
            return ShimLogic.NotificationsResult.unavailable("dumpsys notification cancelled");
        }
        long rem = deadlineMs - SystemClock.elapsedRealtime();
        if (rem < ShimLogic.MIN_OBS_COLLECTOR_BUDGET_MS) {
            return ShimLogic.NotificationsResult.unavailable(
                    "dumpsys notification skipped: timeout budget exhausted");
        }
        // Privacy invariant: NEVER pass --noredact; parseNotificationsSummary keeps metadata only.
        List<String> argv = new ArrayList<>(2);
        argv.add("dumpsys");
        argv.add("notification");
        try {
            ProcessResult res = runBoundedProcess(
                    argv, ShimLogic.MAX_NOTIFICATIONS_BYTES, deadlineMs, cancelled);
            return ShimLogic.resolveNotificationsResult(
                    res.timedOut, res.cancelled, res.truncated, res.exitCode, res.stdout,
                    ShimLogic.MAX_NOTIFICATIONS_SUMMARY);
        } catch (IOException e) {
            return ShimLogic.NotificationsResult.unavailable(
                    "dumpsys notification exec failed: " + ioErrorMessage(e));
        }
    }
}
