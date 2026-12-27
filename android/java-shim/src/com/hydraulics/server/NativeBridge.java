// SPDX-License-Identifier: Apache-2.0
package com.hydraulics.server;

import android.os.Build;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import java.io.*;
import java.nio.ByteBuffer;
import java.util.Arrays;
import java.util.zip.*;

/**
 * Exact JNI contract matching {@code libhydraulics_server.so}'s {@code RegisterNatives} table.
 * All protocol framing, option parsing, socket I/O, UHID, and native encoding live in Blood.
 */
final class NativeBridge {

    static final int INT_PARAM_COUNT = 45, STR_PARAM_COUNT = 11;
    static final int P_SCID = 0, P_TUNNEL_FORWARD = 1, P_VIDEO = 2, P_AUDIO = 3, P_CONTROL = 4;
    static final int P_VIDEO_CODEC_ID = 5, P_AUDIO_CODEC_ID = 6, P_MAX_SIZE = 7, P_VIDEO_BIT_RATE = 8;
    static final int P_AUDIO_BIT_RATE = 9, P_MAX_FPS_MILLI = 10, P_DISPLAY_ID = 11, P_SEND_DEVICE_META = 12;
    static final int P_SEND_FRAME_META = 13, P_SEND_STREAM_META = 14, P_RAW_STREAM = 15;
    static final int P_CLEANUP = 16, P_POWER_OFF_ON_CLOSE = 17, P_STAY_AWAKE = 18, P_SHOW_TOUCHES = 19;
    static final int P_CLIPBOARD_AUTOSYNC = 20, P_POWER_ON = 21, P_LIST_FLAGS = 22;
    static final int P_VIDEO_SOURCE = 23, P_AUDIO_DUP = 24, P_MIN_SIZE_ALIGNMENT = 25, P_ANGLE_MILLI = 26;
    static final int P_CAPTURE_ORIENT_ORD = 27, P_CAPTURE_ORIENT_LOCKED = 28, P_CAPTURE_ORIENT_INITIAL = 29;
    static final int P_DOWNSIZE_ON_ERROR = 30, P_SCREEN_OFF_TIMEOUT = 31;
    static final int P_VD_DESTROY_CONTENT = 32, P_VD_SYSTEM_DECORATIONS = 33, P_VD_DESKTOP_MODE = 34;
    static final int P_DISPLAY_IME_POLICY = 35;
    static final int P_CAMERA_FACING = 36, P_CAMERA_FPS = 37, P_CAMERA_HIGH_SPEED = 38;
    static final int P_CAMERA_TORCH = 39, P_CAMERA_ZOOM_MILLI = 40;
    static final int P_KEEP_ACTIVE = 41, P_IGNORE_VIDEO_ENCODER_CONSTRAINTS = 42;
    static final int P_FLEX_DISPLAY = 43, P_LOG_LEVEL = 44;

    static final int VENC_STATUS_HEADER_SENT = 1, VENC_STATUS_FRAME_SENT = 2, VENC_STATUS_DETACHED = 4;

    static final int S_VIDEO_ENCODER = 0, S_AUDIO_ENCODER = 1, S_VIDEO_CODEC_OPTIONS = 2, S_AUDIO_CODEC_OPTIONS = 3;
    static final int S_CROP = 4, S_NEW_DISPLAY = 5, S_VD_NAME = 6, S_AUDIO_SOURCE = 7;
    static final int S_CAMERA_ID = 8, S_CAMERA_SIZE = 9, S_CAMERA_AR = 10;

    static final int VIDEO_SOURCE_DISPLAY = 0, VIDEO_SOURCE_CAMERA = 1;
    static final int LIST_ENCODERS = 0x01, LIST_DISPLAYS = 0x02, LIST_CAMERAS = 0x04, LIST_CAMERA_SIZES = 0x08, LIST_APPS = 0x10;

    static final int CODEC_ID_DISABLED = 0;
    static final int CODEC_ID_H264 = 0x68323634, CODEC_ID_H265 = 0x68323635, CODEC_ID_AV1 = 0x00617631;
    static final int CODEC_ID_VP8 = 0x00767038, CODEC_ID_VP9 = 0x00767039;
    static final int CODEC_ID_OPUS = 0x6f707573, CODEC_ID_AAC = 0x00616163, CODEC_ID_FLAC = 0x666c6163, CODEC_ID_RAW = 0x00726177;

    private static final String DIRECT_LIB_PATH = "/data/local/tmp/libhydraulics_server.so";
    private static final String LIB_FILE_NAME = "libhydraulics_server.so";
    private static volatile String lastLoadMessage = "";

    private NativeBridge() {}

    static String lastLoadMessage() {
        return lastLoadMessage;
    }

    static void loadLibrary(String serverPath) {
        String[] abis = (Build.SUPPORTED_ABIS != null && Build.SUPPORTED_ABIS.length > 0)
                ? Build.SUPPORTED_ABIS : new String[]{"arm64-v8a"};
        if (serverPath != null && !serverPath.isEmpty()) {
            File tmp = new File("/data/local/tmp/libhydraulics_server_" + Os.getpid() + ".so");
            boolean created = false;
            String matchedEntry = null;
            try (ZipFile zip = new ZipFile(serverPath)) {
                ZipEntry entry = null;
                for (String abi : abis) {
                    if (abi == null || abi.isEmpty()) { continue; }
                    String candidate = "lib/" + abi + "/" + LIB_FILE_NAME;
                    ZipEntry found = zip.getEntry(candidate);
                    if (found != null) {
                        matchedEntry = candidate;
                        entry = found;
                        break;
                    }
                }
                if (entry != null) {
                    if (entry.getMethod() == ZipEntry.STORED) {
                        String absJarPath = new File(serverPath).getAbsolutePath();
                        try {
                            System.load(absJarPath + "!/" + matchedEntry);
                            lastLoadMessage = "Direct zip mmap load succeeded for " + matchedEntry;
                            return;
                        } catch (UnsatisfiedLinkError directErr) {
                            lastLoadMessage = "Direct zip mmap load unavailable (" + directErr.getMessage()
                                    + "), extracted " + matchedEntry;
                            Log.d(lastLoadMessage);
                        }
                    } else {
                        lastLoadMessage = "Entry " + matchedEntry + " is compressed, extracted to temp";
                    }
                    FileDescriptor fd = Os.open(tmp.getAbsolutePath(),
                            OsConstants.O_WRONLY | OsConstants.O_CREAT | OsConstants.O_EXCL | OsConstants.O_NOFOLLOW, 0700);
                    created = true;
                    try {
                        try (InputStream in = zip.getInputStream(entry); FileOutputStream out = new FileOutputStream(fd)) {
                            byte[] buf = new byte[65536];
                            int n;
                            while ((n = in.read(buf)) != -1) { out.write(buf, 0, n); }
                            out.flush();
                            Os.fchmod(fd, 0700);
                        }
                    } finally {
                        try { Os.close(fd); } catch (ErrnoException ignored) {}
                    }
                    System.load(tmp.getAbsolutePath());
                    return;
                }
            } catch (IOException | ErrnoException e) {
                throw new UnsatisfiedLinkError("Failed to extract "
                        + (matchedEntry != null ? matchedEntry : LIB_FILE_NAME)
                        + " from " + serverPath + ": " + e.getMessage());
            } finally {
                if (created && !tmp.delete()) { Log.w("Could not unlink temp library " + tmp.getAbsolutePath()); }
            }
        }
        File direct = new File(DIRECT_LIB_PATH);
        if (direct.isFile() && direct.canRead()) {
            System.load(direct.getAbsolutePath());
            lastLoadMessage = "Loaded " + DIRECT_LIB_PATH + " directly";
            return;
        }
        throw new UnsatisfiedLinkError("Missing lib/<abi>/" + LIB_FILE_NAME + " for ABIs "
                + Arrays.toString(abis) + " in " + serverPath + " and " + DIRECT_LIB_PATH + " is unavailable");
    }

    static native int nativeParseAndValidate(String[] args, long[] outIntParams, String[] outStrParams);
    static native long nativeOpenTransport(int scid, boolean tunnelForward, boolean video, boolean audio, boolean control);
    static native int nativeSendDeviceMeta(long transportHandle, String deviceName);
    static native int nativeGetVideoFd(long transportHandle);
    static native int nativeGetAudioFd(long transportHandle);
    static native int nativeGetControlFd(long transportHandle);
    static native int nativeWriteCodecHeader(int fd, int codecId);
    static native int nativeWriteSessionHeader(int fd, boolean clientResized, int width, int height);
    static native int nativeWritePacketDirect(int fd, ByteBuffer directBuf, int offset, int len, long ptsUs, boolean isConfig, boolean isKeyFrame, boolean sendFrameMeta);
    static native long nativeVencOpen(int codecId, int width, int height, int bitRate, float maxFps, int iFrameIntervalSec, long repeatPreviousFrameAfterUs, String encoderName, String codecOptions, Object[] outSurfaceBox);
    static native int nativeVencRunLoop(long vencHandle, int videoFd, int codecId, boolean sendStreamMeta, boolean sendFrameMeta, int width, int height, boolean clientResized, int[] outStatus);
    static native void nativeVencDetach(long vencHandle);
    static native void nativeVencStop(long vencHandle);
    static native void nativeVencClose(long vencHandle);
    static native int nativeVencRunLoopHyd1(long vencHandle, long hyd1Conn, int codecId, int width, int height, boolean clientResized, int[] outStatus);
    static native int nativeVencSetBitrate(long vencHandle, int bps);
    static native int nativeVencRequestKeyframe(long vencHandle);
    static native int nativeVencSetPaused(long vencHandle, boolean paused);
    static native long nativeGlFilterOpen(Object outputSurface, int inW, int inH, int outW, int outH, float[] mat4);
    static native int nativeGlFilterGetTextureId(long glHandle);
    static native int nativeGlFilterSetTexMatrix(long glHandle, float[] texMat16);
    static native int nativeGlFilterDrawFrame(long glHandle, long timestampNs);
    static native void nativeGlFilterClose(long glHandle);
    static native int nativeRunControlLoop(long transportHandle, Object callbacks, int displayWidth, int displayHeight);
    static native int nativeSendDeviceClipboard(long transportHandle, String text);
    static native int nativeSendAckClipboard(long transportHandle, long sequence);
    static native long nativeStartCleanupWatchdog(boolean restoreStayAwake, int origStayAwake, boolean restoreShowTouches, int restoreScreenOffTimeout, boolean restorePowerOff, int restoreImeDisplayId, int restoreImePolicy, String imeClasspath);
    static native void nativeStopCleanupWatchdog(long wdHandle, boolean skipRestore, boolean skipImeRestore);
    static native void nativeShutdownTransport(long transportHandle);
    static native void nativeCloseTransport(long transportHandle);
    static native int nativeComputeAffineMatrix(int inW, int inH, int rotation, boolean flip, float angleDeg, int cropX, int cropY, int cropW, int cropH, float[] outMat4);
    static native long nativeDaemonOpen(String socketName, String statePath, String jarSha256, byte[] outToken16);
    static native int nativeDaemonAccept(long daemonHandle, int timeoutMs);
    static native boolean nativeDaemonVerifyToken(long daemonHandle, byte[] token, int offset, int len);
    static native void nativeDaemonShutdown(long daemonHandle);
    static native void nativeDaemonClose(long daemonHandle);
    static native long nativeHyd1ConnWrap(int fd);
    static native long nativeHyd1RetainConn(long connHandle);
    static native boolean nativeHyd1PeerDisconnected(long connHandle);
    static boolean isHyd1PeerDisconnected(long connHandle) {
        return connHandle == 0L || nativeHyd1PeerDisconnected(connHandle);
    }
    static native void nativeHyd1ConnShutdown(long connHandle);
    static native void nativeHyd1ConnClose(long connHandle);
    static native int nativeHyd1WriteFrame(long connHandle, int type, int flags, int streamId, byte[] payload, int offset, int len);
    static native int nativeHyd1WriteVideoPacketDirect(long connHandle, int flags, long ptsUs, long captureUs, long encodeDoneUs, ByteBuffer buf, int offset, int len);
    static native int nativeHyd1WriteAudioPacketDirect(long connHandle, int flags, long ptsUs, long captureUs, ByteBuffer buf, int offset, int len);
    static native int nativeHyd1WriteVideoReset(long connHandle, int width, int height, int flags);
    static native int nativeHyd1WriteError(long connHandle, int streamId, int code, String msg);
    static native int nativeHyd1ReadFrame(long connHandle, int[] outMeta4, byte[] outBuf, int timeoutMs);
    static native long nativeHyd1MonoUs();
    static native long nativeWrapHyd1Transport(long connHandle);
    static native long nativeHyd1CreateControlCtx(long transportHandle, Object callbacks);
    static native int nativeHyd1DispatchControl(long ctxHandle, byte[] data, int offset, int len);
    static native void nativeHyd1CloseControlCtx(long ctxHandle);
    static native byte[] nativeEncodePngRgba(byte[] rgba, int width, int height, boolean premultiplied);
}
