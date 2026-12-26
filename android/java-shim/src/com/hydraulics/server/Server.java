// SPDX-License-Identifier: Apache-2.0
package com.hydraulics.server;

import android.annotation.SuppressLint;
import android.os.BatteryManager;
import android.os.Build;
import android.os.Looper;
import android.system.Os;
import java.io.File;
import java.lang.reflect.Field;
import java.util.ArrayList;
import java.util.List;

/**
 * Minimal {@code app_process} bootstrap for the hybrid native Blood server.
 * Drops root to UID 2000, loads {@code libhydraulics_server.so}, and delegates
 * option parsing, transport, encoding, control framing, UHID, and cleanup to Blood.
 */
public final class Server {

    public static final String SERVER_PATH;

    static {
        String cp = System.getProperty("java.class.path");
        SERVER_PATH = (cp == null || cp.isEmpty()) ? "" : cp.split(File.pathSeparator)[0];
    }

    private static final class Completion {
        private int remaining;
        private boolean fatal;
        Completion(int remaining) { this.remaining = remaining; }
        synchronized void done(boolean fatalError) {
            remaining--;
            if (fatalError) { fatal = true; }
            if (remaining <= 0 || fatal) {
                Looper main = Looper.getMainLooper();
                if (main != null) { main.quitSafely(); }
            }
        }
    }

    private Server() {}

    public static void main(String... args) {
        int status = 0;
        try { status = internalMain(args); }
        catch (Throwable t) {
            Log.e(t.getMessage() != null ? t.getMessage() : t.getClass().getName(), t);
            status = 1;
        } finally { System.exit(status); }
    }

    private static int internalMain(String[] args) {
        Thread.UncaughtExceptionHandler prev = Thread.getDefaultUncaughtExceptionHandler();
        Thread.setDefaultUncaughtExceptionHandler((t, e) -> {
            Log.e("Exception on thread " + t.getName(), e);
            if (prev != null) { prev.uncaughtException(t, e); }
        });

        dropRootPrivileges();
        prepareMainLooper();
        Log.disableSystemStreams();
        NativeBridge.loadLibrary(SERVER_PATH);

        long[] p = new long[NativeBridge.INT_PARAM_COUNT];
        String[] s = new String[NativeBridge.STR_PARAM_COUNT];
        int parseRc = NativeBridge.nativeParseAndValidate(args, p, s);
        if (parseRc != 0) { Log.e("Invalid server arguments (native code " + parseRc + ")"); return 1; }
        Log.setLevel((int) p[NativeBridge.P_LOG_LEVEL]);
        String loadMsg = NativeBridge.lastLoadMessage();
        if (!loadMsg.isEmpty()) { Log.d(loadMsg); }
        boolean keepJar = p[NativeBridge.P_KEEP_JAR] != 0;

        Log.i("Device: [" + Build.MANUFACTURER + "] " + Build.BRAND + " " + Build.MODEL
                + " (Android " + Build.VERSION.RELEASE + ")");

        int listFlags = (int) p[NativeBridge.P_LIST_FLAGS];
        if (listFlags != 0) {
            try { runListQueries(listFlags); }
            finally {
                if (p[NativeBridge.P_CLEANUP] != 0 && !keepJar && !SERVER_PATH.isEmpty()) {
                    File self = new File(SERVER_PATH);
                    if (self.exists() && !self.delete()) { Log.w("Could not unlink " + SERVER_PATH); }
                }
            }
            return 0;
        }

        boolean raw = p[NativeBridge.P_RAW_STREAM] != 0;
        boolean video = p[NativeBridge.P_VIDEO] != 0, audio = p[NativeBridge.P_AUDIO] != 0, control = p[NativeBridge.P_CONTROL] != 0;
        boolean sendDevMeta = !raw && p[NativeBridge.P_SEND_DEVICE_META] != 0;
        boolean sendFrameMeta = !raw && p[NativeBridge.P_SEND_FRAME_META] != 0;
        boolean sendDummy = !raw && p[NativeBridge.P_SEND_DUMMY_BYTE] != 0;
        boolean sendStreamMeta = !raw && p[NativeBridge.P_SEND_STREAM_META] != 0;
        boolean isCamera = p[NativeBridge.P_VIDEO_SOURCE] == NativeBridge.VIDEO_SOURCE_CAMERA;
        int displayId = (int) p[NativeBridge.P_DISPLAY_ID];
        int displayImePolicy = (int) p[NativeBridge.P_DISPLAY_IME_POLICY];

        Workarounds.apply();

        boolean cleanupEnabled = p[NativeBridge.P_CLEANUP] != 0;
        boolean planStay = false, planTouches = false, planScreenOff = false, planImeChange = false;
        int origStay = 0, origTouches = 0, origScreenOff = -1;
        int plannedImePolicy = -1, origImePolicy = -1;
        int stayAwakeMask = BatteryManager.BATTERY_PLUGGED_AC | BatteryManager.BATTERY_PLUGGED_USB | BatteryManager.BATTERY_PLUGGED_WIRELESS;
        if (p[NativeBridge.P_SHOW_TOUCHES] != 0) {
            String old = BinderShim.Settings.getValue(BinderShim.TABLE_SYSTEM, "show_touches");
            Integer oldVal = ShimLogic.parseIntOrNull(old);
            if (oldVal == null || (oldVal != 0 && oldVal != 1)) {
                Log.w("Could not read current show_touches (value=" + old + "); leaving unchanged");
            } else if (oldVal != 1) {
                planTouches = true;
                origTouches = oldVal;
            }
        }
        if (p[NativeBridge.P_STAY_AWAKE] != 0) {
            String old = BinderShim.Settings.getValue(BinderShim.TABLE_GLOBAL, "stay_on_while_plugged_in");
            Integer oldVal = ShimLogic.parseIntOrNull(old);
            if (oldVal == null || oldVal < 0) {
                Log.w("Could not read current stay_on_while_plugged_in (value=" + old + "); leaving unchanged");
            } else if (oldVal != stayAwakeMask) {
                planStay = true;
                origStay = oldVal;
            }
        }
        long reqScreenOff = p[NativeBridge.P_SCREEN_OFF_TIMEOUT];
        if (reqScreenOff >= 0) {
            String old = BinderShim.Settings.getValue(BinderShim.TABLE_SYSTEM, "screen_off_timeout");
            Integer oldVal = ShimLogic.parseIntOrNull(old);
            if (oldVal == null || oldVal < 0) {
                Log.w("Could not read current screen_off_timeout (value=" + old + "); leaving unchanged");
            } else if (oldVal != reqScreenOff) {
                planScreenOff = true;
                origScreenOff = oldVal;
            }
        }
        if (!isCamera && displayId > 0 && displayImePolicy >= 0) {
            int curIme = BinderShim.windowManager().getDisplayImePolicy(displayId);
            if (curIme < 0) {
                Log.w("Could not read current display_ime_policy for display " + displayId + "; leaving unchanged");
            } else if (curIme != displayImePolicy) {
                planImeChange = true;
                plannedImePolicy = curIme;
            }
        }

        boolean needsImeWatchdog = ShimLogic.shouldArmImeWatchdog(
                cleanupEnabled, isCamera, displayId, planImeChange, plannedImePolicy, SERVER_PATH);
        boolean deferJarUnlink = ShimLogic.shouldDeferJarUnlink(cleanupEnabled, needsImeWatchdog, keepJar);
        long wdHandle = cleanupEnabled
                ? NativeBridge.nativeStartCleanupWatchdog(
                        keepJar ? "" : SERVER_PATH,
                        planStay,
                        planStay ? origStay : -1,
                        planTouches,
                        planScreenOff ? origScreenOff : -1,
                        p[NativeBridge.P_POWER_OFF_ON_CLOSE] != 0,
                        needsImeWatchdog ? displayId : -1,
                        needsImeWatchdog ? plannedImePolicy : -1,
                        needsImeWatchdog ? SERVER_PATH : "",
                        deferJarUnlink)
                : 0;
        if (ShimLogic.shouldImmediateUnlinkOnWatchdogFailure(
                cleanupEnabled, keepJar, deferJarUnlink, wdHandle, SERVER_PATH)) {
            File self = new File(SERVER_PATH);
            if (self.exists() && !self.delete()) { Log.w("Could not unlink " + SERVER_PATH); }
        }
        boolean appliedStay = false, appliedTouches = false, appliedScreenOff = false, appliedIme = false;
        long transport = 0;
        VideoAudioBridge bridge = new VideoAudioBridge();
        VideoAudioBridge.VideoConfig videoCfg = new VideoAudioBridge.VideoConfig(p, s, sendStreamMeta, sendFrameMeta);
        BinderCallbacks cb = null;
        List<Thread> threads = new ArrayList<>();
        try {
            if (!ShimLogic.shouldApplyDeviceMutations(cleanupEnabled, wdHandle)) {
                Log.e("Cleanup watchdog failed to start; skipping device setting and IME mutations");
            } else {
                if (planTouches) {
                    BinderShim.Settings.putValue(BinderShim.TABLE_SYSTEM, "show_touches", "1");
                    appliedTouches = true;
                }
                if (planStay) {
                    BinderShim.Settings.putValue(BinderShim.TABLE_GLOBAL, "stay_on_while_plugged_in", String.valueOf(stayAwakeMask));
                    appliedStay = true;
                }
                if (planScreenOff) {
                    BinderShim.Settings.putValue(BinderShim.TABLE_SYSTEM, "screen_off_timeout", String.valueOf(reqScreenOff));
                    appliedScreenOff = true;
                }
                if (planImeChange) {
                    if (!ShimLogic.shouldApplyImeMutation(cleanupEnabled, wdHandle, needsImeWatchdog)) {
                        Log.w("Skipping display_ime_policy mutation for display " + displayId
                                + ": IME crash recovery watchdog was not armed");
                    } else if (BinderShim.windowManager().setDisplayImePolicy(displayId, displayImePolicy)) {
                        origImePolicy = plannedImePolicy;
                        appliedIme = true;
                    } else {
                        Log.w("Failed to set display_ime_policy=" + displayImePolicy
                                + " for display " + displayId + "; leaving unchanged");
                    }
                }
            }
            transport = NativeBridge.nativeOpenTransport((int) p[NativeBridge.P_SCID], p[NativeBridge.P_TUNNEL_FORWARD] != 0,
                    video, audio, control, sendDummy);
            if (transport == 0) { Log.e("nativeOpenTransport failed"); return 1; }
            if (sendDevMeta && NativeBridge.nativeSendDeviceMeta(transport, Build.MODEL) != 0) {
                Log.e("nativeSendDeviceMeta failed"); return 1;
            }
            int[] initSize = bridge.computeInitialSize(videoCfg);
            int displayW = initSize != null ? initSize[0] : 0, displayH = initSize != null ? initSize[1] : 0;
            int workers = (video ? 1 : 0) + (audio ? 1 : 0) + (control ? 1 : 0);
            if (workers == 0) { return 0; }
            Completion done = new Completion(workers);
            cb = control
                    ? new BinderCallbacks(
                            transport,
                            isCamera ? BinderShim.DISPLAY_ID_NONE : displayId,
                            !isCamera && p[NativeBridge.P_CLIPBOARD_AUTOSYNC] != 0,
                            !isCamera && p[NativeBridge.P_POWER_ON] != 0,
                            !isCamera && p[NativeBridge.P_KEEP_ACTIVE] != 0,
                            displayW, displayH, bridge)
                    : null;
            final BinderCallbacks cbRef = cb;
            if (cb != null) { cb.initMainThreadServices(); }

            if (video) {
                int vfd = NativeBridge.nativeGetVideoFd(transport);
                startWorker(threads, "hydraulics-video", done, true, () -> bridge.runVideo(vfd, videoCfg, cbRef));
            }
            if (audio) {
                int afd = NativeBridge.nativeGetAudioFd(transport);
                boolean audioDup = p[NativeBridge.P_AUDIO_DUP] != 0;
                startWorker(threads, "hydraulics-audio", done, false, () -> bridge.runAudio(
                        afd, (int) p[NativeBridge.P_AUDIO_CODEC_ID], (int) p[NativeBridge.P_AUDIO_BIT_RATE],
                        sendStreamMeta, sendFrameMeta, s[NativeBridge.S_AUDIO_ENCODER],
                        s[NativeBridge.S_AUDIO_CODEC_OPTIONS], s[NativeBridge.S_AUDIO_SOURCE], audioDup));
            }
            if (control) {
                final long tRef = transport;
                startWorker(threads, "hydraulics-control", done, true, () -> NativeBridge.nativeRunControlLoop(tRef, cbRef, displayW, displayH));
            }
            Looper.loop();
            return 0;
        } finally {
            if (cb != null) { cb.close(); }
            bridge.stop();
            if (transport != 0) { NativeBridge.nativeShutdownTransport(transport); }
            for (Thread t : threads) { t.interrupt(); }
            boolean allExited = true;
            for (Thread t : threads) {
                try { t.join(1000); } catch (InterruptedException ignored) { Thread.currentThread().interrupt(); }
                if (t.isAlive()) { allExited = false; }
            }
            if (cb != null && !cb.awaitCallbacks(1000)) { allExited = false; }
            boolean imeRestoredInProcess = false;
            if (appliedIme && origImePolicy >= 0) {
                try {
                    boolean setOk = BinderShim.windowManager().setDisplayImePolicy(displayId, origImePolicy);
                    int readBack = setOk ? BinderShim.windowManager().getDisplayImePolicy(displayId) : -1;
                    imeRestoredInProcess = ShimLogic.isImeRestoreConfirmed(setOk, readBack, origImePolicy);
                    if (!imeRestoredInProcess) {
                        Log.w("In-process display_ime_policy restore unconfirmed for display " + displayId
                                + " (setOk=" + setOk + ", readBack=" + readBack + ", expected=" + origImePolicy + ")");
                    }
                } catch (Throwable t) {
                    Log.w("In-process display_ime_policy restore failed for display " + displayId, t);
                }
            }
            if (wdHandle != 0) {
                boolean skipImeRestore = ShimLogic.shouldSkipWatchdogImeRestore(appliedIme, imeRestoredInProcess);
                NativeBridge.nativeStopCleanupWatchdog(wdHandle, false, skipImeRestore);
            } else {
                if (appliedTouches) { BinderShim.Settings.putValue(BinderShim.TABLE_SYSTEM, "show_touches", String.valueOf(origTouches)); }
                if (appliedStay) { BinderShim.Settings.putValue(BinderShim.TABLE_GLOBAL, "stay_on_while_plugged_in", String.valueOf(origStay)); }
                if (appliedScreenOff) { BinderShim.Settings.putValue(BinderShim.TABLE_SYSTEM, "screen_off_timeout", String.valueOf(origScreenOff)); }
            }
            if (transport != 0 && allExited) { NativeBridge.nativeCloseTransport(transport); }
            else if (transport != 0) { Log.w("Skipping nativeCloseTransport: worker or callback still active"); }
        }
    }

    @FunctionalInterface private interface ThrowingTask { void run() throws Throwable; }

    private static void startWorker(List<Thread> threads, String name, Completion done, boolean fatalOnExit, ThrowingTask task) {
        Thread t = new Thread(() -> {
            try { task.run(); } catch (Throwable err) { Log.e(name + " error", err); }
            finally { done.done(fatalOnExit); }
        }, name);
        threads.add(t);
        t.start();
    }

    private static void runListQueries(int flags) {
        if ((flags & NativeBridge.LIST_ENCODERS) != 0) { Log.print(BinderShim.buildEncodersReport()); }
        if ((flags & NativeBridge.LIST_DISPLAYS) != 0) { Log.print(BinderShim.buildDisplaysReport()); }
        if ((flags & (NativeBridge.LIST_CAMERAS | NativeBridge.LIST_CAMERA_SIZES | NativeBridge.LIST_APPS)) != 0) { Workarounds.apply(); }
        if ((flags & (NativeBridge.LIST_CAMERAS | NativeBridge.LIST_CAMERA_SIZES)) != 0) { Log.print(BinderShim.buildCamerasReport((flags & NativeBridge.LIST_CAMERA_SIZES) != 0)); }
        if ((flags & NativeBridge.LIST_APPS) != 0) { Log.print(BinderShim.buildAppsReport()); }
    }

    @SuppressLint("DiscouragedPrivateApi")
    private static void prepareMainLooper() {
        Looper.prepare();
        synchronized (Looper.class) {
            try {
                Field f = Looper.class.getDeclaredField("sMainLooper");
                f.setAccessible(true);
                f.set(null, Looper.myLooper());
            } catch (ReflectiveOperationException e) { throw new AssertionError("Failed to prepare main Looper", e); }
        }
    }

    @SuppressWarnings("deprecation")
    private static void dropRootPrivileges() {
        try { if (Os.getuid() == 0) { Os.setuid(2000); } }
        catch (Exception e) { Log.w("Cannot drop UID to shell (2000)", e); }
    }
}
