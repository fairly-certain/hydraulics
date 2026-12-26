// SPDX-License-Identifier: Apache-2.0
package com.hydraulics.server;

import android.content.Intent;
import android.net.Uri;
import android.os.Build;
import android.os.SystemClock;
import android.view.*;
import java.io.File;
import java.util.Arrays;
import java.util.concurrent.*;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * Callback target invoked by Blood's native control loop ({@code nativeRunControlLoop}).
 * Method names and signatures must match {@code android/server/} JNI lookups exactly.
 */
final class BinderCallbacks {

    private static final long POINTER_ID_MOUSE = -1L, SEQUENCE_INVALID = 0L, KEEP_ACTIVE_INTERVAL_MS = 4000L;
    private static final int MAX_POINTERS = 10, COPY_KEY_NONE = 0, COPY_KEY_COPY = 1;
    private static final ScheduledExecutorService POWER_SCHED = Executors.newSingleThreadScheduledExecutor();
    private static final ExecutorService APP_EXEC = Executors.newSingleThreadExecutor();

    private final long transportHandle;
    private final int configuredDisplayId;
    private final boolean clipboardAutosync, powerOn, keepActive;
    private final VideoAudioBridge videoBridge;
    private final KeyCharacterMap charMap = KeyCharacterMap.load(KeyCharacterMap.VIRTUAL_KEYBOARD);
    private final AtomicBoolean settingClipboard = new AtomicBoolean();
    private Thread keepActiveThread;

    private final Object cbLock = new Object();
    private volatile boolean closed, displayPowerTurnedOff, keepDisplayPowerOff;
    private int inFlightCallbacks;
    private android.content.ClipboardManager.OnPrimaryClipChangedListener clipboardListener;
    private volatile int virtualDisplayId = BinderShim.DISPLAY_ID_NONE, targetWidth, targetHeight, videoWidth, videoHeight;
    private float[] videoToTargetMatrix;
    private final float[] mappedOut = new float[2];
    private static final double BOUNDS_EPS_PX = 1e-3;
    private long lastTouchDownMs;
    private final long[] pointerIds = new long[MAX_POINTERS];
    private final int[] localIds = new int[MAX_POINTERS], pointerTool = new int[MAX_POINTERS];
    private final float[] pointerX = new float[MAX_POINTERS], pointerY = new float[MAX_POINTERS], pointerPressure = new float[MAX_POINTERS];
    private final boolean[] pointerUp = new boolean[MAX_POINTERS];
    private int pointerCount;
    private final MotionEvent.PointerProperties[] props = new MotionEvent.PointerProperties[MAX_POINTERS];
    private final MotionEvent.PointerCoords[] coords = new MotionEvent.PointerCoords[MAX_POINTERS];

    BinderCallbacks(long transportHandle, int configuredDisplayId, boolean clipboardAutosync,
                    boolean powerOn, boolean keepActive, int initialWidth, int initialHeight, VideoAudioBridge videoBridge) {
        this.transportHandle = transportHandle;
        this.configuredDisplayId = configuredDisplayId;
        this.clipboardAutosync = clipboardAutosync;
        this.powerOn = powerOn;
        this.keepActive = keepActive;
        this.targetWidth = initialWidth;
        this.targetHeight = initialHeight;
        this.videoWidth = initialWidth;
        this.videoHeight = initialHeight;
        this.videoBridge = videoBridge;
        for (int i = 0; i < MAX_POINTERS; i++) {
            props[i] = new MotionEvent.PointerProperties();
            props[i].toolType = MotionEvent.TOOL_TYPE_FINGER;
            coords[i] = new MotionEvent.PointerCoords();
        }
    }

    void initMainThreadServices() {
        BinderShim.ClipboardManager cm = BinderShim.clipboardManager();
        if (clipboardAutosync && cm != null) {
            clipboardListener = () -> {
                if (closed || settingClipboard.get()) { return; }
                String text = cm.getText();
                if (text != null) { sendDeviceClipboard(text); }
            };
            cm.addListener(clipboardListener);
        } else if (clipboardAutosync) {
            Log.w("No clipboard manager, copy-paste disabled");
        }
        if (powerOn && configuredDisplayId == 0 && !BinderShim.powerManager().isScreenOn(0)) {
            BinderShim.pressReleaseKey(KeyEvent.KEYCODE_POWER, 0, BinderShim.INJECT_ASYNC);
            SystemClock.sleep(500);
        }
        if (keepActive && keepActiveThread == null) {
            keepActiveThread = new Thread(() -> {
                try {
                    while (!closed && !Thread.currentThread().isInterrupted()) {
                        Thread.sleep(KEEP_ACTIVE_INTERVAL_MS);
                        if (closed) { break; }
                        int id = actionDisplayId();
                        if (id != BinderShim.DISPLAY_ID_NONE) {
                            BinderShim.powerManager().userActivity(id);
                        }
                    }
                } catch (InterruptedException ignored) {
                } catch (Throwable t) {
                    Log.w("Keep-active thread error: " + t.getMessage());
                }
            }, "hydraulics-keep-active");
            keepActiveThread.setDaemon(true);
            keepActiveThread.start();
        }
    }

    void close() {
        synchronized (cbLock) { closed = true; }
        keepDisplayPowerOff = false;
        Thread kat = keepActiveThread;
        keepActiveThread = null;
        if (kat != null) { kat.interrupt(); }
        android.content.ClipboardManager.OnPrimaryClipChangedListener l = clipboardListener;
        clipboardListener = null;
        if (l != null) {
            BinderShim.ClipboardManager cm = BinderShim.clipboardManager();
            if (cm != null) { cm.removeListener(l); }
        }
        if (displayPowerTurnedOff) { displayPowerTurnedOff = false; BinderShim.setDisplayPower(true); }
    }

    boolean awaitCallbacks(long timeoutMs) {
        long deadline = SystemClock.uptimeMillis() + timeoutMs;
        synchronized (cbLock) {
            while (inFlightCallbacks > 0) {
                long rem = deadline - SystemClock.uptimeMillis();
                if (rem <= 0) { return false; }
                try { cbLock.wait(rem); } catch (InterruptedException e) { Thread.currentThread().interrupt(); return false; }
            }
            return true;
        }
    }

    private void runTransportCall(Runnable call) {
        synchronized (cbLock) {
            if (closed) { return; }
            inFlightCallbacks++;
        }
        try { call.run(); }
        finally { synchronized (cbLock) { if (--inFlightCallbacks == 0) { cbLock.notifyAll(); } } }
    }

    private void sendDeviceClipboard(String text) { runTransportCall(() -> NativeBridge.nativeSendDeviceClipboard(transportHandle, text)); }
    private void sendAckClipboard(long sequence) { runTransportCall(() -> NativeBridge.nativeSendAckClipboard(transportHandle, sequence)); }

    synchronized void setTargetDisplay(int vdId, int targetW, int targetH, int videoW, int videoH, float[] userMatrix) {
        float[] nextMat = (userMatrix != null && userMatrix.length >= 16) ? Arrays.copyOf(userMatrix, 16) : null;
        boolean changed = virtualDisplayId != vdId
                || targetWidth != targetW
                || targetHeight != targetH
                || videoWidth != videoW
                || videoHeight != videoH
                || !Arrays.equals(videoToTargetMatrix, nextMat);
        if (changed && pointerCount > 0) {
            cancelActivePointers();
        }
        virtualDisplayId = vdId;
        targetWidth = targetW;
        targetHeight = targetH;
        videoWidth = videoW;
        videoHeight = videoH;
        videoToTargetMatrix = nextMat;
    }

    private void cancelActivePointers() {
        int id = touchDisplayId();
        int count = pointerCount;
        if (count <= 0) { return; }
        boolean isMouse = count == 1 && pointerTool[0] == MotionEvent.TOOL_TYPE_MOUSE;
        int src = isMouse ? InputDevice.SOURCE_MOUSE : InputDevice.SOURCE_TOUCHSCREEN;
        for (int i = 0; i < count; i++) {
            props[i].id = localIds[i];
            props[i].toolType = pointerTool[i];
            coords[i].x = pointerX[i];
            coords[i].y = pointerY[i];
            coords[i].pressure = 0f;
            pointerUp[i] = true;
        }
        pointerCount = 0;
        if (id != BinderShim.DISPLAY_ID_NONE) {
            injectMotion(SystemClock.uptimeMillis(), MotionEvent.ACTION_CANCEL, count, 0, src, id, 0);
        }
    }

    private int actionDisplayId() { return configuredDisplayId != BinderShim.DISPLAY_ID_NONE ? configuredDisplayId : virtualDisplayId; }
    private int touchDisplayId() { int vd = virtualDisplayId; return vd != BinderShim.DISPLAY_ID_NONE ? vd : configuredDisplayId; }
    private float mapCoord(int c, int src, int dst) { return (src > 0 && dst > 0 && src != dst) ? ((float) c * dst / src) : c; }

    /**
     * Maps video pixel {@code (x, y)} in top-left origin {@code [0, screenW] x [0, screenH]} to
     * target display pixel coordinates in {@code [0, targetWidth] x [0, targetHeight]} using the
     * exact inverse column-major affine matrix from {@code nativeComputeAffineMatrix}.
     */
    private boolean mapPoint(int x, int y, int screenW, int screenH, float[] out) {
        if (screenW <= 0 || screenH <= 0) { return false; }
        int dstW = targetWidth, dstH = targetHeight;
        float[] m = videoToTargetMatrix;
        if (m == null) {
            out[0] = mapCoord(x, screenW, dstW);
            out[1] = mapCoord(y, screenH, dstH);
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

    private int findPointer(long id) {
        for (int i = 0; i < pointerCount; i++) { if (pointerIds[i] == id) { return i; } }
        return -1;
    }

    public void onInjectKey(int action, int keycode, int repeat, int metastate) {
        if (keepDisplayPowerOff && action == KeyEvent.ACTION_UP && (keycode == KeyEvent.KEYCODE_POWER || keycode == KeyEvent.KEYCODE_WAKEUP)) {
            POWER_SCHED.schedule(() -> { if (!closed && keepDisplayPowerOff) { BinderShim.setDisplayPower(false); } }, 200, TimeUnit.MILLISECONDS);
        }
        int id = actionDisplayId();
        if (id != BinderShim.DISPLAY_ID_NONE) { BinderShim.injectKeyEvent(action, keycode, repeat, metastate, id, BinderShim.INJECT_ASYNC); }
    }

    public void onInjectText(String text) {
        int id = actionDisplayId();
        if (text == null || text.isEmpty() || id == BinderShim.DISPLAY_ID_NONE) { return; }
        for (int i = 0; i < text.length(); i++) {
            char c = text.charAt(i);
            String d = decomposeAccent(c);
            KeyEvent[] events = charMap.getEvents(d != null ? d.toCharArray() : new char[]{c});
            if (events == null) { Log.w("Could not inject char u+" + Integer.toHexString(c)); continue; }
            for (KeyEvent ev : events) {
                if (!BinderShim.injectEvent(ev, id, BinderShim.INJECT_ASYNC)) { return; }
            }
        }
    }

    public synchronized void onInjectTouch(int action, long pointerId, int x, int y, int screenW, int screenH,
                                           int pressureU16, int actionButton, int buttons) {
        int id = touchDisplayId();
        if (id == BinderShim.DISPLAY_ID_NONE || (videoWidth > 0 && videoHeight > 0 && (screenW != videoWidth || screenH != videoHeight))) { return; }
        boolean mappedOk = mapPoint(x, y, screenW, screenH, mappedOut);
        int existingIdx = findPointer(pointerId);
        if (!mappedOk && !(existingIdx >= 0 && (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL))) {
            return;
        }
        long now = SystemClock.uptimeMillis();
        int idx = existingIdx >= 0 ? existingIdx : findOrAllocPointer(pointerId);
        if (idx < 0) { Log.w("Too many concurrent pointers"); return; }
        int u16 = pressureU16 & 0xffff;
        if (mappedOk) {
            pointerX[idx] = mappedOut[0];
            pointerY[idx] = mappedOut[1];
        }
        pointerPressure[idx] = u16 == 0xffff ? 1f : (u16 / 65536f);
        boolean sec = ((actionButton | buttons) & ~MotionEvent.BUTTON_PRIMARY) != 0;
        int src;
        if (pointerId == POINTER_ID_MOUSE && (action == MotionEvent.ACTION_HOVER_MOVE || sec)) {
            pointerTool[idx] = MotionEvent.TOOL_TYPE_MOUSE; src = InputDevice.SOURCE_MOUSE; pointerUp[idx] = buttons == 0 || action == MotionEvent.ACTION_CANCEL;
        } else {
            pointerTool[idx] = MotionEvent.TOOL_TYPE_FINGER; src = InputDevice.SOURCE_TOUCHSCREEN; buttons = 0; pointerUp[idx] = action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL;
        }
        if (action == MotionEvent.ACTION_CANCEL) {
            for (int i = 0; i < pointerCount; i++) { pointerUp[i] = true; }
        }
        int count = fillPointersAndCleanup();
        int mapped = action;
        if (count == 1) { if (action == MotionEvent.ACTION_DOWN) { lastTouchDownMs = now; } }
        else if (action == MotionEvent.ACTION_UP) { mapped = MotionEvent.ACTION_POINTER_UP | (idx << MotionEvent.ACTION_POINTER_INDEX_SHIFT); }
        else if (action == MotionEvent.ACTION_DOWN) { mapped = MotionEvent.ACTION_POINTER_DOWN | (idx << MotionEvent.ACTION_POINTER_INDEX_SHIFT); }
        if (src == InputDevice.SOURCE_MOUSE && mapped == MotionEvent.ACTION_DOWN) {
            if (actionButton == buttons) { injectMotion(now, MotionEvent.ACTION_DOWN, count, buttons, src, id, 0); }
            injectMotion(now, MotionEvent.ACTION_BUTTON_PRESS, count, buttons, src, id, actionButton);
            return;
        }
        if (src == InputDevice.SOURCE_MOUSE && mapped == MotionEvent.ACTION_UP) {
            injectMotion(now, MotionEvent.ACTION_BUTTON_RELEASE, count, buttons, src, id, actionButton);
            if (buttons == 0) { injectMotion(now, MotionEvent.ACTION_UP, count, 0, src, id, 0); }
            return;
        }
        injectMotion(now, mapped, count, buttons, src, id, 0);
    }

    public synchronized void onInjectScroll(int x, int y, int screenW, int screenH, int hscrollI16, int vscrollI16, int buttons) {
        int id = touchDisplayId();
        if (id == BinderShim.DISPLAY_ID_NONE || (videoWidth > 0 && videoHeight > 0 && (screenW != videoWidth || screenH != videoHeight))) { return; }
        if (!mapPoint(x, y, screenW, screenH, mappedOut)) { return; }
        short hs = (short) hscrollI16, vs = (short) vscrollI16;
        props[0].id = 0; props[0].toolType = MotionEvent.TOOL_TYPE_MOUSE;
        coords[0].x = mappedOut[0]; coords[0].y = mappedOut[1];
        coords[0].setAxisValue(MotionEvent.AXIS_HSCROLL, (hs == 0x7fff ? 1f : hs / 32768f) * 16f);
        coords[0].setAxisValue(MotionEvent.AXIS_VSCROLL, (vs == 0x7fff ? 1f : vs / 32768f) * 16f);
        MotionEvent ev = MotionEvent.obtain(lastTouchDownMs, SystemClock.uptimeMillis(), MotionEvent.ACTION_SCROLL,
                1, props, coords, 0, buttons, 1f, 1f, 0, 0, InputDevice.SOURCE_MOUSE, 0);
        try { BinderShim.injectEvent(ev, id, BinderShim.INJECT_ASYNC); } finally { ev.recycle(); }
    }

    public void onBackOrScreenOn(int action) {
        int id = actionDisplayId();
        boolean on = Build.VERSION.SDK_INT >= 34
                ? (id == BinderShim.DISPLAY_ID_NONE || BinderShim.powerManager().isScreenOn(id))
                : (configuredDisplayId != 0 || BinderShim.powerManager().isScreenOn(0));
        if (on) {
            if (id != BinderShim.DISPLAY_ID_NONE) { BinderShim.injectKeyEvent(action, KeyEvent.KEYCODE_BACK, 0, 0, id, BinderShim.INJECT_ASYNC); }
        } else if (action == KeyEvent.ACTION_DOWN) {
            if (keepDisplayPowerOff) { POWER_SCHED.schedule(() -> { if (!closed && keepDisplayPowerOff) { BinderShim.setDisplayPower(false); } }, 200, TimeUnit.MILLISECONDS); }
            if (id != BinderShim.DISPLAY_ID_NONE) { BinderShim.pressReleaseKey(KeyEvent.KEYCODE_POWER, id, BinderShim.INJECT_ASYNC); }
        }
    }

    public void onPanelAction(int panelAction) {
        BinderShim.StatusBarManager sb = BinderShim.statusBarManager();
        if (panelAction == 0) { sb.expandNotificationsPanel(); }
        else if (panelAction == 1) { sb.expandSettingsPanel(); }
        else if (panelAction == 2) { sb.collapsePanels(); }
    }

    public void onGetClipboard(int copyKey) {
        int id = actionDisplayId();
        if (copyKey != COPY_KEY_NONE && id != BinderShim.DISPLAY_ID_NONE) {
            BinderShim.pressReleaseKey(copyKey == COPY_KEY_COPY ? KeyEvent.KEYCODE_COPY : KeyEvent.KEYCODE_CUT, id, BinderShim.INJECT_WAIT_FOR_FINISH);
        }
        if (!clipboardAutosync) {
            BinderShim.ClipboardManager cm = BinderShim.clipboardManager();
            String t = cm != null ? cm.getText() : null;
            if (t != null) { sendDeviceClipboard(t); }
        }
    }

    public void onSetClipboard(long sequence, boolean paste, String text) {
        BinderShim.ClipboardManager cm = BinderShim.clipboardManager();
        if (cm != null && text != null) {
            settingClipboard.set(true);
            try { if (cm.setText(text)) { Log.i("Device clipboard set"); } }
            finally { settingClipboard.set(false); }
        }
        int id = actionDisplayId();
        if (paste && id != BinderShim.DISPLAY_ID_NONE) { BinderShim.pressReleaseKey(KeyEvent.KEYCODE_PASTE, id, BinderShim.INJECT_ASYNC); }
        if (sequence != SEQUENCE_INVALID) { sendAckClipboard(sequence); }
    }

    public void onSetDisplayPower(boolean on) {
        if (!on && closed) { return; }
        if (BinderShim.setDisplayPower(on)) {
            if (!on && closed) { BinderShim.setDisplayPower(true); return; }
            keepDisplayPowerOff = configuredDisplayId != BinderShim.DISPLAY_ID_NONE && !on;
            displayPowerTurnedOff = !on;
            Log.i("Device display turned " + (on ? "on" : "off"));
        }
    }

    public void onRotateDevice() {
        int id = actionDisplayId();
        if (id != BinderShim.DISPLAY_ID_NONE) { BinderShim.rotateDevice(id); }
    }

    public void onStartApp(String name) {
        if (name == null || name.isEmpty()) { return; }
        int id = actionDisplayId() != BinderShim.DISPLAY_ID_NONE ? actionDisplayId() : 0;
        APP_EXEC.submit(() -> BinderShim.startApp(name, id));
    }

    public void onResetVideo() { if (videoBridge != null) { videoBridge.requestReset(); } }
    public void onCameraTorch(int mode) { if (videoBridge != null) { videoBridge.onCameraTorch(mode); } }
    public void onCameraZoom(boolean zoomIn) { if (videoBridge != null) { videoBridge.onCameraZoom(zoomIn); } }
    public void onResizeDisplay(int width, int height) { if (videoBridge != null) { videoBridge.requestResize(width, height); } }

    public void onScanFile(String path) {
        if (path == null || path.isEmpty()) { return; }
        try {
            @SuppressWarnings("deprecation")
            Intent i = new Intent(Intent.ACTION_MEDIA_SCANNER_SCAN_FILE, Uri.fromFile(new File(path)));
            BinderShim.activityManager().sendBroadcast(i);
        } catch (Throwable t) { Log.e("MediaStore scan failed for " + path, t); }
    }

    private int findOrAllocPointer(long id) {
        for (int i = 0; i < pointerCount; i++) { if (pointerIds[i] == id) { return i; } }
        if (pointerCount >= MAX_POINTERS) { return -1; }
        int localId = 0;
        for (; localId < MAX_POINTERS; localId++) {
            boolean used = false;
            for (int i = 0; i < pointerCount; i++) { if (localIds[i] == localId) { used = true; break; } }
            if (!used) { break; }
        }
        int idx = pointerCount++;
        pointerIds[idx] = id; localIds[idx] = localId; pointerUp[idx] = false;
        return idx;
    }

    private int fillPointersAndCleanup() {
        int count = pointerCount, write = 0;
        for (int i = 0; i < count; i++) {
            props[i].id = localIds[i]; props[i].toolType = pointerTool[i];
            coords[i].x = pointerX[i]; coords[i].y = pointerY[i]; coords[i].pressure = pointerPressure[i];
        }
        for (int i = 0; i < count; i++) {
            if (!pointerUp[i]) {
                pointerIds[write] = pointerIds[i]; localIds[write] = localIds[i];
                pointerX[write] = pointerX[i]; pointerY[write] = pointerY[i];
                pointerPressure[write] = pointerPressure[i]; pointerTool[write] = pointerTool[i];
                pointerUp[write++] = false;
            }
        }
        pointerCount = write;
        return count;
    }

    private void injectMotion(long now, int action, int count, int buttons, int source, int displayId, int actionButton) {
        MotionEvent ev = MotionEvent.obtain(lastTouchDownMs, now, action, count, props, coords, 0, buttons, 1f, 1f, 0, 0, source, 0);
        try {
            if (actionButton == 0 || BinderShim.InputManager.setActionButton(ev, actionButton)) {
                BinderShim.injectEvent(ev, displayId, BinderShim.INJECT_ASYNC);
            }
        } finally { ev.recycle(); }
    }

    private static String decomposeAccent(char c) {
        switch (c) {
            case 'À': return "\u0300A"; case 'È': return "\u0300E"; case 'Ì': return "\u0300I"; case 'Ò': return "\u0300O"; case 'Ù': return "\u0300U";
            case 'à': return "\u0300a"; case 'è': return "\u0300e"; case 'ì': return "\u0300i"; case 'ò': return "\u0300o"; case 'ù': return "\u0300u";
            case 'Á': return "\u0301A"; case 'É': return "\u0301E"; case 'Í': return "\u0301I"; case 'Ó': return "\u0301O"; case 'Ú': return "\u0301U";
            case 'á': return "\u0301a"; case 'é': return "\u0301e"; case 'í': return "\u0301i"; case 'ó': return "\u0301o"; case 'ú': return "\u0301u";
            case 'Â': return "\u0302A"; case 'Ê': return "\u0302E"; case 'Î': return "\u0302I"; case 'Ô': return "\u0302O"; case 'Û': return "\u0302U";
            case 'â': return "\u0302a"; case 'ê': return "\u0302e"; case 'î': return "\u0302i"; case 'ô': return "\u0302o"; case 'û': return "\u0302u";
            case 'Ã': return "\u0303A"; case 'Ñ': return "\u0303N"; case 'Õ': return "\u0303O"; case 'ã': return "\u0303a"; case 'ñ': return "\u0303n"; case 'õ': return "\u0303o";
            case 'Ä': return "\u0308A"; case 'Ë': return "\u0308E"; case 'Ï': return "\u0308I"; case 'Ö': return "\u0308O"; case 'Ü': return "\u0308U";
            case 'ä': return "\u0308a"; case 'ë': return "\u0308e"; case 'ï': return "\u0308i"; case 'ö': return "\u0308o"; case 'ü': return "\u0308u";
            default: return null;
        }
    }
}
