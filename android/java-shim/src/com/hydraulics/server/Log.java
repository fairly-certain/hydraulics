// SPDX-License-Identifier: Apache-2.0
package com.hydraulics.server;

import java.io.*;

/** Minimal logger matching upstream {@code [server] LEVEL: ...} output and logcat tag {@code "scrcpy"}. */
final class Log {
    static final int LEVEL_VERBOSE = 0, LEVEL_DEBUG = 1, LEVEL_INFO = 2, LEVEL_WARN = 3, LEVEL_ERROR = 4;

    private static final String TAG = "scrcpy", PREFIX = "[server] ";
    private static final PrintStream OUT = new PrintStream(new FileOutputStream(FileDescriptor.out));
    private static final PrintStream ERR = new PrintStream(new FileOutputStream(FileDescriptor.err));
    private static volatile int threshold = LEVEL_INFO;
    private Log() {}

    static void setLevel(int level) {
        threshold = (level >= LEVEL_VERBOSE && level <= LEVEL_ERROR) ? level : LEVEL_INFO;
    }

    static boolean isEnabled(int level) {
        return level >= threshold;
    }

    static void disableSystemStreams() {
        PrintStream sink = new PrintStream(new OutputStream() {
            @Override public void write(int b) {}
            @Override public void write(byte[] b, int off, int len) {}
        });
        System.setOut(sink);
        System.setErr(sink);
    }

    static void v(String msg) { if (isEnabled(LEVEL_VERBOSE)) { android.util.Log.v(TAG, msg); outLine("VERBOSE: " + msg); } }
    static void d(String msg) { if (isEnabled(LEVEL_DEBUG)) { android.util.Log.d(TAG, msg); outLine("DEBUG: " + msg); } }
    static void i(String msg) { if (isEnabled(LEVEL_INFO)) { android.util.Log.i(TAG, msg); outLine("INFO: " + msg); } }
    static void print(String msg) { outLine(msg); }
    static void w(String msg) { w(msg, null); }
    static void w(String msg, Throwable t) { if (isEnabled(LEVEL_WARN)) { android.util.Log.w(TAG, msg, t); errLine("WARN: " + msg, t); } }
    static void e(String msg) { e(msg, null); }
    static void e(String msg, Throwable t) { if (isEnabled(LEVEL_ERROR)) { android.util.Log.e(TAG, msg, t); errLine("ERROR: " + msg, t); } }

    private static void outLine(String s) {
        synchronized (OUT) { OUT.print(PREFIX + s + '\n'); OUT.flush(); }
    }

    private static void errLine(String s, Throwable t) {
        synchronized (ERR) {
            ERR.print(PREFIX + s + '\n');
            if (t != null) { t.printStackTrace(ERR); }
            ERR.flush();
        }
    }
}
