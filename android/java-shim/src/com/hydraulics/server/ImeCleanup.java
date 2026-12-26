// SPDX-License-Identifier: Apache-2.0
package com.hydraulics.server;

import android.system.Os;

/**
 * Minimal crash-recovery entry point invoked by the native cleanup watchdog via
 * {@code /system/bin/app_process / com.hydraulics.server.ImeCleanup <displayId> <origPolicy>}.
 * Never spawned during normal streaming or clean shutdown.
 */
public final class ImeCleanup {

    private ImeCleanup() {}

    public static void main(String... args) {
        int status = 0;
        try {
            int[] parsed = ShimLogic.parseImeCleanupArgs(args);
            if (parsed == null) {
                Log.e("ImeCleanup: invalid arguments");
                status = 1;
                return;
            }
            dropRootPrivileges();
            if (!BinderShim.windowManager().setDisplayImePolicy(parsed[0], parsed[1])) {
                Log.e("ImeCleanup: failed to restore display_ime_policy=" + parsed[1]
                        + " for display " + parsed[0]);
                status = 1;
            }
        } catch (Throwable t) {
            Log.e("ImeCleanup failed", t);
            status = 1;
        } finally {
            System.exit(status);
        }
    }

    @SuppressWarnings("deprecation")
    private static void dropRootPrivileges() {
        try {
            if (Os.getuid() == 0) {
                Os.setgid(2000);
                Os.setuid(2000);
            }
        } catch (Throwable t) {
            Log.e("ImeCleanup: failed to drop root privileges to shell (2000)", t);
            System.exit(1);
        }
    }
}
