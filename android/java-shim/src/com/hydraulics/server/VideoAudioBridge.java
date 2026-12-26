// SPDX-License-Identifier: Apache-2.0
package com.hydraulics.server;

import android.content.*;
import android.graphics.Rect;
import android.hardware.display.VirtualDisplay;
import android.media.*;
import android.os.*;
import android.view.Surface;
import java.io.IOException;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;
import java.util.*;
import java.util.concurrent.atomic.*;

/**
 * Wires Android virtual displays and {@code AudioRecord} into Blood's native
 * {@code AMediaCodec} encoder loop and zero-copy {@code writev()} packet framing.
 */
final class VideoAudioBridge {

    private static final int SAMPLE_RATE = 48000, CHANNELS = 2, BYTES_PER_SAMPLE = 2;
    private static final int AUDIO_ENCODING = AudioFormat.ENCODING_PCM_16BIT;
    private static final int CHANNEL_CONFIG = AudioFormat.CHANNEL_IN_STEREO;
    private static final int MAX_AUDIO_READ = 1024 * CHANNELS * BYTES_PER_SAMPLE;
    private static final int DEFAULT_IFRAME_INTERVAL_SEC = 10;
    private static final long REPEAT_PREV_FRAME_US = 100_000L;
    private static final int[] MAX_SIZE_FALLBACK = { 2560, 1920, 1600, 1280, 1024, 800 };
    private static final int VD_FLAGS_NEW_BASE =
            android.hardware.display.DisplayManager.VIRTUAL_DISPLAY_FLAG_PUBLIC
                    | android.hardware.display.DisplayManager.VIRTUAL_DISPLAY_FLAG_PRESENTATION
                    | android.hardware.display.DisplayManager.VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY
                    | (1 << 6) | (1 << 7) | (1 << 8) | (1 << 9);

    private final AtomicBoolean stopped = new AtomicBoolean();
    private final AtomicBoolean resetRequested = new AtomicBoolean();
    private final AtomicBoolean clientResized = new AtomicBoolean();
    private final AtomicInteger pendingResizeW = new AtomicInteger();
    private final AtomicInteger pendingResizeH = new AtomicInteger();
    private final Object vencLock = new Object(), audioLock = new Object();
    private long activeVenc;
    private MediaCodec activeFallbackVideoCodec;
    private AudioRecord activeAudioRecord;
    private volatile BinderShim.DisplayInfo activeDisplayInfo;

    void stop() {
        stopped.set(true);
        signalStop();
        synchronized (audioLock) {
            if (activeAudioRecord != null) { try { activeAudioRecord.stop(); } catch (IllegalStateException ignored) {} }
        }
    }
    void requestReset() { resetRequested.set(true); signalStop(); }

    private void signalStop() {
        synchronized (vencLock) {
            if (activeVenc != 0) { NativeBridge.nativeVencStop(activeVenc); }
            if (activeFallbackVideoCodec != null) {
                try { activeFallbackVideoCodec.signalEndOfInputStream(); } catch (IllegalStateException ignored) {}
            }
        }
    }

    void requestResize(int width, int height) {
        if (width <= 0 || height <= 0) { return; }
        pendingResizeW.set(width);
        pendingResizeH.set(height);
        clientResized.set(true);
        requestReset();
    }

    int[] computeInitialSize(int displayId, int maxSize, String cropSpec, String newDisplaySpec) {
        if (displayId == BinderShim.DISPLAY_ID_NONE) {
            int[] p = parseNewDisplay(newDisplaySpec);
            if (p[0] > 0 && p[1] > 0) { return constrainSize(p[0], p[1], maxSize); }
            BinderShim.DisplayInfo main = BinderShim.displayManager().getDisplayInfo(0);
            return constrainSize(main != null ? main.width : 1920, main != null ? main.height : 1080, maxSize);
        }
        BinderShim.DisplayInfo info = BinderShim.displayManager().getDisplayInfo(displayId);
        if (info == null) { return null; }
        Rect crop = (cropSpec != null && !cropSpec.isEmpty()) ? parseCrop(cropSpec) : null;
        return constrainSize(crop != null ? crop.width() : info.width, crop != null ? crop.height() : info.height, maxSize);
    }

    void runVideo(int videoFd, int codecId, int displayId, int maxSize, int bitRate, float maxFps,
                  boolean sendStreamMeta, boolean sendFrameMeta, String encoderName, String codecOptions,
                  String cropSpec, String newDisplaySpec, String vdName, BinderCallbacks callbacks) throws IOException {
        Looper.prepare();
        String displayName = (vdName == null || vdName.isEmpty()) ? "scrcpy" : vdName;
        int effCodec = codecId == 0 ? NativeBridge.CODEC_ID_H264 : codecId;
        int effBitRate = bitRate > 0 ? bitRate : 8_000_000;
        boolean isNew = displayId == BinderShim.DISPLAY_ID_NONE;
        int newDpi = isNew ? parseNewDisplay(newDisplaySpec)[2] : 0;
        VirtualDisplay vd = null;
        IBinder sc = null;
        boolean sentCodecHeader = false;
        int effMaxSize = maxSize;
        int consecutiveErrors = 0;
        Looper mainLooper = Looper.getMainLooper();
        Object listener = (isNew || mainLooper == null) ? null : BinderShim.displayManager().registerDisplayListener(displayId, () -> {
            if (stopped.get()) { return; }
            BinderShim.DisplayInfo cur = BinderShim.displayManager().getDisplayInfo(displayId);
            BinderShim.DisplayInfo prev = activeDisplayInfo;
            if (cur != null && prev != null && prev.width > 0 && prev.height > 0
                    && (cur.width != prev.width || cur.height != prev.height || cur.rotation != prev.rotation)) {
                requestReset();
            }
        }, new Handler(mainLooper));
        try {
            while (!stopped.get()) {
                resetRequested.set(false);
                boolean isResized = clientResized.getAndSet(false);
                int rw = pendingResizeW.getAndSet(0), rh = pendingResizeH.getAndSet(0);
                BinderShim.DisplayInfo info = isNew ? null : BinderShim.displayManager().getDisplayInfo(displayId);
                if (info != null) { activeDisplayInfo = info; }
                int[] size = (isNew && rw > 0 && rh > 0) ? constrainSize(rw, rh, effMaxSize) : computeInitialSize(displayId, effMaxSize, cropSpec, newDisplaySpec);
                if (size == null) { throw new IOException("Display " + displayId + " not found"); }
                int w = size[0], h = size[1], dpi = newDpi > 0 ? newDpi : (info != null && info.dpi > 1 ? info.dpi : 240);

                Object[] surfaceBox = new Object[1];
                long venc = NativeBridge.nativeVencOpen(effCodec, w, h, effBitRate, maxFps,
                        DEFAULT_IFRAME_INTERVAL_SEC, REPEAT_PREV_FRAME_US, encoderName, codecOptions, surfaceBox);
                Surface surface = (venc != 0 && surfaceBox[0] instanceof Surface) ? (Surface) surfaceBox[0] : null;
                if (venc != 0 && surface == null) { NativeBridge.nativeVencClose(venc); venc = 0; }
                if (venc == 0 && !sentCodecHeader) {
                    int nextMax = chooseMaxSizeFallback(w, h);
                    if (nextMax > 0) {
                        Log.i("Retrying native encoder with -m" + nextMax + "...");
                        effMaxSize = nextMax;
                        continue;
                    }
                }
                int loopCodecId = sentCodecHeader ? 0 : effCodec;
                if (venc != 0) {
                    int rc = 0;
                    try {
                        DisplayAtt att = attachSurface(displayName, w, h, dpi, displayId, isNew, info, surface, vd, sc);
                        vd = att.vd; sc = att.sc;
                        notifyTarget(callbacks, displayId, isNew, vd, info, w, h);
                        boolean shouldRun;
                        synchronized (vencLock) {
                            shouldRun = !stopped.get() && !resetRequested.get();
                            if (shouldRun) { activeVenc = venc; }
                        }
                        if (shouldRun) {
                            rc = NativeBridge.nativeVencRunLoop(venc, videoFd, loopCodecId, sendStreamMeta, sendFrameMeta, w, h, isResized);
                            if (rc != -19) { sentCodecHeader = true; }
                        }
                    } finally {
                        synchronized (vencLock) {
                            if (activeVenc == venc) { activeVenc = 0; }
                            NativeBridge.nativeVencClose(venc);
                        }
                        surface.release();
                    }
                    if ((rc == -5 || rc == -19) && !resetRequested.get() && !stopped.get() && consecutiveErrors < 3) {
                        // -EIO from AMediaCodec_start/dequeueOutputBuffer; downsize immediately
                        // on first pre-frame failure to match SurfaceEncoder.prepareRetry().
                        consecutiveErrors++;
                        int nextMax = chooseMaxSizeFallback(w, h);
                        if (nextMax > 0) {
                            Log.i("Retrying with -m" + nextMax + "...");
                            effMaxSize = nextMax;
                        } else {
                            SystemClock.sleep(50);
                            Log.i("Retrying native encoder after transient codec error...");
                        }
                        continue;
                    }
                    if (rc != 0 && !resetRequested.get() && !stopped.get()) {
                        throw new IOException("nativeVencRunLoop failed: " + rc);
                    }
                } else {
                    Log.w("nativeVencOpen returned 0; using Java MediaCodec + direct Blood writev fallback");
                    DisplayAtt att = runFallbackVideo(videoFd, effCodec, !sentCodecHeader, displayName, w, h, dpi, displayId, isNew, info,
                            effBitRate, maxFps, sendStreamMeta, sendFrameMeta, isResized, encoderName, codecOptions, vd, sc, callbacks);
                    if (att.wroteHeader) { sentCodecHeader = true; }
                    vd = att.vd; sc = att.sc;
                }
                if (!resetRequested.get()) { break; }
            }
        } finally {
            if (listener != null) { BinderShim.displayManager().unregisterDisplayListener(listener); }
            if (vd != null) { vd.release(); }
            if (sc != null) { BinderShim.SurfaceControl.destroyDisplay(sc); }
        }
    }

    private static int chooseMaxSizeFallback(int w, int h) {
        int cur = Math.max(w, h);
        for (int candidate : MAX_SIZE_FALLBACK) {
            if (candidate < cur) { return candidate; }
        }
        return 0;
    }

    private DisplayAtt runFallbackVideo(int videoFd, int codecId, boolean writeCodecHdr, String displayName, int w, int h, int dpi,
                                        int displayId, boolean isNew, BinderShim.DisplayInfo info,
                                        int bitRate, float maxFps, boolean sendStreamMeta, boolean sendFrameMeta,
                                        boolean isResized, String encoderName, String codecOptions,
                                        VirtualDisplay prevVd, IBinder prevSc, BinderCallbacks callbacks) throws IOException {
        String mime = videoMime(codecId);
        MediaCodec codec = (encoderName != null && !encoderName.isEmpty()) ? MediaCodec.createByCodecName(encoderName) : MediaCodec.createEncoderByType(mime);
        Surface surface = null;
        boolean started = false;
        ByteBuffer[] scratch = new ByteBuffer[1];
        try {
            MediaFormat fmt = MediaFormat.createVideoFormat(mime, w, h);
            fmt.setInteger(MediaFormat.KEY_BIT_RATE, bitRate);
            fmt.setInteger(MediaFormat.KEY_FRAME_RATE, 60);
            fmt.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
            fmt.setInteger(MediaFormat.KEY_COLOR_RANGE, MediaFormat.COLOR_RANGE_LIMITED);
            fmt.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, DEFAULT_IFRAME_INTERVAL_SEC);
            fmt.setLong(MediaFormat.KEY_REPEAT_PREVIOUS_FRAME_AFTER, REPEAT_PREV_FRAME_US);
            fmt.setInteger(MediaFormat.KEY_PRIORITY, 0);
            fmt.setInteger(MediaFormat.KEY_LATENCY, 1);
            if (maxFps > 0f) { fmt.setFloat("max-fps-to-encoder", maxFps); }
            applyCodecOptions(fmt, codecOptions);
            codec.configure(fmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
            surface = codec.createInputSurface();
            DisplayAtt att = attachSurface(displayName, w, h, dpi, displayId, isNew, info, surface, prevVd, prevSc);
            notifyTarget(callbacks, displayId, isNew, att.vd, info, w, h);
            codec.start();
            started = true;
            synchronized (vencLock) {
                if (stopped.get() || resetRequested.get()) { return new DisplayAtt(att.vd, att.sc, !writeCodecHdr); }
                activeFallbackVideoCodec = codec;
            }
            if (sendStreamMeta) {
                if (writeCodecHdr) {
                    checkRc(NativeBridge.nativeWriteCodecHeader(videoFd, codecId), "nativeWriteCodecHeader(video)");
                }
                checkRc(NativeBridge.nativeWriteSessionHeader(videoFd, isResized, w, h), "nativeWriteSessionHeader");
            }
            MediaCodec.BufferInfo bi = new MediaCodec.BufferInfo();
            while (!stopped.get() && !resetRequested.get()) {
                int idx = codec.dequeueOutputBuffer(bi, 10_000L);
                if (idx < 0) { continue; }
                try {
                    ByteBuffer buf = bi.size > 0 ? codec.getOutputBuffer(idx) : null;
                    if (buf != null) {
                        boolean isCfg = (bi.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0;
                        boolean isKey = (bi.flags & MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0;
                        writeMediaBuffer(videoFd, buf, bi.offset, bi.size, bi.presentationTimeUs, isCfg, isKey, sendFrameMeta, scratch, 262144);
                    }
                    if ((bi.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) { break; }
                } finally { codec.releaseOutputBuffer(idx, false); }
            }
            return new DisplayAtt(att.vd, att.sc, true);
        } finally {
            synchronized (vencLock) {
                if (activeFallbackVideoCodec == codec) { activeFallbackVideoCodec = null; }
                if (started) { try { codec.stop(); } catch (IllegalStateException ignored) {} }
                codec.release();
            }
            if (surface != null) { surface.release(); }
        }
    }

    private static void writeMediaBuffer(int fd, ByteBuffer buf, int off, int len, long pts,
                                         boolean cfg, boolean key, boolean meta, ByteBuffer[] scratch, int minScratch) throws IOException {
        int rc;
        if (buf.isDirect()) {
            rc = NativeBridge.nativeWritePacketDirect(fd, buf, off, len, pts, cfg, key, meta);
        } else {
            if (scratch[0] == null || scratch[0].capacity() < len) {
                scratch[0] = ByteBuffer.allocateDirect(Math.max(len, minScratch));
            }
            scratch[0].clear();
            buf.position(off).limit(off + len);
            scratch[0].put(buf).flip();
            rc = NativeBridge.nativeWritePacketDirect(fd, scratch[0], 0, len, pts, cfg, key, meta);
        }
        checkRc(rc, "nativeWritePacketDirect");
    }

    private static final class DisplayAtt {
        final VirtualDisplay vd; final IBinder sc; final boolean wroteHeader;
        DisplayAtt(VirtualDisplay vd, IBinder sc) { this(vd, sc, false); }
        DisplayAtt(VirtualDisplay vd, IBinder sc, boolean wroteHeader) { this.vd = vd; this.sc = sc; this.wroteHeader = wroteHeader; }
    }

    private static DisplayAtt attachSurface(String name, int w, int h, int dpi, int displayId, boolean isNew,
                                            BinderShim.DisplayInfo info, Surface surface, VirtualDisplay prevVd, IBinder prevSc) throws IOException {
        if (prevVd != null && isNew) { prevVd.resize(w, h, dpi); prevVd.setSurface(surface); return new DisplayAtt(prevVd, null); }
        if (prevVd != null) { prevVd.release(); }
        if (prevSc != null) { BinderShim.SurfaceControl.destroyDisplay(prevSc); }
        if (isNew) {
            int flags = VD_FLAGS_NEW_BASE;
            if (Build.VERSION.SDK_INT >= 33) {
                flags |= (1 << 10) | (1 << 11) | (1 << 12) | (1 << 13);
                if (Build.VERSION.SDK_INT >= 34) { flags |= (1 << 14) | (1 << 15); }
            }
            try { return new DisplayAtt(BinderShim.displayManager().createNewVirtualDisplay(name, w, h, dpi, surface, flags), null); }
            catch (Exception e) { throw new IOException("createNewVirtualDisplay failed", e); }
        }
        try {
            return new DisplayAtt(BinderShim.displayManager().createVirtualDisplay(name, w, h, displayId, surface), null);
        } catch (Exception dmErr) {
            try {
                boolean secure = Build.VERSION.SDK_INT < 30 || (Build.VERSION.SDK_INT == 30 && !"S".equals(Build.VERSION.CODENAME));
                IBinder tok = BinderShim.SurfaceControl.createDisplay(name, secure);
                BinderShim.SurfaceControl.setDisplaySurface(tok, surface,
                        new Rect(0, 0, info != null ? info.width : w, info != null ? info.height : h),
                        new Rect(0, 0, w, h), info != null ? info.layerStack : 0);
                return new DisplayAtt(null, tok);
            } catch (Exception scErr) {
                Log.e("DisplayManager.createVirtualDisplay failed", dmErr);
                throw new IOException("SurfaceControl display fallback failed", scErr);
            }
        }
    }

    private static void notifyTarget(BinderCallbacks cb, int displayId, boolean isNew, VirtualDisplay vd,
                                     BinderShim.DisplayInfo info, int videoW, int videoH) {
        if (cb == null) { return; }
        int targetId = (vd != null && (isNew || displayId != 0)) ? vd.getDisplay().getDisplayId() : displayId;
        boolean phys = (vd == null || (!isNew && displayId == 0)) && info != null && info.width > 0 && info.height > 0;
        cb.setTargetDisplay(targetId, phys ? info.width : videoW, phys ? info.height : videoH, videoW, videoH);
    }

    void runAudio(int audioFd, int codecId, int bitRate, boolean sendStreamMeta, boolean sendFrameMeta,
                  String encoderName, String codecOptions, String audioSource) throws IOException {
        if (Build.VERSION.SDK_INT < 30) {
            Log.w("Audio disabled: requires Android 11+");
            NativeBridge.nativeWriteCodecHeader(audioFd, NativeBridge.CODEC_ID_DISABLED);
            return;
        }
        int effCodec = codecId == 0 ? NativeBridge.CODEC_ID_OPUS : codecId;
        String srcName = (audioSource == null || audioSource.isEmpty()) ? "output" : audioSource;
        AudioSession session = openAudioRecorder(srcName);
        if (session == null) {
            Log.w("Audio disabled: capture unavailable for '" + srcName + "'");
            NativeBridge.nativeWriteCodecHeader(audioFd, NativeBridge.CODEC_ID_DISABLED);
            return;
        }
        synchronized (audioLock) {
            if (stopped.get()) { session.releaseRecord(); session.unregisterPolicy(); return; }
            activeAudioRecord = session.record;
        }
        try {
            if (effCodec == NativeBridge.CODEC_ID_RAW) { runAudioRaw(audioFd, session.record, sendStreamMeta, sendFrameMeta); }
            else { runAudioEncoded(audioFd, session.record, effCodec, bitRate > 0 ? bitRate : 128_000, sendStreamMeta, sendFrameMeta, encoderName, codecOptions); }
        } finally {
            synchronized (audioLock) {
                if (activeAudioRecord == session.record) { activeAudioRecord = null; }
                session.releaseRecord();
            }
            session.unregisterPolicy();
        }
    }

    private void runAudioRaw(int audioFd, AudioRecord rec, boolean sendStreamMeta, boolean sendFrameMeta) throws IOException {
        if (sendStreamMeta) { checkRc(NativeBridge.nativeWriteCodecHeader(audioFd, NativeBridge.CODEC_ID_RAW), "nativeWriteCodecHeader(audio)"); }
        ByteBuffer direct = ByteBuffer.allocateDirect(MAX_AUDIO_READ);
        AudioTimestamp ts = new AudioTimestamp();
        long prevNano = -1L, prevPts = 0L, nextPts = 0L;
        while (!stopped.get()) {
            direct.clear();
            int n = rec.read(direct, MAX_AUDIO_READ);
            if (stopped.get()) { return; }
            if (n < 0) { throw new IOException("AudioRecord.read failed: " + n); }
            if (n == 0) { continue; }
            long pts = computeAudioPts(rec, ts, prevNano, prevPts, nextPts);
            prevNano = ts.nanoTime; prevPts = pts;
            nextPts = pts + (n * 1_000_000L) / (CHANNELS * BYTES_PER_SAMPLE * SAMPLE_RATE);
            checkRc(NativeBridge.nativeWritePacketDirect(audioFd, direct, 0, n, pts, false, false, sendFrameMeta), "nativeWritePacketDirect(audio-raw)");
        }
    }

    private void runAudioEncoded(int audioFd, AudioRecord rec, int codecId, int bitRate,
                                 boolean sendStreamMeta, boolean sendFrameMeta, String encoderName, String codecOptions) throws IOException {
        String mime = codecId == NativeBridge.CODEC_ID_AAC ? MediaFormat.MIMETYPE_AUDIO_AAC
                : codecId == NativeBridge.CODEC_ID_FLAC ? MediaFormat.MIMETYPE_AUDIO_FLAC : MediaFormat.MIMETYPE_AUDIO_OPUS;
        MediaCodec codec = (encoderName != null && !encoderName.isEmpty()) ? MediaCodec.createByCodecName(encoderName) : MediaCodec.createEncoderByType(mime);
        boolean started = false;
        ByteBuffer[] scratch = new ByteBuffer[1];
        try {
            MediaFormat fmt = MediaFormat.createAudioFormat(mime, SAMPLE_RATE, CHANNELS);
            fmt.setInteger(MediaFormat.KEY_BIT_RATE, bitRate);
            applyCodecOptions(fmt, codecOptions);
            String cname = codec.getCanonicalName();
            boolean recreatePts = "c2.android.opus.encoder".equals(cname) || "c2.android.flac.encoder".equals(cname);
            codec.configure(fmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
            codec.start();
            started = true;
            if (sendStreamMeta) { checkRc(NativeBridge.nativeWriteCodecHeader(audioFd, codecId), "nativeWriteCodecHeader(audio)"); }
            MediaCodec.BufferInfo bi = new MediaCodec.BufferInfo();
            AudioTimestamp ts = new AudioTimestamp();
            long prevNano = -1L, prevInPts = 0L, nextInPts = 0L, prevOutPts = 0L;
            while (!stopped.get()) {
                int inIdx = codec.dequeueInputBuffer(5_000L);
                if (inIdx >= 0) {
                    ByteBuffer in = codec.getInputBuffer(inIdx);
                    if (in != null) {
                        in.clear();
                        int n = rec.read(in, Math.min(MAX_AUDIO_READ, in.capacity()));
                        if (stopped.get()) { return; }
                        if (n < 0) { throw new IOException("AudioRecord.read failed: " + n); }
                        long pts = n > 0 ? computeAudioPts(rec, ts, prevNano, prevInPts, nextInPts) : 0;
                        if (n > 0) {
                            prevNano = ts.nanoTime; prevInPts = pts;
                            nextInPts = pts + (n * 1_000_000L) / (CHANNELS * BYTES_PER_SAMPLE * SAMPLE_RATE);
                        }
                        codec.queueInputBuffer(inIdx, 0, n, pts, 0);
                    }
                }
                int outIdx;
                while ((outIdx = codec.dequeueOutputBuffer(bi, 0)) >= 0) {
                    try {
                        ByteBuffer out = bi.size > 0 ? codec.getOutputBuffer(outIdx) : null;
                        if (out != null) {
                            boolean isCfg = (bi.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0;
                            long pts = bi.presentationTimeUs;
                            if (recreatePts && !isCfg) {
                                if (prevOutPts != 0) { pts = (System.nanoTime() / 1000L) - (bi.presentationTimeUs - prevOutPts); }
                                prevOutPts = bi.presentationTimeUs;
                            }
                            writeMediaBuffer(audioFd, out, bi.offset, bi.size, pts, isCfg, false, sendFrameMeta, scratch, 16384);
                        }
                    } finally { codec.releaseOutputBuffer(outIdx, false); }
                }
            }
        } finally {
            if (started) { try { codec.stop(); } catch (IllegalStateException ignored) {} }
            codec.release();
        }
    }

    private static long computeAudioPts(AudioRecord rec, AudioTimestamp ts, long prevNano, long prevPts, long nextPts) {
        long pts = (rec.getTimestamp(ts, AudioTimestamp.TIMEBASE_MONOTONIC) == AudioRecord.SUCCESS && ts.nanoTime != prevNano)
                ? (ts.nanoTime / 1000L) : (nextPts != 0 ? nextPts : (System.nanoTime() / 1000L));
        long minStep = (1_000_000L + SAMPLE_RATE - 1) / SAMPLE_RATE;
        return (prevPts != 0 && pts < prevPts + minStep) ? (prevPts + minStep) : pts;
    }

    private static void unregisterAudioPolicy(Class<?> policyClass, Object policy) {
        if (policy == null || policyClass == null) { return; }
        try {
            Method m = AudioManager.class.getDeclaredMethod("unregisterAudioPolicyAsyncStatic", policyClass);
            m.setAccessible(true); m.invoke(null, policy);
        } catch (ReflectiveOperationException e) { Log.w("Could not unregister AudioPolicy", e); }
    }

    private static final class AudioSession {
        final AudioRecord record; final Class<?> policyClass; final Object policy;
        AudioSession(AudioRecord r, Class<?> pc, Object p) { record = r; policyClass = pc; policy = p; }
        void releaseRecord() { record.release(); }
        void unregisterPolicy() { unregisterAudioPolicy(policyClass, policy); }
    }

    private static AudioSession openAudioRecorder(String sourceName) {
        if ("playback".equals(sourceName)) { return Build.VERSION.SDK_INT >= 33 ? openPlaybackAudio() : null; }
        int src = directAudioSource(sourceName);
        if (Build.VERSION.SDK_INT == 30) {
            BinderShim.activityManager().startActivity(new Intent(Intent.ACTION_MAIN).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                    .addCategory(Intent.CATEGORY_LAUNCHER).setComponent(new ComponentName(FakeContext.PACKAGE_NAME, "com.android.shell.HeapDumpActivity")), null);
        }
        try {
            AudioRecord rec;
            try {
                AudioFormat fmt = new AudioFormat.Builder().setEncoding(AUDIO_ENCODING).setSampleRate(SAMPLE_RATE).setChannelMask(CHANNEL_CONFIG).build();
                AudioRecord.Builder b = new AudioRecord.Builder().setAudioSource(src).setAudioFormat(fmt);
                if (Build.VERSION.SDK_INT >= 31) { b.setContext(FakeContext.get()); }
                int minBuf = AudioRecord.getMinBufferSize(SAMPLE_RATE, CHANNEL_CONFIG, AUDIO_ENCODING);
                if (minBuf > 0) { b.setBufferSizeInBytes(minBuf * 8); }
                rec = b.build();
            } catch (NullPointerException npe) {
                rec = Workarounds.createAudioRecord(src, SAMPLE_RATE, CHANNEL_CONFIG, CHANNELS,
                        AudioFormat.CHANNEL_IN_LEFT | AudioFormat.CHANNEL_IN_RIGHT, AUDIO_ENCODING);
            }
            if (Build.VERSION.SDK_INT == 30) { SystemClock.sleep(100); }
            rec.startRecording();
            return new AudioSession(rec, null, null);
        } catch (Throwable t) {
            Log.w("AudioRecord open failed for " + sourceName + ": " + t.getMessage());
            return null;
        } finally {
            if (Build.VERSION.SDK_INT == 30) { BinderShim.activityManager().forceStopPackage(FakeContext.PACKAGE_NAME); }
        }
    }

    private static AudioSession openPlaybackAudio() {
        try {
            Class<?> ruleCls = Class.forName("android.media.audiopolicy.AudioMixingRule");
            Class<?> rbCls = Class.forName("android.media.audiopolicy.AudioMixingRule$Builder");
            Object rb = rbCls.getConstructor().newInstance();
            rbCls.getMethod("setTargetMixRole", int.class).invoke(rb, ruleCls.getField("MIX_ROLE_PLAYERS").getInt(null));
            List<Integer> usages = new ArrayList<>(Arrays.asList(AudioAttributes.USAGE_MEDIA, AudioAttributes.USAGE_GAME,
                    AudioAttributes.USAGE_ALARM, AudioAttributes.USAGE_NOTIFICATION, AudioAttributes.USAGE_NOTIFICATION_RINGTONE,
                    AudioAttributes.USAGE_NOTIFICATION_EVENT, AudioAttributes.USAGE_ASSISTANCE_ACCESSIBILITY,
                    AudioAttributes.USAGE_ASSISTANCE_NAVIGATION_GUIDANCE, AudioAttributes.USAGE_ASSISTANCE_SONIFICATION,
                    AudioAttributes.USAGE_ASSISTANT, AudioAttributes.USAGE_UNKNOWN, AudioAttributes.USAGE_VOICE_COMMUNICATION_SIGNALLING));
            if (Build.VERSION.SDK_INT >= 34) {
                usages.add(AudioAttributes.USAGE_VOICE_COMMUNICATION);
                rbCls.getMethod("voiceCommunicationCaptureAllowed", boolean.class).invoke(rb, true);
            }
            int match = ruleCls.getField("RULE_MATCH_ATTRIBUTE_USAGE").getInt(null);
            Method addRule = rbCls.getMethod("addMixRule", int.class, Object.class);
            for (int u : usages) { addRule.invoke(rb, match, new AudioAttributes.Builder().setUsage(u).build()); }
            Object rule = rbCls.getMethod("build").invoke(rb);
            Class<?> mixCls = Class.forName("android.media.audiopolicy.AudioMix");
            Class<?> mbCls = Class.forName("android.media.audiopolicy.AudioMix$Builder");
            Object mb = mbCls.getConstructor(ruleCls).newInstance(rule);
            mbCls.getMethod("setFormat", AudioFormat.class).invoke(mb, new AudioFormat.Builder()
                    .setEncoding(AUDIO_ENCODING).setSampleRate(SAMPLE_RATE).setChannelMask(CHANNEL_CONFIG).build());
            mbCls.getMethod("setRouteFlags", int.class).invoke(mb, mixCls.getField("ROUTE_FLAG_LOOP_BACK").getInt(null));
            Object mix = mbCls.getMethod("build").invoke(mb);
            Class<?> polCls = Class.forName("android.media.audiopolicy.AudioPolicy");
            Class<?> pbCls = Class.forName("android.media.audiopolicy.AudioPolicy$Builder");
            Object pb = pbCls.getConstructor(Context.class).newInstance(FakeContext.get());
            pbCls.getMethod("addMix", mixCls).invoke(pb, mix);
            Object policy = pbCls.getMethod("build").invoke(pb);
            Method reg = AudioManager.class.getDeclaredMethod("registerAudioPolicyStatic", polCls);
            reg.setAccessible(true);
            int rc = (int) reg.invoke(null, policy);
            if (rc != 0) { throw new IllegalStateException("registerAudioPolicyStatic returned " + rc); }
            AudioRecord rec = null;
            try {
                rec = (AudioRecord) polCls.getMethod("createAudioRecordSink", mixCls).invoke(policy, mix);
                rec.startRecording();
                return new AudioSession(rec, polCls, policy);
            } catch (Throwable inner) {
                if (rec != null) { rec.release(); }
                unregisterAudioPolicy(polCls, policy);
                throw inner;
            }
        } catch (Throwable t) { Log.w("Playback audio capture unavailable: " + t.getMessage()); return null; }
    }

    private static int directAudioSource(String name) {
        switch (name) {
            case "mic": return MediaRecorder.AudioSource.MIC;
            case "mic-unprocessed": return MediaRecorder.AudioSource.UNPROCESSED;
            case "mic-camcorder": return MediaRecorder.AudioSource.CAMCORDER;
            case "mic-voice-recognition": return MediaRecorder.AudioSource.VOICE_RECOGNITION;
            case "mic-voice-communication": return MediaRecorder.AudioSource.VOICE_COMMUNICATION;
            case "voice-call": return MediaRecorder.AudioSource.VOICE_CALL;
            case "voice-call-uplink": return MediaRecorder.AudioSource.VOICE_UPLINK;
            case "voice-call-downlink": return MediaRecorder.AudioSource.VOICE_DOWNLINK;
            case "voice-performance": return MediaRecorder.AudioSource.VOICE_PERFORMANCE;
            default: return MediaRecorder.AudioSource.REMOTE_SUBMIX;
        }
    }

    private static String videoMime(int id) {
        switch (id) {
            case NativeBridge.CODEC_ID_H265: return MediaFormat.MIMETYPE_VIDEO_HEVC;
            case NativeBridge.CODEC_ID_AV1: return MediaFormat.MIMETYPE_VIDEO_AV1;
            case NativeBridge.CODEC_ID_VP8: return MediaFormat.MIMETYPE_VIDEO_VP8;
            case NativeBridge.CODEC_ID_VP9: return MediaFormat.MIMETYPE_VIDEO_VP9;
            default: return MediaFormat.MIMETYPE_VIDEO_AVC;
        }
    }

    private static int[] constrainSize(int w, int h, int maxSize) {
        int outW = w, outH = h;
        if (maxSize > 0 && Math.max(outW, outH) > maxSize) {
            if (outW >= outH) { outH = (int) ((long) outH * maxSize / outW); outW = maxSize; }
            else { outW = (int) ((long) outW * maxSize / outH); outH = maxSize; }
        }
        return new int[]{Math.max(8, outW & ~7), Math.max(8, outH & ~7)};
    }

    private static Rect parseCrop(String crop) {
        String[] p = crop.split(":");
        if (p.length != 4) { return null; }
        try {
            int w = Integer.parseInt(p[0]), h = Integer.parseInt(p[1]), x = Integer.parseInt(p[2]), y = Integer.parseInt(p[3]);
            return (w > 0 && h > 0 && x >= 0 && y >= 0) ? new Rect(x, y, x + w, y + h) : null;
        } catch (NumberFormatException e) { return null; }
    }

    private static int[] parseNewDisplay(String spec) {
        if (spec == null || spec.isEmpty()) { return new int[]{0, 0, 0}; }
        String[] p = spec.split("/");
        int w = 0, h = 0, dpi = 0;
        try {
            if (!p[0].isEmpty()) { String[] wh = p[0].split("x"); if (wh.length == 2) { w = Integer.parseInt(wh[0]); h = Integer.parseInt(wh[1]); } }
            if (p.length >= 2 && !p[1].isEmpty()) { dpi = Integer.parseInt(p[1]); }
        } catch (NumberFormatException ignored) {}
        return new int[]{w, h, dpi};
    }

    private static void applyCodecOptions(MediaFormat fmt, String raw) {
        if (raw == null || raw.isEmpty()) { return; }
        for (String entry : raw.split("(?<!\\\\),")) {
            int eq = entry.indexOf('=');
            if (eq <= 0) { continue; }
            String kt = entry.substring(0, eq), val = entry.substring(eq + 1).replace("\\,", ",").replace("\\\\", "\\");
            int col = kt.indexOf(':');
            String key = col >= 0 ? kt.substring(0, col) : kt, type = col >= 0 ? kt.substring(col + 1) : "int";
            try {
                if ("long".equals(type)) { fmt.setLong(key, Long.parseLong(val)); }
                else if ("float".equals(type)) { fmt.setFloat(key, Float.parseFloat(val)); }
                else if ("string".equals(type)) { fmt.setString(key, val); }
                else { fmt.setInteger(key, Integer.parseInt(val)); }
            } catch (NumberFormatException e) { Log.w("Ignoring invalid codec option " + entry); }
        }
    }

    private static void checkRc(int rc, String label) throws IOException {
        if (rc != 0) { throw new IOException(label + " failed with code " + rc); }
    }
}
