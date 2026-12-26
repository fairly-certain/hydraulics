// SPDX-License-Identifier: Apache-2.0
package com.hydraulics.server;

import android.annotation.SuppressLint;
import android.annotation.TargetApi;
import android.app.Application;
import android.app.Instrumentation;
import android.content.AttributionSource;
import android.content.Context;
import android.content.pm.ApplicationInfo;
import android.media.AudioAttributes;
import android.media.AudioManager;
import android.media.AudioRecord;
import android.os.Build;
import android.os.Looper;
import android.os.Parcel;
import java.lang.ref.WeakReference;
import java.lang.reflect.*;

/**
 * {@code ActivityThread} and {@code AudioRecord} workarounds for hidden Android APIs
 * inside {@code app_process} across Android 11-16 (API 30-36).
 */
@SuppressLint("PrivateApi,BlockedPrivateApi,SoonBlockedPrivateApi,DiscouragedPrivateApi")
final class Workarounds {

    private static final Class<?> AT_CLASS;
    private static final Object AT;
    private static boolean applied;

    static {
        try {
            AT_CLASS = Class.forName("android.app.ActivityThread");
            Constructor<?> ctor = AT_CLASS.getDeclaredConstructor();
            ctor.setAccessible(true);
            AT = ctor.newInstance();
            setField(AT_CLASS, null, "sCurrentActivityThread", AT);
            Field sys = AT_CLASS.getDeclaredField("mSystemThread");
            sys.setAccessible(true);
            sys.setBoolean(AT, true);
        } catch (Exception e) { throw new AssertionError("Failed to initialize ActivityThread", e); }
    }

    private Workarounds() {}

    static synchronized void apply() {
        if (applied) { return; }
        applied = true;
        if (Build.VERSION.SDK_INT >= 31) {
            try {
                Class<?> ccCls = Class.forName("android.app.ConfigurationController");
                Constructor<?> ctor = ccCls.getDeclaredConstructor(Class.forName("android.app.ActivityThreadInternal"));
                ctor.setAccessible(true);
                setField(AT_CLASS, AT, "mConfigurationController", ctor.newInstance(AT));
            } catch (Throwable t) { Log.d("ConfigurationController skipped: " + t.getMessage()); }
        }
        if (!"ONYX".equalsIgnoreCase(Build.BRAND)) {
            try {
                Class<?> bdCls = Class.forName("android.app.ActivityThread$AppBindData");
                Constructor<?> ctor = bdCls.getDeclaredConstructor();
                ctor.setAccessible(true);
                Object bd = ctor.newInstance();
                ApplicationInfo info = new ApplicationInfo();
                info.packageName = FakeContext.PACKAGE_NAME;
                setField(bdCls, bd, "appInfo", info);
                setField(AT_CLASS, AT, "mBoundApplication", bd);
            } catch (Throwable t) { Log.d("AppBindData skipped: " + t.getMessage()); }
        }
        try {
            Application app = Instrumentation.newApplication(Application.class, FakeContext.get());
            setField(AT_CLASS, AT, "mInitialApplication", app);
        } catch (Throwable t) { Log.d("mInitialApplication skipped: " + t.getMessage()); }
    }

    static Context getSystemContext() {
        try { return (Context) AT_CLASS.getDeclaredMethod("getSystemContext").invoke(AT); }
        catch (Throwable t) { Log.d("getSystemContext failed: " + t.getMessage()); return null; }
    }

    @TargetApi(30)
    @SuppressLint("WrongConstant,MissingPermission")
    static AudioRecord createAudioRecord(int source, int sampleRate, int channelConfig, int channels, int channelMask, int encoding)
            throws ReflectiveOperationException {
        Constructor<AudioRecord> ctor = AudioRecord.class.getDeclaredConstructor(long.class);
        ctor.setAccessible(true);
        AudioRecord rec = ctor.newInstance(0L);
        setField(AudioRecord.class, rec, "mRecordingState", AudioRecord.RECORDSTATE_STOPPED);
        Looper l = Looper.myLooper();
        setField(AudioRecord.class, rec, "mInitializationLooper", l != null ? l : Looper.getMainLooper());
        AudioAttributes.Builder ab = new AudioAttributes.Builder();
        AudioAttributes.Builder.class.getMethod("setInternalCapturePreset", int.class).invoke(ab, source);
        AudioAttributes attrs = ab.build();
        setField(AudioRecord.class, rec, "mAudioAttributes", attrs);
        Method paramCheck = AudioRecord.class.getDeclaredMethod("audioParamCheck", int.class, int.class, int.class);
        paramCheck.setAccessible(true);
        paramCheck.invoke(rec, source, sampleRate, encoding);
        setField(AudioRecord.class, rec, "mChannelCount", channels);
        setField(AudioRecord.class, rec, "mChannelMask", channelMask);
        int bufSize = Math.max(AudioRecord.getMinBufferSize(sampleRate, channelConfig, encoding), 4096) * 8;
        Method bufCheck = AudioRecord.class.getDeclaredMethod("audioBuffSizeCheck", int.class);
        bufCheck.setAccessible(true);
        bufCheck.invoke(rec, bufSize);
        int[] rates = {sampleRate}, sessions = {AudioManager.AUDIO_SESSION_ID_GENERATE};
        int rc = nativeSetup(rec, attrs, rates, channelMask, bufSize, sessions);
        if (rc != AudioRecord.SUCCESS) { throw new IllegalStateException("AudioRecord native_setup returned " + rc); }
        setField(AudioRecord.class, rec, "mSampleRate", rates[0]);
        setField(AudioRecord.class, rec, "mSessionId", sessions[0]);
        setField(AudioRecord.class, rec, "mState", AudioRecord.STATE_INITIALIZED);
        return rec;
    }

    private static int nativeSetup(AudioRecord rec, AudioAttributes attrs, int[] rates, int mask, int bufSize, int[] sessions)
            throws ReflectiveOperationException {
        WeakReference<AudioRecord> ref = new WeakReference<>(rec);
        if (Build.VERSION.SDK_INT < 31) {
            Method m = AudioRecord.class.getDeclaredMethod("native_setup", Object.class, Object.class, int[].class,
                    int.class, int.class, int.class, int.class, int[].class, String.class, long.class);
            m.setAccessible(true);
            return (int) m.invoke(rec, ref, attrs, rates, mask, 0, rec.getAudioFormat(), bufSize, sessions, FakeContext.PACKAGE_NAME, 0L);
        }
        AttributionSource src = FakeContext.get().getAttributionSource();
        Method scoped = AttributionSource.class.getDeclaredMethod("asScopedParcelState");
        scoped.setAccessible(true);
        try (AutoCloseable state = (AutoCloseable) scoped.invoke(src)) {
            Parcel parcel = (Parcel) state.getClass().getDeclaredMethod("getParcel").invoke(state);
            if (Build.VERSION.SDK_INT < 34) {
                Method m = AudioRecord.class.getDeclaredMethod("native_setup", Object.class, Object.class, int[].class,
                        int.class, int.class, int.class, int.class, int[].class, Parcel.class, long.class, int.class);
                m.setAccessible(true);
                return (int) m.invoke(rec, ref, attrs, rates, mask, 0, rec.getAudioFormat(), bufSize, sessions, parcel, 0L, 0);
            }
            Method m = AudioRecord.class.getDeclaredMethod("native_setup", Object.class, Object.class, int[].class,
                    int.class, int.class, int.class, int.class, int[].class, Parcel.class, long.class, int.class, int.class);
            m.setAccessible(true);
            return (int) m.invoke(rec, ref, attrs, rates, mask, 0, rec.getAudioFormat(), bufSize, sessions, parcel, 0L, 0, 0);
        } catch (Exception e) {
            if (e instanceof ReflectiveOperationException) { throw (ReflectiveOperationException) e; }
            throw new IllegalStateException("AudioRecord AttributionSource failed", e);
        }
    }

    private static void setField(Class<?> cls, Object target, String name, Object val) throws ReflectiveOperationException {
        Field f = cls.getDeclaredField(name);
        f.setAccessible(true);
        f.set(target, val);
    }
}
