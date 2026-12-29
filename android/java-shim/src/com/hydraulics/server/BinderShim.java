// SPDX-License-Identifier: Apache-2.0
package com.hydraulics.server;

import android.annotation.SuppressLint;
import android.annotation.TargetApi;
import android.app.ActivityOptions;
import android.content.*;
import android.content.pm.*;
import android.graphics.Rect;
import android.hardware.camera2.*;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.hardware.display.VirtualDisplay;
import android.media.*;
import android.os.*;
import android.system.Os;
import android.util.Range;
import android.view.*;
import java.io.*;
import java.lang.reflect.*;
import java.nio.charset.StandardCharsets;
import java.text.DecimalFormat;
import java.util.*;
import java.util.regex.*;

/**
 * Consolidated hidden-API Binder wrappers for Android 10-16 (API 29-36),
 * covering Motorola Android 14 (SDK 34) and OnePlus/OPPO Android 16 (SDK 36).
 */
@SuppressLint("PrivateApi,BlockedPrivateApi,SoonBlockedPrivateApi,DiscouragedPrivateApi")
final class BinderShim {

    static final int DISPLAY_ID_NONE = -1, POWER_MODE_OFF = 0, POWER_MODE_NORMAL = 2;
    static final int INJECT_ASYNC = 0, INJECT_WAIT_FOR_FINISH = 2;
    static final String TABLE_SYSTEM = "system", TABLE_GLOBAL = "global";

    private static final Method GET_SERVICE;
    private static volatile DisplayManager dm;
    private static volatile WindowManager wm;
    private static volatile InputManager im;
    private static volatile PowerManager pm;
    private static volatile StatusBarManager sbm;
    private static volatile ClipboardManager cm;
    private static volatile ActivityManager am;
    private static volatile boolean cmChecked;

    static {
        try {
            GET_SERVICE = Class.forName("android.os.ServiceManager").getDeclaredMethod("getService", String.class);
        } catch (Exception e) {
            throw new AssertionError("Missing ServiceManager.getService", e);
        }
    }

    private BinderShim() {
    }

    private static IInterface getService(String name, String aidlType) {
        try {
            IBinder binder = (IBinder) GET_SERVICE.invoke(null, name);
            if (binder == null) {
                throw new IllegalStateException("Binder service unavailable: " + name);
            }
            return (IInterface) Class.forName(aidlType + "$Stub").getMethod("asInterface", IBinder.class).invoke(null, binder);
        } catch (ReflectiveOperationException e) {
            throw new AssertionError("Failed to bind service " + name, e);
        }
    }

    private static Method findMethod(Class<?> cls, String name, Class<?>[]... sigs) throws NoSuchMethodException {
        for (Class<?>[] sig : sigs) {
            try {
                return cls.getMethod(name, sig);
            } catch (NoSuchMethodException ignored) {
            }
        }
        throw new NoSuchMethodException(cls.getName() + "." + name);
    }

    static synchronized DisplayManager displayManager() {
        return dm != null ? dm : (dm = DisplayManager.create());
    }

    static synchronized WindowManager windowManager() {
        return wm != null ? wm : (wm = new WindowManager(getService("window", "android.view.IWindowManager")));
    }

    static synchronized InputManager inputManager() {
        return im != null ? im : (im = InputManager.create());
    }

    static synchronized PowerManager powerManager() {
        return pm != null ? pm : (pm = new PowerManager(getService("power", "android.os.IPowerManager")));
    }

    static synchronized StatusBarManager statusBarManager() {
        return sbm != null ? sbm : (sbm = new StatusBarManager(getService("statusbar", "com.android.internal.statusbar.IStatusBarService")));
    }

    static synchronized ClipboardManager clipboardManager() {
        if (!cmChecked) {
            cmChecked = true;
            cm = ClipboardManager.create();
        }
        return cm;
    }

    static synchronized ActivityManager activityManager() {
        return am != null ? am : (am = ActivityManager.create());
    }

    static CameraManager cameraManager() throws ReflectiveOperationException {
        return CameraManager.class.getDeclaredConstructor(Context.class).newInstance(FakeContext.get());
    }

    static boolean injectEvent(InputEvent event, int displayId, int mode) {
        return (displayId == 0 || InputManager.setDisplayId(event, displayId))
                && inputManager().injectInputEvent(event, mode);
    }

    static boolean injectKeyEvent(int action, int keyCode, int repeat, int metaState, int displayId, int mode) {
        long now = SystemClock.uptimeMillis();
        KeyEvent ev = new KeyEvent(now, now, action, keyCode, repeat, metaState,
                KeyCharacterMap.VIRTUAL_KEYBOARD, 0, 0, InputDevice.SOURCE_KEYBOARD);
        return injectEvent(ev, displayId, mode);
    }

    static boolean pressReleaseKey(int keyCode, int displayId, int mode) {
        return injectKeyEvent(KeyEvent.ACTION_DOWN, keyCode, 0, 0, displayId, mode)
                && injectKeyEvent(KeyEvent.ACTION_UP, keyCode, 0, 0, displayId, mode);
    }

    static boolean setDisplayPower(boolean on) {
        int mode = on ? POWER_MODE_NORMAL : POWER_MODE_OFF;
        boolean multi = Build.VERSION.SDK_INT >= 29
                && !(Build.VERSION.SDK_INT >= 34 && "honor".equalsIgnoreCase(Build.BRAND) && SurfaceControl.hasBuiltIn());
        if (multi) {
            boolean useDc = Build.VERSION.SDK_INT >= 34 && !SurfaceControl.hasPhysicalIds();
            long[] ids = useDc ? DisplayControl.getPhysicalDisplayIds() : SurfaceControl.getPhysicalDisplayIds();
            if (ids != null && ids.length > 0) {
                boolean ok = true;
                for (long id : ids) {
                    IBinder tok = useDc ? DisplayControl.getPhysicalDisplayToken(id) : SurfaceControl.getPhysicalDisplayToken(id);
                    ok &= tok != null && SurfaceControl.setDisplayPowerMode(tok, mode);
                }
                return ok;
            }
        }
        IBinder builtIn = SurfaceControl.getBuiltInDisplay();
        if (builtIn == null) {
            Log.e("Could not get built-in display token");
            return false;
        }
        return SurfaceControl.setDisplayPowerMode(builtIn, mode);
    }

    static void rotateDevice(int displayId) {
        WindowManager w = windowManager();
        boolean autoRotate = !w.isRotationFrozen(displayId);
        int current = displayId == 0 ? w.getRotation() : (displayManager().getDisplayInfo(displayId) != null ? displayManager().getDisplayInfo(displayId).rotation : 0);
        int target = (current & 1) ^ 1;
        Log.i("Device rotation requested: " + (target == 0 ? "portrait" : "landscape"));
        w.freezeRotation(displayId, target);
        if (autoRotate) {
            if (displayId == 0) {
                SystemClock.sleep(10);
            }
            w.thawRotation(displayId);
        }
    }

    static void startApp(String spec, int displayId) {
        boolean forceStop = spec.startsWith("+");
        String query = forceStop ? spec.substring(1) : spec;
        PackageManager pkgMgr = FakeContext.get().getPackageManager();
        String pkg = query, label = query;
        if (query.startsWith("?")) {
            String prefix = query.substring(1).toLowerCase(Locale.ROOT);
            List<ApplicationInfo> matches = new ArrayList<>();
            for (ApplicationInfo info : pkgMgr.getInstalledApplications(PackageManager.GET_META_DATA)) {
                if (info.enabled && getLaunchIntent(pkgMgr, info.packageName) != null
                        && pkgMgr.getApplicationLabel(info).toString().toLowerCase(Locale.ROOT).startsWith(prefix)) {
                    matches.add(info);
                }
            }
            if (matches.size() != 1) {
                Log.w((matches.isEmpty() ? "No app" : "Multiple apps") + " found for \"" + query.substring(1) + "\"");
                return;
            }
            pkg = matches.get(0).packageName;
            label = pkgMgr.getApplicationLabel(matches.get(0)).toString();
        }
        Intent launch = getLaunchIntent(pkgMgr, pkg);
        if (launch == null) {
            Log.w("Cannot create launch intent for app " + pkg);
            return;
        }
        launch.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        ActivityOptions opts = ActivityOptions.makeBasic();
        opts.setLaunchDisplayId(displayId);
        if (forceStop) {
            activityManager().forceStopPackage(pkg);
        }
        Log.i("Starting app \"" + label + "\" [" + pkg + "] on display " + displayId + "...");
        activityManager().startActivity(launch, opts.toBundle());
    }

    private static Intent getLaunchIntent(PackageManager pkgMgr, String pkg) {
        Intent i = pkgMgr.getLaunchIntentForPackage(pkg);
        return i != null ? i : pkgMgr.getLeanbackLaunchIntentForPackage(pkg);
    }

    static final class DisplayInfo {
        final int displayId, width, height, rotation, layerStack, flags, dpi, type;
        final String name;
        DisplayInfo(int displayId, int width, int height, int rotation, int layerStack, int flags, int dpi, int type, String name) {
            this.displayId = displayId; this.width = width; this.height = height; this.rotation = rotation;
            this.layerStack = layerStack; this.flags = flags; this.dpi = dpi; this.type = type; this.name = name;
        }
    }

    static final class DisplayManager {
        private static final long EVENT_FLAG_DISPLAY_CHANGED = 1L << 2;
        private final Object global;
        private Method getInfoMethod, createVdMethod;

        private DisplayManager(Object global) { this.global = global; }

        static DisplayManager create() {
            try {
                return new DisplayManager(Class.forName("android.hardware.display.DisplayManagerGlobal")
                        .getDeclaredMethod("getInstance").invoke(null));
            } catch (ReflectiveOperationException e) {
                throw new AssertionError("DisplayManagerGlobal unavailable", e);
            }
        }

        synchronized DisplayInfo getDisplayInfo(int displayId) {
            try {
                if (getInfoMethod == null) {
                    getInfoMethod = global.getClass().getMethod("getDisplayInfo", int.class);
                }
                Object info = getInfoMethod.invoke(global, displayId);
                if (info == null) {
                    return parseDumpsysDisplay(displayId);
                }
                Class<?> c = info.getClass();
                return new DisplayInfo(displayId,
                        c.getDeclaredField("logicalWidth").getInt(info), c.getDeclaredField("logicalHeight").getInt(info),
                        c.getDeclaredField("rotation").getInt(info), c.getDeclaredField("layerStack").getInt(info),
                        c.getDeclaredField("flags").getInt(info), c.getDeclaredField("logicalDensityDpi").getInt(info),
                        c.getDeclaredField("type").getInt(info), (String) c.getDeclaredField("name").get(info));
            } catch (ReflectiveOperationException e) {
                Log.w("getDisplayInfo failed for " + displayId, e);
                return parseDumpsysDisplay(displayId);
            }
        }

        int[] getDisplayIds() {
            try {
                return (int[]) global.getClass().getMethod("getDisplayIds").invoke(global);
            } catch (ReflectiveOperationException e) {
                throw new AssertionError("getDisplayIds failed", e);
            }
        }

        VirtualDisplay createVirtualDisplay(String name, int w, int h, int mirrorId, Surface surface) throws Exception {
            if (createVdMethod == null) {
                createVdMethod = android.hardware.display.DisplayManager.class
                        .getMethod("createVirtualDisplay", String.class, int.class, int.class, int.class, Surface.class);
            }
            return (VirtualDisplay) createVdMethod.invoke(null, name, w, h, mirrorId, surface);
        }

        VirtualDisplay createNewVirtualDisplay(String name, int w, int h, int dpi, Surface surface, int flags) throws Exception {
            Constructor<android.hardware.display.DisplayManager> ctor =
                    android.hardware.display.DisplayManager.class.getDeclaredConstructor(Context.class);
            ctor.setAccessible(true);
            return ctor.newInstance(FakeContext.get()).createVirtualDisplay(name, w, h, dpi, surface, flags);
        }

        Object registerDisplayListener(final int filterDisplayId, final Runnable onChanged, Handler handler) {
            if (global == null || onChanged == null) {
                Log.w("Could not register display listener: DisplayManagerGlobal or callback unavailable");
                return null;
            }
            try {
                Class<?> iface = Class.forName("android.hardware.display.DisplayManager$DisplayListener");
                Object proxy = Proxy.newProxyInstance(ClassLoader.getSystemClassLoader(), new Class<?>[]{iface}, (p, m, a) -> {
                    String mn = m.getName();
                    if ("onDisplayChanged".equals(mn) && a != null && a.length == 1
                            && a[0] instanceof Integer && ((Integer) a[0]) == filterDisplayId) { onChanged.run(); }
                    else if ("toString".equals(mn)) { return "HydraulicsDisplayListener"; }
                    else if ("hashCode".equals(mn)) { return System.identityHashCode(p); }
                    else if ("equals".equals(mn)) { return a != null && a.length == 1 && p == a[0]; }
                    return null;
                });
                Method m = findMethod(global.getClass(), "registerDisplayListener",
                        new Class<?>[]{iface, Handler.class, long.class, String.class},
                        new Class<?>[]{iface, Handler.class, long.class},
                        new Class<?>[]{iface, Handler.class});
                int n = m.getParameterTypes().length;
                if (n == 4) { m.invoke(global, proxy, handler, EVENT_FLAG_DISPLAY_CHANGED, FakeContext.PACKAGE_NAME); }
                else if (n == 3) { m.invoke(global, proxy, handler, EVENT_FLAG_DISPLAY_CHANGED); }
                else { m.invoke(global, proxy, handler); }
                return proxy;
            } catch (Exception e) {
                Throwable cause = (e instanceof InvocationTargetException && e.getCause() != null)
                        ? e.getCause() : e;
                Log.w("Could not register display listener: " + cause.getMessage(), cause);
                return null;
            }
        }

        void unregisterDisplayListener(Object proxy) {
            if (proxy == null) { return; }
            try {
                Class<?> iface = Class.forName("android.hardware.display.DisplayManager$DisplayListener");
                global.getClass().getMethod("unregisterDisplayListener", iface).invoke(global, proxy);
            } catch (Exception e) {
                Log.w("Could not unregister display listener", e);
            }
        }

        private static DisplayInfo parseDumpsysDisplay(int displayId) {
            try {
                java.lang.Process proc = new ProcessBuilder("dumpsys", "display").start();
                ByteArrayOutputStream bos = new ByteArrayOutputStream();
                try (InputStream in = proc.getInputStream()) {
                    byte[] buf = new byte[8192];
                    int n;
                    while ((n = in.read(buf)) != -1) { bos.write(buf, 0, n); }
                }
                if (proc.waitFor() != 0) { return null; }
                String out = bos.toString(StandardCharsets.UTF_8.name());
                Matcher m = Pattern.compile("^    mOverrideDisplayInfo=DisplayInfo\\{\".*?, displayId " + displayId
                        + "\\b.*?(, FLAG_.*)?, real ([0-9]+) x ([0-9]+).*?, rotation ([0-9]+).*?, density ([0-9]+).*?, layerStack ([0-9]+)",
                        Pattern.MULTILINE).matcher(out);
                if (!m.find()) { return null; }
                int flags = 0;
                if (m.group(1) != null) {
                    Matcher fm = Pattern.compile("FLAG_[A-Z_]+").matcher(m.group(1));
                    while (fm.find()) {
                        try { flags |= Display.class.getDeclaredField(fm.group()).getInt(null); } catch (ReflectiveOperationException ignored) {}
                    }
                }
                return new DisplayInfo(displayId, Integer.parseInt(m.group(2)), Integer.parseInt(m.group(3)),
                        Integer.parseInt(m.group(4)), Integer.parseInt(m.group(6)), flags, Integer.parseInt(m.group(5)), 0, null);
            } catch (Exception e) {
                Log.w("dumpsys display fallback failed", e);
                return null;
            }
        }
    }

    static final class SurfaceControl {
        private static final Class<?> CLS;
        private static Method builtInM, physIdsM, physTokM, powerM;
        static {
            try { CLS = Class.forName("android.view.SurfaceControl"); }
            catch (ClassNotFoundException e) { throw new AssertionError(e); }
        }
        private SurfaceControl() {}

        static IBinder createDisplay(String name, boolean secure) throws Exception {
            return (IBinder) CLS.getMethod("createDisplay", String.class, boolean.class).invoke(null, name, secure);
        }

        static void setDisplaySurface(IBinder tok, Surface s, Rect src, Rect dst, int layerStack) throws Exception {
            CLS.getMethod("openTransaction").invoke(null);
            try {
                CLS.getMethod("setDisplaySurface", IBinder.class, Surface.class).invoke(null, tok, s);
                CLS.getMethod("setDisplayProjection", IBinder.class, int.class, Rect.class, Rect.class).invoke(null, tok, 0, src, dst);
                CLS.getMethod("setDisplayLayerStack", IBinder.class, int.class).invoke(null, tok, layerStack);
            } finally {
                CLS.getMethod("closeTransaction").invoke(null);
            }
        }

        static void destroyDisplay(IBinder tok) {
            try { CLS.getMethod("destroyDisplay", IBinder.class).invoke(null, tok); }
            catch (Exception e) { Log.w("destroyDisplay failed", e); }
        }

        static boolean hasBuiltIn() {
            try {
                if (builtInM == null) { builtInM = Build.VERSION.SDK_INT < 29 ? CLS.getMethod("getBuiltInDisplay", int.class) : CLS.getMethod("getInternalDisplayToken"); }
                return true;
            } catch (NoSuchMethodException e) { return false; }
        }
        static IBinder getBuiltInDisplay() {
            try { return hasBuiltIn() ? (IBinder) (Build.VERSION.SDK_INT < 29 ? builtInM.invoke(null, 0) : builtInM.invoke(null)) : null; }
            catch (ReflectiveOperationException e) { Log.e("getBuiltInDisplay failed", e); return null; }
        }
        static boolean hasPhysicalIds() {
            try { if (physIdsM == null) { physIdsM = CLS.getMethod("getPhysicalDisplayIds"); } return true; }
            catch (NoSuchMethodException e) { return false; }
        }
        static long[] getPhysicalDisplayIds() {
            try { return hasPhysicalIds() ? (long[]) physIdsM.invoke(null) : null; }
            catch (ReflectiveOperationException e) { Log.e("getPhysicalDisplayIds failed", e); return null; }
        }
        static IBinder getPhysicalDisplayToken(long id) {
            try {
                if (physTokM == null) { physTokM = CLS.getMethod("getPhysicalDisplayToken", long.class); }
                return (IBinder) physTokM.invoke(null, id);
            } catch (ReflectiveOperationException e) { Log.e("getPhysicalDisplayToken failed", e); return null; }
        }
        static boolean setDisplayPowerMode(IBinder tok, int mode) {
            try {
                if (powerM == null) { powerM = CLS.getMethod("setDisplayPowerMode", IBinder.class, int.class); }
                powerM.invoke(null, tok, mode); return true;
            } catch (ReflectiveOperationException e) { Log.e("setDisplayPowerMode failed", e); return false; }
        }
    }

    @TargetApi(34)
    static final class DisplayControl {
        private static final Class<?> CLS;
        private static Method idsM, tokM;
        static {
            Class<?> c = null;
            try {
                String cp = Os.getenv("SYSTEMSERVERCLASSPATH");
                if (cp != null && !cp.isEmpty()) {
                    Method create = Class.forName("com.android.internal.os.ClassLoaderFactory").getDeclaredMethod("createClassLoader",
                            String.class, String.class, String.class, ClassLoader.class, int.class, boolean.class, String.class);
                    ClassLoader cl = (ClassLoader) create.invoke(null, cp, null, null, ClassLoader.getSystemClassLoader(), 0, true, null);
                    c = cl.loadClass("com.android.server.display.DisplayControl");
                    Method loadLib = Runtime.class.getDeclaredMethod("loadLibrary0", Class.class, String.class);
                    loadLib.setAccessible(true);
                    loadLib.invoke(Runtime.getRuntime(), c, "android_servers");
                }
            } catch (Throwable t) { Log.e("Could not initialize DisplayControl", t); }
            CLS = c;
        }
        private DisplayControl() {}

        static long[] getPhysicalDisplayIds() {
            if (CLS == null) { return null; }
            try {
                if (idsM == null) { idsM = CLS.getMethod("getPhysicalDisplayIds"); }
                return (long[]) idsM.invoke(null);
            } catch (ReflectiveOperationException e) { Log.e("DisplayControl.getPhysicalDisplayIds failed", e); return null; }
        }

        static IBinder getPhysicalDisplayToken(long id) {
            if (CLS == null) { return null; }
            try {
                if (tokM == null) { tokM = CLS.getMethod("getPhysicalDisplayToken", long.class); }
                return (IBinder) tokM.invoke(null, id);
            } catch (ReflectiveOperationException e) { Log.e("DisplayControl.getPhysicalDisplayToken failed", e); return null; }
        }
    }

    static final class InputManager {
        private final android.hardware.input.InputManager mgr;
        private Method injectM;
        private static Method setDisplayM, setBtnM;
        private long lastPermLogMs;

        private InputManager(android.hardware.input.InputManager mgr) { this.mgr = mgr; }
        static InputManager create() {
            return new InputManager((android.hardware.input.InputManager) FakeContext.get().getSystemService(Context.INPUT_SERVICE));
        }

        boolean injectInputEvent(InputEvent ev, int mode) {
            try {
                if (injectM == null) { injectM = android.hardware.input.InputManager.class.getMethod("injectInputEvent", InputEvent.class, int.class); }
                return (boolean) injectM.invoke(mgr, ev, mode);
            } catch (ReflectiveOperationException e) {
                if (e instanceof InvocationTargetException && e.getCause() instanceof SecurityException) {
                    long now = System.currentTimeMillis();
                    if (now - lastPermLogMs >= 3000) { lastPermLogMs = now; Log.e(e.getCause().getMessage()); }
                    return false;
                }
                Log.e("injectInputEvent failed", e);
                return false;
            }
        }

        static boolean setDisplayId(InputEvent ev, int id) {
            try {
                if (setDisplayM == null) { setDisplayM = InputEvent.class.getMethod("setDisplayId", int.class); }
                setDisplayM.invoke(ev, id); return true;
            } catch (ReflectiveOperationException e) { Log.e("setDisplayId failed", e); return false; }
        }

        static boolean setActionButton(MotionEvent ev, int btn) {
            try {
                if (setBtnM == null) { setBtnM = MotionEvent.class.getMethod("setActionButton", int.class); }
                setBtnM.invoke(ev, btn); return true;
            } catch (ReflectiveOperationException e) { Log.e("setActionButton failed", e); return false; }
        }
    }

    static final class WindowManager {
        private static final int DISPLAY_IME_POLICY_LOCAL = 0, DISPLAY_IME_POLICY_FALLBACK_DISPLAY = 1, DISPLAY_IME_POLICY_HIDE = 2;
        private final IInterface mgr;
        private Method rotM, frozenM, freezeM, thawM, getImeM, setImeM;
        WindowManager(IInterface mgr) { this.mgr = mgr; }

        int getRotation() {
            try {
                if (rotM == null) {
                    try { rotM = mgr.getClass().getMethod("getDefaultDisplayRotation"); }
                    catch (NoSuchMethodException e) { rotM = mgr.getClass().getMethod("getRotation"); }
                }
                return (int) rotM.invoke(mgr);
            } catch (ReflectiveOperationException e) { Log.e("getRotation failed", e); return 0; }
        }

        boolean isRotationFrozen(int displayId) {
            try {
                if (frozenM == null) {
                    try { frozenM = mgr.getClass().getMethod("isDisplayRotationFrozen", int.class); }
                    catch (NoSuchMethodException e) { frozenM = mgr.getClass().getMethod("isRotationFrozen"); }
                }
                return frozenM.getParameterTypes().length == 1 ? (boolean) frozenM.invoke(mgr, displayId) : (boolean) frozenM.invoke(mgr);
            } catch (ReflectiveOperationException e) { Log.e("isRotationFrozen failed", e); return false; }
        }

        void freezeRotation(int displayId, int rot) {
            try {
                if (freezeM == null) {
                    try { freezeM = findMethod(mgr.getClass(), "freezeDisplayRotation", new Class<?>[]{int.class, int.class, String.class}, new Class<?>[]{int.class, int.class}); }
                    catch (NoSuchMethodException e) { freezeM = mgr.getClass().getMethod("freezeRotation", int.class); }
                }
                int n = freezeM.getParameterTypes().length;
                if (n == 3) { freezeM.invoke(mgr, displayId, rot, "hydraulics#freezeRotation"); }
                else if (n == 2) { freezeM.invoke(mgr, displayId, rot); }
                else if (displayId == 0) { freezeM.invoke(mgr, rot); }
            } catch (ReflectiveOperationException e) { Log.e("freezeRotation failed", e); }
        }

        void thawRotation(int displayId) {
            try {
                if (thawM == null) {
                    try { thawM = findMethod(mgr.getClass(), "thawDisplayRotation", new Class<?>[]{int.class, String.class}, new Class<?>[]{int.class}); }
                    catch (NoSuchMethodException e) { thawM = mgr.getClass().getMethod("thawRotation"); }
                }
                int n = thawM.getParameterTypes().length;
                if (n == 2) { thawM.invoke(mgr, displayId, "hydraulics#thawRotation"); }
                else if (n == 1) { thawM.invoke(mgr, displayId); }
                else if (displayId == 0) { thawM.invoke(mgr); }
            } catch (ReflectiveOperationException e) { Log.e("thawRotation failed", e); }
        }

        int getDisplayImePolicy(int displayId) {
            try {
                if (getImeM == null) {
                    if (Build.VERSION.SDK_INT >= 31) {
                        getImeM = mgr.getClass().getMethod("getDisplayImePolicy", int.class);
                    } else {
                        getImeM = mgr.getClass().getMethod("shouldShowIme", int.class);
                    }
                }
                if (Build.VERSION.SDK_INT >= 31) {
                    return (int) getImeM.invoke(mgr, displayId);
                }
                return ((boolean) getImeM.invoke(mgr, displayId))
                        ? DISPLAY_IME_POLICY_LOCAL : DISPLAY_IME_POLICY_FALLBACK_DISPLAY;
            } catch (ReflectiveOperationException e) {
                Log.w("getDisplayImePolicy unavailable for display " + displayId + ": " + e.getMessage());
                return -1;
            }
        }

        boolean setDisplayImePolicy(int displayId, int policy) {
            try {
                if (setImeM == null) {
                    if (Build.VERSION.SDK_INT >= 31) {
                        setImeM = mgr.getClass().getMethod("setDisplayImePolicy", int.class, int.class);
                    } else {
                        setImeM = mgr.getClass().getMethod("setShouldShowIme", int.class, boolean.class);
                    }
                }
                if (Build.VERSION.SDK_INT >= 31) {
                    setImeM.invoke(mgr, displayId, policy);
                    return true;
                } else if (policy != DISPLAY_IME_POLICY_HIDE) {
                    setImeM.invoke(mgr, displayId, policy == DISPLAY_IME_POLICY_LOCAL);
                    return true;
                } else {
                    Log.w("DISPLAY_IME_POLICY_HIDE is not supported before Android 12");
                    return false;
                }
            } catch (Exception e) {
                Log.w("setDisplayImePolicy unavailable for display " + displayId + ": " + e.getMessage());
                return false;
            }
        }
    }

    static final class PowerManager {
        private static final int USER_ACTIVITY_EVENT_OTHER = 0;
        private final IInterface mgr;
        private Method screenOnM, userActivityM;
        PowerManager(IInterface mgr) { this.mgr = mgr; }

        boolean isScreenOn(int displayId) {
            try {
                if (screenOnM == null) {
                    try {
                        screenOnM = Build.VERSION.SDK_INT >= 34
                                ? mgr.getClass().getMethod("isDisplayInteractive", int.class)
                                : mgr.getClass().getMethod("isInteractive");
                    } catch (NoSuchMethodException e) { screenOnM = mgr.getClass().getMethod("isInteractive"); }
                }
                return screenOnM.getParameterTypes().length == 1
                        ? (boolean) screenOnM.invoke(mgr, displayId) : (boolean) screenOnM.invoke(mgr);
            } catch (ReflectiveOperationException e) { Log.e("isScreenOn failed", e); return false; }
        }

        void userActivity(int displayId) {
            try {
                if (userActivityM == null) {
                    if (Build.VERSION.SDK_INT >= 31) {
                        userActivityM = mgr.getClass().getMethod("userActivity", int.class, long.class, int.class, int.class);
                    } else {
                        userActivityM = mgr.getClass().getMethod("userActivity", long.class, int.class, int.class);
                    }
                }
                long now = SystemClock.uptimeMillis();
                if (Build.VERSION.SDK_INT >= 31) {
                    userActivityM.invoke(mgr, displayId, now, USER_ACTIVITY_EVENT_OTHER, 0);
                } else {
                    userActivityM.invoke(mgr, now, USER_ACTIVITY_EVENT_OTHER, 0);
                }
            } catch (ReflectiveOperationException e) { Log.w("userActivity failed: " + e.getMessage()); }
        }
    }

    static final class StatusBarManager {
        private final IInterface mgr;
        private Method notifM, settingsM, collapseM;
        StatusBarManager(IInterface mgr) { this.mgr = mgr; }

        void expandNotificationsPanel() {
            try {
                if (notifM == null) { notifM = findMethod(mgr.getClass(), "expandNotificationsPanel", new Class<?>[]{}, new Class<?>[]{int.class}); }
                if (notifM.getParameterTypes().length == 1) { notifM.invoke(mgr, 0); } else { notifM.invoke(mgr); }
            } catch (ReflectiveOperationException e) { Log.e("expandNotificationsPanel failed", e); }
        }

        void expandSettingsPanel() {
            try {
                if (settingsM == null) { settingsM = findMethod(mgr.getClass(), "expandSettingsPanel", new Class<?>[]{String.class}, new Class<?>[]{}); }
                if (settingsM.getParameterTypes().length == 1) { settingsM.invoke(mgr, (Object) null); } else { settingsM.invoke(mgr); }
            } catch (ReflectiveOperationException e) { Log.e("expandSettingsPanel failed", e); }
        }

        void collapsePanels() {
            try {
                if (collapseM == null) { collapseM = mgr.getClass().getMethod("collapsePanels"); }
                collapseM.invoke(mgr);
            } catch (ReflectiveOperationException e) { Log.e("collapsePanels failed", e); }
        }
    }

    static final class ClipboardManager {
        private final android.content.ClipboardManager mgr;
        private ClipboardManager(android.content.ClipboardManager mgr) { this.mgr = mgr; }
        static ClipboardManager create() {
            try {
                android.content.ClipboardManager c = (android.content.ClipboardManager) FakeContext.get().getSystemService(Context.CLIPBOARD_SERVICE);
                return c != null ? new ClipboardManager(c) : null;
            } catch (Exception e) { Log.w("ClipboardManager unavailable", e); return null; }
        }
        String getTextChecked() {
            ClipData clip = mgr.getPrimaryClip();
            CharSequence t = (clip != null && clip.getItemCount() > 0) ? clip.getItemAt(0).getText() : null;
            return t != null ? t.toString() : "";
        }
        String getText() {
            try {
                String t = getTextChecked();
                return t.isEmpty() ? null : t;
            } catch (Exception e) { Log.w("Could not read clipboard", e); return null; }
        }
        boolean setTextChecked(String text) {
            if (text.equals(getTextChecked())) { return false; }
            mgr.setPrimaryClip(ClipData.newPlainText(null, text));
            return true;
        }
        boolean setText(String text) {
            try {
                return setTextChecked(text);
            } catch (Exception e) { Log.w("Could not set clipboard", e); return false; }
        }
        void addListener(android.content.ClipboardManager.OnPrimaryClipChangedListener l) {
            try { mgr.addPrimaryClipChangedListener(l); } catch (Exception e) { Log.w("Could not add clipboard listener", e); }
        }
        void removeListener(android.content.ClipboardManager.OnPrimaryClipChangedListener l) {
            try { mgr.removePrimaryClipChangedListener(l); } catch (Exception e) { Log.w("Could not remove clipboard listener", e); }
        }
    }

    static final class ActivityManager {
        private final IInterface mgr;
        private Method getProvM, rmProvM, startActM, stopPkgM, bcastM;
        private ActivityManager(IInterface mgr) { this.mgr = mgr; }

        static ActivityManager create() {
            try {
                return new ActivityManager((IInterface) Class.forName("android.app.ActivityManagerNative")
                        .getDeclaredMethod("getDefault").invoke(null));
            } catch (ReflectiveOperationException e) { throw new AssertionError("ActivityManager unavailable", e); }
        }

        IContentProvider getContentProviderExternal(String name, IBinder token) {
            try {
                if (getProvM == null) {
                    getProvM = findMethod(mgr.getClass(), "getContentProviderExternal",
                            new Class<?>[]{String.class, int.class, IBinder.class, String.class},
                            new Class<?>[]{String.class, int.class, IBinder.class});
                }
                Object holder = getProvM.getParameterTypes().length == 4
                        ? getProvM.invoke(mgr, name, FakeContext.ROOT_UID, token, null)
                        : getProvM.invoke(mgr, name, FakeContext.ROOT_UID, token);
                if (holder == null) { return null; }
                Field f = holder.getClass().getDeclaredField("provider");
                f.setAccessible(true);
                return (IContentProvider) f.get(holder);
            } catch (ReflectiveOperationException e) { Log.e("getContentProviderExternal failed", e); return null; }
        }

        void removeContentProviderExternal(String name, IBinder token) {
            try {
                if (rmProvM == null) { rmProvM = mgr.getClass().getMethod("removeContentProviderExternal", String.class, IBinder.class); }
                rmProvM.invoke(mgr, name, token);
            } catch (ReflectiveOperationException e) { Log.w("removeContentProviderExternal failed", e); }
        }

        int startActivityWithResult(Intent intent, Bundle opts) throws Throwable {
            if (startActM == null) {
                startActM = mgr.getClass().getMethod("startActivityAsUser", Class.forName("android.app.IApplicationThread"),
                        String.class, Intent.class, String.class, IBinder.class, String.class,
                        int.class, int.class, Class.forName("android.app.ProfilerInfo"), Bundle.class, int.class);
            }
            try {
                Object res = startActM.invoke(mgr, null, FakeContext.PACKAGE_NAME, intent, null, null, null, 0, 0, null, opts, -2);
                return (res instanceof Integer) ? (Integer) res : -1;
            } catch (InvocationTargetException e) {
                throw e.getCause() != null ? e.getCause() : e;
            }
        }

        void startActivity(Intent intent, Bundle opts) {
            try {
                startActivityWithResult(intent, opts);
            } catch (Throwable t) { Log.e("startActivity failed", t); }
        }

        boolean forceStopPackageChecked(String pkg) {
            try {
                if (stopPkgM == null) { stopPkgM = mgr.getClass().getMethod("forceStopPackage", String.class, int.class); }
                stopPkgM.invoke(mgr, pkg, -2);
                return true;
            } catch (Throwable t) {
                Log.e("forceStopPackage failed", t);
                return false;
            }
        }

        void forceStopPackage(String pkg) {
            forceStopPackageChecked(pkg);
        }

        void sendBroadcast(Intent intent) {
            try {
                if (bcastM == null) {
                    bcastM = mgr.getClass().getMethod("broadcastIntent", Class.forName("android.app.IApplicationThread"),
                            Intent.class, String.class, Class.forName("android.content.IIntentReceiver"), int.class,
                            String.class, Bundle.class, String[].class, int.class, Bundle.class, boolean.class, boolean.class, int.class);
                }
                bcastM.invoke(mgr, null, intent, null, null, 0, null, null, null, -1, null, true, false, -2);
            } catch (Throwable t) { Log.e("sendBroadcast failed", t); }
        }
    }

    static final class Settings {
        private Settings() {}
        static String getValue(String table, String key) { return call(table, "GET_" + table, key, null); }
        static void putValue(String table, String key, String val) { call(table, "PUT_" + table, key, val); }

        private static String call(String table, String methodName, String key, String value) {
            IBinder token = new Binder();
            ActivityManager act = activityManager();
            Object provider = act.getContentProviderExternal("settings", token);
            if (provider == null) { Log.w("Settings provider unavailable"); return null; }
            try {
                Bundle extras = new Bundle();
                extras.putInt("_user", FakeContext.ROOT_UID);
                if (value != null) { extras.putString("value", value); }
                Bundle res;
                if (Build.VERSION.SDK_INT >= 31) {
                    Method m = provider.getClass().getMethod("call", AttributionSource.class, String.class, String.class, String.class, Bundle.class);
                    res = (Bundle) m.invoke(provider, FakeContext.get().getAttributionSource(), "settings", methodName, key, extras);
                } else {
                    Method m = findMethod(provider.getClass(), "call",
                            new Class<?>[]{String.class, String.class, String.class, String.class, String.class, Bundle.class},
                            new Class<?>[]{String.class, String.class, String.class, String.class, Bundle.class});
                    res = m.getParameterTypes().length == 6
                            ? (Bundle) m.invoke(provider, FakeContext.PACKAGE_NAME, null, "settings", methodName, key, extras)
                            : (Bundle) m.invoke(provider, FakeContext.PACKAGE_NAME, "settings", methodName, key, extras);
                }
                return res != null ? res.getString("value") : null;
            } catch (Exception e) { Log.w("Settings call failed for " + table + "/" + key, e); return null; }
            finally { act.removeContentProviderExternal("settings", token); }
        }
    }

    static String buildEncodersReport() {
        StringBuilder sb = new StringBuilder();
        MediaCodecList list = new MediaCodecList(MediaCodecList.REGULAR_CODECS);
        appendEncoders(sb, list, "video", new String[]{"h264", "h265", "av1", "vp8", "vp9"},
                new String[]{MediaFormat.MIMETYPE_VIDEO_AVC, MediaFormat.MIMETYPE_VIDEO_HEVC,
                        MediaFormat.MIMETYPE_VIDEO_AV1, MediaFormat.MIMETYPE_VIDEO_VP8, MediaFormat.MIMETYPE_VIDEO_VP9});
        sb.append('\n');
        appendEncoders(sb, list, "audio", new String[]{"opus", "aac", "flac"},
                new String[]{MediaFormat.MIMETYPE_AUDIO_OPUS, MediaFormat.MIMETYPE_AUDIO_AAC, MediaFormat.MIMETYPE_AUDIO_FLAC});
        return sb.toString();
    }

    private static void appendEncoders(StringBuilder sb, MediaCodecList list, String kind, String[] names, String[] mimes) {
        sb.append("List of ").append(kind).append(" encoders:");
        for (int i = 0; i < names.length; i++) {
            for (MediaCodecInfo info : list.getCodecInfos()) {
                if (!info.isEncoder() || !Arrays.asList(info.getSupportedTypes()).contains(mimes[i])) { continue; }
                int start = sb.length();
                sb.append("\n    --").append(kind).append("-codec=").append(names[i]).append(" --").append(kind).append("-encoder=").append(info.getName());
                if (Build.VERSION.SDK_INT >= 29) {
                    int pad = 70 - (sb.length() - start);
                    if (pad > 0) { sb.append(String.format(Locale.ROOT, "%" + pad + "s", " ")); }
                    sb.append(" (").append(info.isSoftwareOnly() ? "sw" : info.isHardwareAccelerated() ? "hw" : "hybrid").append(')');
                    if (info.isVendor()) { sb.append(" [vendor]"); }
                    if (info.isAlias()) { sb.append(" (alias for ").append(info.getCanonicalName()).append(')'); }
                }
            }
        }
    }

    static String buildDisplaysReport() {
        StringBuilder sb = new StringBuilder("List of displays:");
        int[] ids = displayManager().getDisplayIds();
        if (ids == null || ids.length == 0) { return sb.append("\n    (none)").toString(); }
        for (int id : ids) {
            DisplayInfo d = displayManager().getDisplayInfo(id);
            sb.append("\n    --display-id=").append(id).append("    (");
            if (d == null) { sb.append("display info unavailable"); }
            else {
                sb.append(d.width).append('x').append(d.height);
                if (d.dpi > 1) { sb.append(' ').append(d.dpi).append("dpi"); }
                String[] types = {null, "internal", "external", "wifi", "overlay", "virtual"};
                if (d.type > 0 && d.type < types.length) { sb.append(", ").append(types[d.type]); }
                if (d.name != null) { sb.append(", \"").append(d.name).append('"'); }
            }
            sb.append(')');
        }
        return sb.toString();
    }

    static String buildCamerasReport(boolean includeSizes) {
        StringBuilder sb = new StringBuilder("List of cameras:");
        try {
            CameraManager cmgr = cameraManager();
            String[] ids = cmgr.getCameraIdList();
            if (ids.length == 0) { return sb.append("\n    (none)").toString(); }
            DecimalFormat df = new DecimalFormat("#.##");
            for (String id : ids) {
                CameraCharacteristics cc = cmgr.getCameraCharacteristics(id);
                int[] caps = cc.get(CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES);
                boolean ok = false;
                if (caps != null) { for (int c : caps) { if (c == CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE) { ok = true; } } }
                if (!ok) { continue; }
                Integer f = cc.get(CameraCharacteristics.LENS_FACING);
                String fname = f == null ? "unknown" : f == 0 ? "front" : f == 1 ? "back" : f == 2 ? "external" : "unknown";
                Rect active = cc.get(CameraCharacteristics.SENSOR_INFO_ACTIVE_ARRAY_SIZE);
                sb.append("\n    --camera-id=").append(id).append("    (").append(fname);
                if (active != null) { sb.append(", ").append(active.width()).append('x').append(active.height()); }
                Range<Integer>[] fps = cc.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES);
                if (fps != null) {
                    SortedSet<Integer> maxFps = new TreeSet<>();
                    for (Range<Integer> r : fps) { maxFps.add(r.getUpper()); }
                    sb.append(", fps=").append(maxFps);
                }
                if (Build.VERSION.SDK_INT >= 30) {
                    Range<Float> z = cc.get(CameraCharacteristics.CONTROL_ZOOM_RATIO_RANGE);
                    if (z != null) { sb.append(", zoom-range=[").append(df.format(z.getLower())).append(", ").append(df.format(z.getUpper())).append(']'); }
                }
                sb.append(')');
                if (includeSizes) {
                    StreamConfigurationMap map = cc.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
                    android.util.Size[] sz = map != null ? map.getOutputSizes(MediaCodec.class) : null;
                    if (sz != null) { for (android.util.Size s : sz) { sb.append("\n        - ").append(s.getWidth()).append('x').append(s.getHeight()); } }
                }
            }
        } catch (CameraAccessException e) { sb.append("\n    (access denied)"); }
        catch (ReflectiveOperationException e) { sb.append("\n    (unavailable: ").append(e.getMessage()).append(')'); }
        return sb.toString();
    }

    static String buildAppsReport() {
        PackageManager pkgMgr = FakeContext.get().getPackageManager();
        List<ApplicationInfo> apps = new ArrayList<>();
        for (ApplicationInfo i : pkgMgr.getInstalledApplications(PackageManager.GET_META_DATA)) {
            if (i.enabled && getLaunchIntent(pkgMgr, i.packageName) != null) { apps.add(i); }
        }
        Collections.sort(apps, (a, b) -> {
            int cmp = -Boolean.compare((a.flags & ApplicationInfo.FLAG_SYSTEM) != 0, (b.flags & ApplicationInfo.FLAG_SYSTEM) != 0);
            if (cmp != 0) { return cmp; }
            cmp = Objects.compare(pkgMgr.getApplicationLabel(a).toString(), pkgMgr.getApplicationLabel(b).toString(), String::compareTo);
            return cmp != 0 ? cmp : a.packageName.compareTo(b.packageName);
        });
        StringBuilder sb = new StringBuilder("List of apps:");
        for (ApplicationInfo i : apps) {
            String name = pkgMgr.getApplicationLabel(i).toString();
            sb.append("\n ").append((i.flags & ApplicationInfo.FLAG_SYSTEM) != 0 ? "* " : "- ").append(name);
            int pad = 30 - name.length();
            sb.append(pad > 0 ? String.format(Locale.ROOT, "%" + pad + "s", " ") : "\n   " + String.format(Locale.ROOT, "%30s", " "));
            sb.append(' ').append(i.packageName);
        }
        return sb.toString();
    }
}
