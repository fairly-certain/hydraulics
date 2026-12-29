// SPDX-License-Identifier: Apache-2.0
package com.hydraulics.server;

import android.annotation.SuppressLint;
import android.os.Build;
import android.os.Looper;
import android.os.SystemClock;
import android.system.Os;
import android.system.OsConstants;
import java.io.File;
import java.lang.reflect.Field;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;
import java.util.function.BooleanSupplier;

/**
 * Authenticated resident {@code app_process} daemon speaking the multiplexed {@code HYD1}
 * wire protocol over {@code localabstract:<socket>}.
 *
 * <p>Security model:
 * <ul>
 *   <li>Drops root privileges to UID 2000 (fail-closed).</li>
 *   <li>Peer UID verified via {@code SO_PEERCRED} ({@code uid == 2000 || uid == 0}) in native C.</li>
 *   <li>Per-launch 128-bit random token written atomically to a {@code 0600} state file and
 *       verified with constant-time comparison before dispatching any RPC or mirror session.</li>
 * </ul>
 */
public final class DaemonMain {

    private static final int HELLO_TIMEOUT_MS = 3000;
    private static final int ACCEPT_POLL_SLICE_MS = 5000;
    private static final long SHUTDOWN_JOIN_TIMEOUT_MS = 3000L;
    private static final long EVENT_HEARTBEAT_INTERVAL_MS = 15_000L;
    private static final int EVENT_RX_POLL_SLICE_MS = 100;
    private static final long EVENT_SENDER_JOIN_TIMEOUT_MS = 1000L;

    private final long daemonHandle;
    private final ShimLogic.DaemonArgs args;
    private final long startMonoUs;
    private final AgentRpcBridge agentRpc = new AgentRpcBridge();
    private final VideoAudioBridge.WarmEncoderPool warmEncoderPool = new VideoAudioBridge.WarmEncoderPool();
    private final Object stateLock = new Object();
    private final AtomicInteger activeClients = new AtomicInteger();
    private final AtomicLong lastIdleSinceMs = new AtomicLong();
    private final AtomicInteger clientSeq = new AtomicInteger();
    private final AtomicBoolean shutdownRequested = new AtomicBoolean();
    private final List<Thread> clientThreads = new ArrayList<>();
    private final List<Long> activeConns = new ArrayList<>();

    private DaemonMain(long daemonHandle, ShimLogic.DaemonArgs args, long startMonoUs) {
        this.daemonHandle = daemonHandle;
        this.args = args;
        this.startMonoUs = startMonoUs;
        this.lastIdleSinceMs.set(SystemClock.elapsedRealtime());
    }

    public static void main(String... args) {
        int status = 0;
        try {
            status = internalMain(args);
        } catch (Throwable t) {
            Log.e(t.getMessage() != null ? t.getMessage() : t.getClass().getName(), t);
            status = 1;
        } finally {
            System.exit(status);
        }
    }

    private static int internalMain(String[] rawArgs) {
        Thread.UncaughtExceptionHandler prev = Thread.getDefaultUncaughtExceptionHandler();
        Thread.setDefaultUncaughtExceptionHandler((t, e) -> {
            Log.e("Exception on daemon thread " + t.getName(), e);
            if (prev != null) { prev.uncaughtException(t, e); }
        });

        dropRootPrivilegesFailClosed();
        prepareMainLooper();
        Log.disableSystemStreams();

        ShimLogic.DaemonArgs cfg = ShimLogic.parseDaemonArgs(rawArgs);
        String serverPath = resolveServerPath();
        NativeBridge.loadLibrary(serverPath);

        // Amortise hidden-API ActivityThread/AppBindData setup once per resident daemon lifetime.
        Workarounds.apply();

        byte[] tokenOut = new byte[ShimLogic.HYD1_AUTH_TOKEN_LEN];
        long dh = NativeBridge.nativeDaemonOpen(cfg.socketName, cfg.statePath, cfg.jarSha256, tokenOut);
        Arrays.fill(tokenOut, (byte) 0);
        if (dh == 0L) {
            Log.e("nativeDaemonOpen failed for socket=" + cfg.socketName + " state=" + cfg.statePath);
            return 1;
        }

        long startUs = NativeBridge.nativeHyd1MonoUs();
        DaemonMain daemon = new DaemonMain(dh, cfg, startUs);
        Log.i("hydraulicsd ready (pid=" + Os.getpid() + ", socket=localabstract:" + cfg.socketName + ")");

        Thread acceptThread = new Thread(daemon::runAcceptLoop, "hyd-accept");
        acceptThread.setDaemon(true);
        acceptThread.start();
        daemon.agentRpc.startUiAutomationPrewarm();

        try {
            Looper.loop();
        } finally {
            daemon.shutdownRequested.set(true);
            daemon.warmEncoderPool.close();
            daemon.agentRpc.signalShutdown();
            NativeBridge.nativeDaemonShutdown(dh);
            boolean acceptExited;
            try {
                acceptThread.join(SHUTDOWN_JOIN_TIMEOUT_MS);
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
            }
            acceptExited = !acceptThread.isAlive();
            List<Thread> clientsSnapshot;
            synchronized (daemon.stateLock) {
                for (Long c : daemon.activeConns) {
                    NativeBridge.nativeHyd1ConnShutdown(c);
                }
                clientsSnapshot = new ArrayList<>(daemon.clientThreads);
            }
            for (Thread ct : clientsSnapshot) {
                ct.interrupt();
            }
            long joinDeadline = SystemClock.elapsedRealtime() + SHUTDOWN_JOIN_TIMEOUT_MS;
            boolean allClientsExited = true;
            for (Thread ct : clientsSnapshot) {
                long rem = joinDeadline - SystemClock.elapsedRealtime();
                if (rem > 0L) {
                    try {
                        ct.join(rem);
                    } catch (InterruptedException ignored) {
                        Thread.currentThread().interrupt();
                    }
                }
                if (ct.isAlive()) {
                    allClientsExited = false;
                }
            }
            if (!allClientsExited) {
                Log.w("hydraulicsd shutdown: one or more client threads still alive after "
                        + SHUTDOWN_JOIN_TIMEOUT_MS + "ms join");
            }
            if (acceptExited && allClientsExited) {
                NativeBridge.nativeDaemonClose(dh);
            } else {
                Log.w("hydraulicsd shutdown: skipping nativeDaemonClose (acceptExited=" + acceptExited
                        + ", allClientsExited=" + allClientsExited + ")");
            }
            daemon.agentRpc.close();
            Log.i("hydraulicsd stopped");
        }
        return 0;
    }

    private void runAcceptLoop() {
        try {
            while (!shutdownRequested.get()) {
                int pollMs;
                synchronized (stateLock) {
                    if (activeClients.get() == 0) {
                        if (agentRpc.hasActiveManagedDisplays()) {
                            lastIdleSinceMs.set(SystemClock.elapsedRealtime());
                            pollMs = Math.min(args.idleTimeoutMs, ACCEPT_POLL_SLICE_MS);
                        } else {
                            long remaining = (long) args.idleTimeoutMs - (SystemClock.elapsedRealtime() - lastIdleSinceMs.get());
                            if (remaining <= 0L) {
                                shutdownRequested.set(true);
                                Log.i("hydraulicsd idle timeout reached (" + args.idleTimeoutMs + "ms); exiting");
                                break;
                            }
                            pollMs = (int) Math.min(remaining, ACCEPT_POLL_SLICE_MS);
                        }
                    } else {
                        pollMs = Math.min(args.idleTimeoutMs, ACCEPT_POLL_SLICE_MS);
                    }
                }
                int cfd = NativeBridge.nativeDaemonAccept(daemonHandle, pollMs);
                if (cfd >= 0) {
                    int id = clientSeq.incrementAndGet();
                    Thread t = new Thread(() -> handleClient(cfd, id), "hyd-client-" + id);
                    t.setDaemon(true);
                    boolean rejectedForShutdown;
                    synchronized (stateLock) {
                        rejectedForShutdown = shutdownRequested.get();
                        if (!rejectedForShutdown) {
                            activeClients.incrementAndGet();
                            clientThreads.add(t);
                        }
                    }
                    if (rejectedForShutdown) {
                        long tempConn = NativeBridge.nativeHyd1ConnWrap(cfd);
                        if (tempConn != 0L) {
                            NativeBridge.nativeHyd1ConnShutdown(tempConn);
                            NativeBridge.nativeHyd1ConnClose(tempConn);
                        }
                        break;
                    }
                    try {
                        t.start();
                    } catch (Throwable startErr) {
                        synchronized (stateLock) {
                            clientThreads.remove(t);
                            if (activeClients.decrementAndGet() == 0) {
                                lastIdleSinceMs.set(SystemClock.elapsedRealtime());
                            }
                        }
                        long tempConn = NativeBridge.nativeHyd1ConnWrap(cfd);
                        if (tempConn != 0L) {
                            NativeBridge.nativeHyd1ConnShutdown(tempConn);
                            NativeBridge.nativeHyd1ConnClose(tempConn);
                        }
                        Log.e("Failed to start client thread hyd-client-" + id, startErr);
                    }
                    continue;
                }
                if (cfd == -OsConstants.EAGAIN) {
                    synchronized (stateLock) {
                        if (activeClients.get() == 0) {
                            if (agentRpc.hasActiveManagedDisplays()) {
                                lastIdleSinceMs.set(SystemClock.elapsedRealtime());
                            } else {
                                long remaining = (long) args.idleTimeoutMs - (SystemClock.elapsedRealtime() - lastIdleSinceMs.get());
                                if (remaining <= 0L) {
                                    shutdownRequested.set(true);
                                    Log.i("hydraulicsd idle timeout reached (" + args.idleTimeoutMs + "ms); exiting");
                                    break;
                                }
                            }
                        }
                    }
                    continue;
                }
                if (cfd == -OsConstants.ECANCELED || shutdownRequested.get()) {
                    break;
                }
                Log.w("nativeDaemonAccept error: " + cfd);
                if (shutdownRequested.get()) { break; }
            }
        } finally {
            Looper main = Looper.getMainLooper();
            if (main != null) { main.quitSafely(); }
        }
    }

    private void onClientExited() {
        synchronized (stateLock) {
            clientThreads.remove(Thread.currentThread());
            if (activeClients.decrementAndGet() == 0) {
                lastIdleSinceMs.set(SystemClock.elapsedRealtime());
            }
        }
    }

    private void handleClient(int clientFd, int clientId) {
        long conn = NativeBridge.nativeHyd1ConnWrap(clientFd);
        if (conn == 0L) {
            onClientExited();
            return;
        }
        boolean safeToCloseConn = true;
        AtomicBoolean connCancelled = new AtomicBoolean();
        try {
            boolean alreadyShuttingDown;
            synchronized (stateLock) {
                alreadyShuttingDown = shutdownRequested.get();
                if (!alreadyShuttingDown) {
                    activeConns.add(conn);
                }
            }
            if (alreadyShuttingDown) {
                return;
            }
            int[] meta = new int[4];
            byte[] buf = new byte[ShimLogic.HYD1_MAX_CTRL_LEN];
            int rc = NativeBridge.nativeHyd1ReadFrame(conn, meta, buf, HELLO_TIMEOUT_MS);
            if (rc != 0 || meta[0] != ShimLogic.HYD1_FRAME_CLIENT_HELLO) {
                NativeBridge.nativeHyd1WriteError(conn, ShimLogic.HYD1_STREAM_CTRL,
                        ShimLogic.HYD1_ERR_INVALID_CONFIG, "expected CLIENT_HELLO");
                return;
            }
            ShimLogic.ClientHello hello;
            try {
                hello = ShimLogic.parseClientHello(buf, 0, meta[3]);
            } catch (IllegalArgumentException e) {
                NativeBridge.nativeHyd1WriteError(conn, ShimLogic.HYD1_STREAM_CTRL,
                        ShimLogic.HYD1_ERR_INVALID_CONFIG, e.getMessage());
                return;
            }
            if (hello.magic != ShimLogic.HYD1_MAGIC || hello.protoVersion != ShimLogic.HYD1_PROTO_VERSION) {
                NativeBridge.nativeHyd1WriteError(conn, ShimLogic.HYD1_STREAM_CTRL,
                        ShimLogic.HYD1_ERR_UNSUP_VERSION, "unsupported HYD1 version");
                return;
            }
            boolean tokenOk = NativeBridge.nativeDaemonVerifyToken(
                    daemonHandle, hello.token, 0, hello.token.length);
            Arrays.fill(hello.token, (byte) 0);
            if (!tokenOk) {
                Log.w("hyd-client-" + clientId + " rejected: invalid auth token");
                NativeBridge.nativeHyd1WriteError(conn, ShimLogic.HYD1_STREAM_CTRL,
                        ShimLogic.HYD1_ERR_AUTH_FAILED, "authentication failed");
                return;
            }

            if ((hello.clientCaps & ShimLogic.HYD1_CAP_RPC_ONLY) != 0) {
                handleRpcClient(conn, connCancelled, meta, buf);
            } else {
                safeToCloseConn = false;
                safeToCloseConn = handleMirrorClient(conn, connCancelled, clientId, hello, meta, buf);
            }
        } catch (Throwable t) {
            Log.e("hyd-client-" + clientId + " error", t);
        } finally {
            connCancelled.set(true);
            synchronized (stateLock) {
                activeConns.remove(Long.valueOf(conn));
            }
            NativeBridge.nativeHyd1ConnShutdown(conn);
            if (safeToCloseConn) {
                NativeBridge.nativeHyd1ConnClose(conn);
            } else {
                Log.w("hyd-client-" + clientId + " skipping nativeHyd1ConnClose: worker or callback still active");
            }
            onClientExited();
        }
    }

    private void handleRpcClient(long conn, AtomicBoolean connCancelled, int[] meta, byte[] buf) {
        byte[] helloResp = ShimLogic.encodeServerHello(
                0,
                ShimLogic.HYD1_CAP_RPC_ONLY,
                0,
                0,
                0,
                0,
                Build.VERSION.SDK_INT,
                Build.MODEL,
                primaryAbi(),
                args.jarSha256);
        if (NativeBridge.nativeHyd1WriteFrame(conn, ShimLogic.HYD1_FRAME_SERVER_HELLO, 0,
                ShimLogic.HYD1_STREAM_CTRL, helloResp, 0, helloResp.length) != 0) {
            return;
        }
        while (!shutdownRequested.get()) {
            int rc = NativeBridge.nativeHyd1ReadFrame(conn, meta, buf, -1);
            if (rc != 0) {
                connCancelled.set(true);
                break;
            }
            int type = meta[0];
            int streamId = meta[2];
            int len = meta[3];
            if (type == ShimLogic.HYD1_FRAME_PING) {
                sendPong(conn, buf, len);
            } else if (type == ShimLogic.HYD1_FRAME_RPC_REQ) {
                if (!handleRpcRequest(conn, connCancelled, streamId, buf, len)) {
                    connCancelled.set(true);
                    break;
                }
            }
        }
    }

    private boolean handleMirrorClient(long conn, AtomicBoolean connCancelled, int clientId,
                                       ShimLogic.ClientHello hello, int[] meta, byte[] buf) {
        ShimLogic.TlvConfig tlv;
        try {
            tlv = ShimLogic.parseTlvConfig(buf, hello.tlvOffset, hello.tlvLen, hello.tlvCount);
        } catch (IllegalArgumentException e) {
            NativeBridge.nativeHyd1WriteError(conn, ShimLogic.HYD1_STREAM_CTRL,
                    ShimLogic.HYD1_ERR_INVALID_CONFIG, e.getMessage());
            return true;
        }

        long[] p = tlv.toIntParams();
        String[] s = tlv.toStrParams();
        boolean video = tlv.video;
        boolean audio = tlv.audio;
        boolean control = tlv.control;
        boolean isCamera = tlv.videoSource == NativeBridge.VIDEO_SOURCE_CAMERA;
        int displayId = tlv.displayId;
        boolean warmEligible = video && !isCamera && !tlv.hasNewDisplay && !tlv.flexDisplay
                && displayId >= 0 && tlv.warmEncoder;
        if (!video) {
            warmEncoderPool.evictAll("video_disabled");
        }

        VideoAudioBridge bridge = new VideoAudioBridge();
        VideoAudioBridge.VideoConfig videoCfg = new VideoAudioBridge.VideoConfig(p, s, false, false);
        int[] initSize = bridge.computeInitialSize(videoCfg);
        int displayW = initSize != null ? initSize[0] : 0;
        int displayH = initSize != null ? initSize[1] : 0;

        int serverCaps = (video ? ShimLogic.HYD1_CAP_VIDEO : 0)
                | (audio ? ShimLogic.HYD1_CAP_AUDIO : 0)
                | (control ? ShimLogic.HYD1_CAP_CONTROL : 0)
                | ShimLogic.HYD1_CAP_ABR
                | ShimLogic.HYD1_CAP_PAUSE_RESUME;
        byte[] helloResp = ShimLogic.encodeServerHello(
                0,
                serverCaps,
                video ? tlv.videoCodec : 0,
                audio ? tlv.audioCodec : 0,
                displayW,
                displayH,
                Build.VERSION.SDK_INT,
                Build.MODEL,
                primaryAbi(),
                args.jarSha256);
        if (NativeBridge.nativeHyd1WriteFrame(conn, ShimLogic.HYD1_FRAME_SERVER_HELLO, 0,
                ShimLogic.HYD1_STREAM_CTRL, helloResp, 0, helloResp.length) != 0) {
            return true;
        }

        long transportHandle = 0L;
        long ctrlCtx = 0L;
        BinderCallbacks cb = null;
        AtomicBoolean sessionDone = new AtomicBoolean();
        boolean peerDisconnected = false;
        List<Thread> workers = new ArrayList<>();
        Thread videoThread = null;
        Thread audioThread = null;
        boolean safeToClose = true;
        try {
            if (control) {
                transportHandle = NativeBridge.nativeWrapHyd1Transport(conn);
                cb = new BinderCallbacks(
                        transportHandle,
                        isCamera ? BinderShim.DISPLAY_ID_NONE : displayId,
                        !isCamera && tlv.clipboardAuto,
                        !isCamera && tlv.powerOn,
                        false,
                        displayW,
                        displayH,
                        bridge);
                cb.initMainThreadServices();
                ctrlCtx = NativeBridge.nativeHyd1CreateControlCtx(transportHandle, cb);
            }
            final BinderCallbacks cbRef = cb;

            if (video) {
                Thread vt = new Thread(() -> {
                    try {
                        bridge.runVideoHyd1(conn, videoCfg, cbRef,
                                warmEncoderPool, tlv.warmEncoder, tlv.warmEncoderTtlMs,
                                shutdownRequested::get);
                    } catch (Throwable t) {
                        Log.e("hyd-video-" + clientId + " error", t);
                        NativeBridge.nativeHyd1WriteError(conn, ShimLogic.HYD1_STREAM_VIDEO,
                                ShimLogic.HYD1_ERR_ENCODER_FAILED,
                                t.getMessage() != null ? t.getMessage() : t.getClass().getSimpleName());
                    } finally {
                        sessionDone.set(true);
                        NativeBridge.nativeHyd1ConnShutdown(conn);
                    }
                }, "hyd-video-" + clientId);
                videoThread = vt;
                workers.add(vt);
                vt.start();
            }

            if (audio) {
                Thread at = new Thread(() -> {
                    try {
                        bridge.runAudioHyd1(conn, tlv.audioCodec, tlv.audioBitRate,
                                tlv.audioEncoder, tlv.audioCodecOpts, tlv.audioSource, tlv.audioDup);
                    } catch (Throwable t) {
                        Log.e("hyd-audio-" + clientId + " error", t);
                    }
                }, "hyd-audio-" + clientId);
                audioThread = at;
                workers.add(at);
                at.start();
            }

            while (!shutdownRequested.get() && !sessionDone.get()) {
                int rc = NativeBridge.nativeHyd1ReadFrame(conn, meta, buf, -1);
                if (rc != 0) {
                    if (!shutdownRequested.get() && !sessionDone.get()) {
                        peerDisconnected = true;
                    }
                    break;
                }
                int type = meta[0];
                int streamId = meta[2];
                int len = meta[3];
                if (type == ShimLogic.HYD1_FRAME_CONTROL && ctrlCtx != 0L) {
                    int drc = NativeBridge.nativeHyd1DispatchControl(ctrlCtx, buf, 0, len);
                    if (drc < 0) {
                        Log.w("hyd-client-" + clientId + " control dispatch failed: " + drc);
                    }
                } else if (type == ShimLogic.HYD1_FRAME_STREAM_CTRL) {
                    handleStreamCtrl(bridge, buf, len);
                } else if (type == ShimLogic.HYD1_FRAME_PING) {
                    sendPong(conn, buf, len);
                } else if (type == ShimLogic.HYD1_FRAME_RPC_REQ) {
                    if (!handleRpcRequest(conn, connCancelled, streamId, buf, len)) {
                        connCancelled.set(true);
                        break;
                    }
                }
            }
        } finally {
            boolean tryWarmDetach = peerDisconnected
                    && !shutdownRequested.get()
                    && !sessionDone.get()
                    && warmEligible;
            sessionDone.set(true);
            if (cb != null) { cb.close(); }
            if (tryWarmDetach) {
                warmEncoderPool.beginPark();
                bridge.detachForWarm();
            } else {
                bridge.stop();
            }
            NativeBridge.nativeHyd1ConnShutdown(conn);
            for (Thread t : workers) { t.interrupt(); }
            long workerDeadline = SystemClock.elapsedRealtime() + SHUTDOWN_JOIN_TIMEOUT_MS;
            boolean allWorkersExited = true;
            boolean escalatedAudioStop = false;
            boolean parkFinalized = false;
            try {
                for (Thread t : workers) {
                    long rem = workerDeadline - SystemClock.elapsedRealtime();
                    if (rem > 0L) {
                        try { t.join(rem); } catch (InterruptedException ignored) { Thread.currentThread().interrupt(); }
                    }
                    if (t.isAlive()) {
                        allWorkersExited = false;
                    }
                }
                if (audioThread != null && audioThread.isAlive()) {
                    escalatedAudioStop = true;
                    Log.w("hyd-client-" + clientId + " audio worker still alive after warm/stop join; escalating stop");
                    bridge.stop();
                    audioThread.interrupt();
                    try { audioThread.join(SHUTDOWN_JOIN_TIMEOUT_MS); }
                    catch (InterruptedException ignored) { Thread.currentThread().interrupt(); }
                    allWorkersExited = true;
                    for (Thread t : workers) {
                        if (t.isAlive()) {
                            allWorkersExited = false;
                        }
                    }
                }
                if (tryWarmDetach) {
                    VideoAudioBridge.WarmSlot staged = bridge.takeAndFinalizePendingWarmSlot();
                    boolean videoExited = (videoThread == null || !videoThread.isAlive());
                    boolean audioExited = (audioThread == null || !audioThread.isAlive());
                    boolean cleanWarmExit = allWorkersExited && videoExited && audioExited
                            && !escalatedAudioStop && !shutdownRequested.get();
                    if (cleanWarmExit && staged != null) {
                        warmEncoderPool.commitPark(staged);
                    } else {
                        warmEncoderPool.abortPark(staged);
                    }
                    parkFinalized = true;
                }
            } finally {
                if (tryWarmDetach && !parkFinalized) {
                    warmEncoderPool.abortPark(bridge.takeAndFinalizePendingWarmSlot());
                } else if (!tryWarmDetach) {
                    VideoAudioBridge.WarmSlot stray = bridge.takeAndFinalizePendingWarmSlot();
                    if (stray != null) {
                        stray.closeResources();
                    }
                }
            }
            boolean callbacksDone = (cb == null) || cb.awaitCallbacks(SHUTDOWN_JOIN_TIMEOUT_MS);
            if (ctrlCtx != 0L) { NativeBridge.nativeHyd1CloseControlCtx(ctrlCtx); }
            safeToClose = allWorkersExited && (audioThread == null || !audioThread.isAlive()) && callbacksDone;
            if (safeToClose) {
                if (transportHandle != 0L) { NativeBridge.nativeCloseTransport(transportHandle); }
            } else {
                Log.w("hyd-client-" + clientId + " skipping nativeCloseTransport: workersExited="
                        + allWorkersExited + " callbacksDone=" + callbacksDone);
            }
        }
        return safeToClose;
    }

    private static void handleStreamCtrl(VideoAudioBridge bridge, byte[] buf, int len) {
        ShimLogic.StreamCtrl sc;
        try {
            sc = ShimLogic.parseStreamCtrl(buf, 0, len);
        } catch (IllegalArgumentException e) {
            Log.w("Ignoring malformed STREAM_CTRL: " + e.getMessage());
            return;
        }
        switch (sc.action) {
            case ShimLogic.HYD1_SCTRL_SET_BITRATE:
                if (sc.arg0 > 0) { bridge.setVideoBitrate(sc.arg0); }
                break;
            case ShimLogic.HYD1_SCTRL_SET_MAX_FPS:
                if (sc.arg0 >= 0) { bridge.setMaxFps(sc.arg0 / 1000.0f); }
                break;
            case ShimLogic.HYD1_SCTRL_REQUEST_KEYFRAME:
                bridge.requestKeyframe();
                break;
            case ShimLogic.HYD1_SCTRL_PAUSE_STREAM:
                bridge.setPaused(true);
                break;
            case ShimLogic.HYD1_SCTRL_RESUME_STREAM:
                bridge.setPaused(false);
                break;
            case ShimLogic.HYD1_SCTRL_SWITCH_DISPLAY:
                Log.d("STREAM_CTRL SWITCH_DISPLAY ignored in single-display session (id=" + sc.arg0 + ")");
                break;
            default:
                Log.w("Unknown STREAM_CTRL action: " + sc.action);
                break;
        }
    }

    private static void sendPong(long conn, byte[] buf, int len) {
        long clientUs = len >= 8 ? ShimLogic.getI64Be(buf, 0) : 0L;
        long serverUs = NativeBridge.nativeHyd1MonoUs();
        byte[] pong = ShimLogic.encodePong(clientUs, serverUs);
        NativeBridge.nativeHyd1WriteFrame(conn, ShimLogic.HYD1_FRAME_PONG, 0,
                ShimLogic.HYD1_STREAM_CTRL, pong, 0, pong.length);
    }

    private boolean handleRpcRequest(long conn, AtomicBoolean connCancelled, int streamId, byte[] buf, int len) {
        ShimLogic.RpcReq req;
        try {
            req = ShimLogic.parseRpcReq(buf, 0, len);
        } catch (IllegalArgumentException e) {
            byte[] err = ShimLogic.encodeRpcResp(0, ShimLogic.HYD1_ERR_INVALID_CONFIG,
                    e.getMessage().getBytes(StandardCharsets.UTF_8));
            NativeBridge.nativeHyd1WriteFrame(conn, ShimLogic.HYD1_FRAME_RPC_RESP, 0,
                    streamId, err, 0, err.length);
            return true;
        }
        switch (req.opcode) {
            case ShimLogic.HYD1_RPC_PING: {
                byte[] ok = ShimLogic.encodeRpcResp(req.opcode, 0, "ok".getBytes(StandardCharsets.UTF_8));
                NativeBridge.nativeHyd1WriteFrame(conn, ShimLogic.HYD1_FRAME_RPC_RESP, 0,
                        streamId, ok, 0, ok.length);
                return true;
            }
            case ShimLogic.HYD1_RPC_STATUS: {
                long uptimeMs = Math.max(0L, (NativeBridge.nativeHyd1MonoUs() - startMonoUs) / 1000L);
                String json = "{\"pid\":" + Os.getpid()
                        + ",\"active_clients\":" + activeClients.get()
                        + ",\"uptime_ms\":" + uptimeMs
                        + ",\"warm_encoder_active\":" + warmEncoderPool.isActive()
                        + ",\"jar_sha256\":\"" + ShimLogic.escapeJsonString(args.jarSha256) + "\"}";
                byte[] resp = ShimLogic.encodeRpcResp(req.opcode, 0, json.getBytes(StandardCharsets.UTF_8));
                NativeBridge.nativeHyd1WriteFrame(conn, ShimLogic.HYD1_FRAME_RPC_RESP, 0,
                        streamId, resp, 0, resp.length);
                return true;
            }
            case ShimLogic.HYD1_RPC_SHUTDOWN: {
                shutdownRequested.set(true);
                warmEncoderPool.close();
                agentRpc.signalShutdown();
                byte[] ok = ShimLogic.encodeRpcResp(req.opcode, 0, "ok".getBytes(StandardCharsets.UTF_8));
                NativeBridge.nativeHyd1WriteFrame(conn, ShimLogic.HYD1_FRAME_RPC_RESP, 0,
                        streamId, ok, 0, ok.length);
                NativeBridge.nativeDaemonShutdown(daemonHandle);
                return false;
            }
            case ShimLogic.HYD1_RPC_SNAPSHOT:
            case ShimLogic.HYD1_RPC_UI_TREE:
            case ShimLogic.HYD1_RPC_INPUT:
            case ShimLogic.HYD1_RPC_OPEN_URL:
            case ShimLogic.HYD1_RPC_LAUNCH_APP:
            case ShimLogic.HYD1_RPC_DEVICE_INFO:
            case ShimLogic.HYD1_RPC_WAIT:
            case ShimLogic.HYD1_RPC_SEMANTIC_ACTION:
            case ShimLogic.HYD1_RPC_BATCH:
            case ShimLogic.HYD1_RPC_LOGCAT:
            case ShimLogic.HYD1_RPC_APP_STATE:
            case ShimLogic.HYD1_RPC_DISPLAY:
            case ShimLogic.HYD1_RPC_CLIPBOARD: {
                BooleanSupplier cancelled = () -> shutdownRequested.get()
                        || connCancelled.get()
                        || NativeBridge.isHyd1PeerDisconnected(conn);
                AgentRpcBridge.RpcOutcome outcome = agentRpc.dispatch(req.opcode, req.body, cancelled);
                byte[] resp;
                if (4L + outcome.payload.length > ShimLogic.HYD1_MAX_PAYLOAD_LEN) {
                    resp = ShimLogic.encodeRpcResp(req.opcode, ShimLogic.HYD1_ERR_RPC_FAILED,
                            "rpc response exceeds HYD1_MAX_PAYLOAD_LEN".getBytes(StandardCharsets.UTF_8));
                } else {
                    resp = ShimLogic.encodeRpcResp(req.opcode, outcome.status, outcome.payload);
                }
                int wrc = NativeBridge.nativeHyd1WriteFrame(conn, ShimLogic.HYD1_FRAME_RPC_RESP, 0,
                        streamId, resp, 0, resp.length);
                if (wrc != 0) {
                    Log.w("Failed writing RPC response for opcode=" + req.opcode + " rc=" + wrc);
                    return false;
                }
                return true;
            }
            case ShimLogic.HYD1_RPC_STREAM_EVENTS:
                return handleStreamEvents(conn, connCancelled, streamId, req.body);
            default: {
                byte[] err = ShimLogic.encodeRpcResp(req.opcode, ShimLogic.HYD1_ERR_RPC_FAILED,
                        ("unknown rpc opcode " + req.opcode).getBytes(StandardCharsets.UTF_8));
                NativeBridge.nativeHyd1WriteFrame(conn, ShimLogic.HYD1_FRAME_RPC_RESP, 0,
                        streamId, err, 0, err.length);
                return true;
            }
        }
    }

    private boolean handleStreamEvents(long conn, AtomicBoolean connCancelled, int streamId, byte[] body) {
        ShimLogic.StreamEventsReq req;
        try {
            req = ShimLogic.parseStreamEventsReq(body);
        } catch (IllegalArgumentException e) {
            byte[] err = ShimLogic.encodeRpcResp(ShimLogic.HYD1_RPC_STREAM_EVENTS,
                    ShimLogic.HYD1_ERR_INVALID_CONFIG,
                    e.getMessage().getBytes(StandardCharsets.UTF_8));
            NativeBridge.nativeHyd1WriteFrame(conn, ShimLogic.HYD1_FRAME_RPC_RESP, 0,
                    streamId, err, 0, err.length);
            return true;
        }
        AgentRpcBridge.EventStreamSession session;
        try {
            session = agentRpc.openEventStream(req);
        } catch (Throwable t) {
            String msg = t.getMessage();
            String safe = (msg != null && !msg.isEmpty()) ? msg : t.getClass().getSimpleName();
            byte[] err = ShimLogic.encodeRpcResp(ShimLogic.HYD1_RPC_STREAM_EVENTS,
                    ShimLogic.HYD1_ERR_RPC_FAILED,
                    safe.getBytes(StandardCharsets.UTF_8));
            NativeBridge.nativeHyd1WriteFrame(conn, ShimLogic.HYD1_FRAME_RPC_RESP, 0,
                    streamId, err, 0, err.length);
            return true;
        }
        byte[] ackPayload = ShimLogic.formatStreamEventsAckJson(req.kinds).getBytes(StandardCharsets.UTF_8);
        byte[] ackResp = ShimLogic.encodeRpcResp(ShimLogic.HYD1_RPC_STREAM_EVENTS, 0, ackPayload);
        int ackRc = NativeBridge.nativeHyd1WriteFrame(conn, ShimLogic.HYD1_FRAME_RPC_RESP, 0,
                streamId, ackResp, 0, ackResp.length);
        if (ackRc != 0) {
            session.close();
            Log.d("Failed writing STREAM_EVENTS ack stream=" + streamId + " rc=" + ackRc);
            return false;
        }

        long senderConn = NativeBridge.nativeHyd1RetainConn(conn);
        if (senderConn == 0L) {
            session.close();
            Log.w("Failed retaining HYD1 connection for STREAM_EVENTS stream=" + streamId);
            return false;
        }
        Thread sender = new Thread(() -> {
            try {
                while (!shutdownRequested.get() && !connCancelled.get() && !session.isClosed()) {
                    ShimLogic.StreamEventItem ev = session.pollWait(EVENT_HEARTBEAT_INTERVAL_MS);
                    if (shutdownRequested.get() || connCancelled.get() || session.isClosed()) {
                        break;
                    }
                    String json = (ev != null)
                            ? ShimLogic.formatStreamEventJson(
                                    session.nextSeq(), ev.tsMs, ev.kind,
                                    ev.pkg, ev.activity, ev.summary, session.droppedCount())
                            : ShimLogic.formatStreamEventJson(
                                    session.nextSeq(), System.currentTimeMillis(), "heartbeat",
                                    "", "", "", session.droppedCount());
                    byte[] payload = json.getBytes(StandardCharsets.UTF_8);
                    int wrc = NativeBridge.nativeHyd1WriteFrame(
                            senderConn, ShimLogic.HYD1_FRAME_EVENT, 0, streamId, payload, 0, payload.length);
                    if (wrc != 0) {
                        Log.d("hyd-events-tx-" + streamId + " write failed: " + wrc);
                        session.close();
                        NativeBridge.nativeHyd1ConnShutdown(senderConn);
                        break;
                    }
                }
            } catch (Throwable t) {
                Log.w("hyd-events-tx-" + streamId + " failed", t);
                session.close();
                NativeBridge.nativeHyd1ConnShutdown(senderConn);
            } finally {
                NativeBridge.nativeHyd1ConnClose(senderConn);
            }
        }, "hyd-events-tx-" + streamId);
        sender.setDaemon(true);
        boolean senderStarted = false;
        try {
            sender.start();
            senderStarted = true;
            int[] meta = new int[4];
            byte[] rxBuf = new byte[ShimLogic.HYD1_MAX_CTRL_LEN];
            while (!shutdownRequested.get() && !connCancelled.get() && !session.isClosed()) {
                int rc = NativeBridge.nativeHyd1ReadFrame(conn, meta, rxBuf, EVENT_RX_POLL_SLICE_MS);
                if (rc == -OsConstants.EAGAIN) {
                    continue;
                }
                if (rc != 0) {
                    break;
                }
                if (meta[0] == ShimLogic.HYD1_FRAME_PING) {
                    sendPong(conn, rxBuf, meta[3]);
                }
            }
        } finally {
            if (!senderStarted) {
                NativeBridge.nativeHyd1ConnClose(senderConn);
            }
            session.close();
            NativeBridge.nativeHyd1ConnShutdown(conn);
            if (senderStarted) {
                sender.interrupt();
                if (sender.isAlive()) {
                    try {
                        sender.join(EVENT_SENDER_JOIN_TIMEOUT_MS);
                    } catch (InterruptedException ignored) {
                        Thread.currentThread().interrupt();
                    }
                }
            }
        }
        return false;
    }

    private static String resolveServerPath() {
        String cp = System.getProperty("java.class.path");
        return (cp == null || cp.isEmpty()) ? "" : cp.split(File.pathSeparator)[0];
    }

    private static String primaryAbi() {
        return (Build.SUPPORTED_ABIS != null && Build.SUPPORTED_ABIS.length > 0 && Build.SUPPORTED_ABIS[0] != null)
                ? Build.SUPPORTED_ABIS[0] : "arm64-v8a";
    }

    @SuppressLint("DiscouragedPrivateApi")
    private static void prepareMainLooper() {
        Looper.prepare();
        synchronized (Looper.class) {
            try {
                Field f = Looper.class.getDeclaredField("sMainLooper");
                f.setAccessible(true);
                f.set(null, Looper.myLooper());
            } catch (ReflectiveOperationException e) {
                throw new AssertionError("Failed to prepare main Looper", e);
            }
        }
    }

    @SuppressWarnings("deprecation")
    private static void dropRootPrivilegesFailClosed() {
        if (Os.getuid() == 0) {
            try {
                Os.setgid(2000);
                Os.setuid(2000);
            } catch (Exception e) {
                Log.e("Cannot drop root GID/UID to shell (2000)", e);
                System.exit(1);
            }
        }
        int uid = Os.getuid();
        if (uid != 2000) {
            Log.e("DaemonMain requires shell UID 2000, got " + uid);
            System.exit(1);
        }
    }
}
