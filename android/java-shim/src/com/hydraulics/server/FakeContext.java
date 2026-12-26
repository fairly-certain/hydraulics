// SPDX-License-Identifier: Apache-2.0
package com.hydraulics.server;

import android.annotation.SuppressLint;
import android.annotation.TargetApi;
import android.content.*;
import android.os.Binder;
import android.os.Process;
import java.lang.reflect.Field;

/**
 * Minimal {@code com.android.shell} context required by Android system services
 * running inside {@code app_process} across API 30-36.
 */
final class FakeContext extends ContextWrapper {

    static final String PACKAGE_NAME = "com.android.shell";
    static final int ROOT_UID = 0;
    private static volatile FakeContext instance;

    private final ContentResolver contentResolver = new ContentResolver(this) {
        @SuppressWarnings("unused")
        protected IContentProvider acquireProvider(Context c, String name) {
            return BinderShim.activityManager().getContentProviderExternal(name, new Binder());
        }
        @SuppressWarnings("unused") public boolean releaseProvider(IContentProvider icp) { return false; }
        @SuppressWarnings("unused") protected IContentProvider acquireUnstableProvider(Context c, String name) { return null; }
        @SuppressWarnings("unused") public boolean releaseUnstableProvider(IContentProvider icp) { return false; }
        @SuppressWarnings("unused") public void unstableProviderDied(IContentProvider icp) {}
    };

    private FakeContext() { super(Workarounds.getSystemContext()); }

    static FakeContext get() {
        FakeContext cur = instance;
        if (cur == null) {
            synchronized (FakeContext.class) {
                if (instance == null) { instance = new FakeContext(); }
                cur = instance;
            }
        }
        return cur;
    }

    @Override public String getPackageName() { return PACKAGE_NAME; }
    @Override public String getOpPackageName() { return PACKAGE_NAME; }
    @TargetApi(31) @Override public AttributionSource getAttributionSource() {
        return new AttributionSource.Builder(Process.SHELL_UID).setPackageName(PACKAGE_NAME).build();
    }
    @Override public int getDeviceId() { return 0; }
    @Override public Context getApplicationContext() { return this; }
    @Override public Context createPackageContext(String packageName, int flags) { return this; }
    @Override public ContentResolver getContentResolver() { return contentResolver; }

    @SuppressLint("SoonBlockedPrivateApi")
    @Override public Object getSystemService(String name) {
        Object service = super.getSystemService(name);
        if (service != null && (Context.CLIPBOARD_SERVICE.equals(name) || "semclipboard".equals(name) || Context.ACTIVITY_SERVICE.equals(name))) {
            for (Class<?> cls = service.getClass(); cls != null; cls = cls.getSuperclass()) {
                try {
                    Field f = cls.getDeclaredField("mContext");
                    f.setAccessible(true); f.set(service, this);
                    break;
                } catch (NoSuchFieldException ignored) {
                } catch (ReflectiveOperationException e) { Log.w("mContext patch failed", e); break; }
            }
        }
        return service;
    }
}
