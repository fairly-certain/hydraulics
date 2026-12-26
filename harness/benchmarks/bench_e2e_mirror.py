#!/usr/bin/env python3
"""Repeatable E2E benchmark harness comparing scrcpy v3.3.4, scrcpy v5.2, and hydraulics.

Uses a PTY so glibc enables uniform line buffering on stdout across all binaries.
Splits startup milestones cleanly:
  - device_ready_ms:      wall time to `INFO: Device:`
  - renderer_ready_ms:    wall time to `INFO: Renderer:`
  - first_texture_ms:     wall time to `INFO: Texture [(backend)]:` or `[hydraulics] ... first_frame`
  - recording_started_ms: wall time to `INFO: Recording started`
  - cpu_total_ms:         user + sys CPU time consumed by the mirror client process
  - peak_rss_mib:         peak resident set size (ru_maxrss) of the mirror client process
  - fps_median:           median reported FPS from `INFO: <N> fps` lines
"""

from __future__ import annotations

import argparse
import errno
import os
import pty
import re
import select
import signal
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

DEVICE_RE = re.compile(r"INFO:\s+Device:|\[hydraulics\].*device_ready", re.IGNORECASE)
RENDERER_RE = re.compile(r"INFO:\s+Renderer:|\[hydraulics\].*renderer_ready", re.IGNORECASE)
TEXTURE_RE = re.compile(
    r"INFO:\s+Texture(?:\s+\([^)]+\))?:|\[hydraulics\].*first_frame",
    re.IGNORECASE,
)
RECORD_RE = re.compile(r"INFO:\s+Recording started|\[hydraulics\].*recording_started", re.IGNORECASE)
FPS_RE = re.compile(r"INFO:\s+(\d+)\s+fps\b")
ANSI_RE = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]|\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)")


def wait_for_device(serial_arg: str, timeout_s: float = 90.0) -> str:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        res = subprocess.run(["adb", "devices"], capture_output=True, text=True, timeout=10)
        if res.returncode == 0:
            for line in res.stdout.splitlines()[1:]:
                parts = line.split()
                if len(parts) >= 2 and parts[1] == "device":
                    serial = parts[0]
                    if serial_arg and serial != serial_arg:
                        continue
                    boot = subprocess.run(
                        ["adb", "-s", serial, "shell", "getprop", "sys.boot_completed"],
                        capture_output=True,
                        text=True,
                        timeout=10,
                    )
                    if boot.returncode == 0 and boot.stdout.strip() == "1":
                        return serial
        time.sleep(1.0)
    raise RuntimeError(f"No booted Android device matching {serial_arg or '<any>'} within {timeout_s}s")


def kill_pgrp(pid: int, grace_s: float = 2.0) -> tuple[int, os.struct_rusage]:
    try:
        os.killpg(pid, signal.SIGTERM)
    except ProcessLookupError:
        pass
    deadline = time.monotonic() + grace_s
    while time.monotonic() < deadline:
        done, st, ru = os.wait4(pid, os.WNOHANG)
        if done == pid:
            return st, ru
        time.sleep(0.05)
    try:
        os.killpg(pid, signal.SIGKILL)
    except ProcessLookupError:
        pass
    _, st, ru = os.wait4(pid, 0)
    return st, ru


def process_line(
    raw_line: bytes,
    now_ms: float,
    metrics: dict[str, float],
    fps_samples: list[int],
    lines: list[str],
) -> None:
    text = ANSI_RE.sub("", raw_line.decode("utf-8", errors="replace")).strip()
    if not text:
        return
    lines.append(text)
    if metrics["device_ready_ms"] < 0 and DEVICE_RE.search(text):
        metrics["device_ready_ms"] = now_ms
    if metrics["renderer_ready_ms"] < 0 and RENDERER_RE.search(text):
        metrics["renderer_ready_ms"] = now_ms
    if metrics["first_texture_ms"] < 0 and TEXTURE_RE.search(text):
        metrics["first_texture_ms"] = now_ms
    if metrics["recording_started_ms"] < 0 and RECORD_RE.search(text):
        metrics["recording_started_ms"] = now_ms
    m = FPS_RE.search(text)
    if m:
        fps_samples.append(int(m.group(1)))


def run_once(
    cmd: list[str],
    env: dict[str, str],
    timeout_s: float,
) -> dict[str, float | int | str | list[int]]:
    master_fd, slave_fd = pty.openpty()
    proc: subprocess.Popen[bytes] | None = None
    reaped = False
    status = 0
    rusage: os.struct_rusage | None = None

    metrics = {
        "device_ready_ms": -1.0,
        "renderer_ready_ms": -1.0,
        "first_texture_ms": -1.0,
        "recording_started_ms": -1.0,
    }
    fps_samples: list[int] = []
    lines: list[str] = []
    buf = b""

    t0 = time.perf_counter_ns()
    try:
        proc = subprocess.Popen(
            cmd,
            stdin=subprocess.DEVNULL,
            stdout=slave_fd,
            stderr=slave_fd,
            env=env,
            start_new_session=True,
            close_fds=True,
        )
        os.close(slave_fd)
        slave_fd = -1
        os.set_blocking(master_fd, False)

        deadline = time.monotonic() + timeout_s
        eof = False

        while not eof:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                status, rusage = kill_pgrp(proc.pid)
                reaped = True
                break
            rlist, _, _ = select.select([master_fd], [], [], min(0.05, remaining))
            if rlist:
                try:
                    chunk = os.read(master_fd, 8192)
                except BlockingIOError:
                    continue
                except OSError as exc:
                    if exc.errno == errno.EIO:
                        eof = True
                        break
                    raise
                if not chunk:
                    eof = True
                    break
                now_ms = (time.perf_counter_ns() - t0) / 1e6
                buf += chunk
                while b"\n" in buf:
                    raw_line, buf = buf.split(b"\n", 1)
                    process_line(raw_line, now_ms, metrics, fps_samples, lines)
            else:
                done, st, ru = os.wait4(proc.pid, os.WNOHANG)
                if done == proc.pid:
                    status = st
                    rusage = ru
                    reaped = True
                    # Drain any remaining buffered PTY output after child exit.
                    while True:
                        try:
                            chunk = os.read(master_fd, 8192)
                        except (BlockingIOError, OSError):
                            break
                        if not chunk:
                            break
                        now_ms = (time.perf_counter_ns() - t0) / 1e6
                        buf += chunk
                        while b"\n" in buf:
                            raw_line, buf = buf.split(b"\n", 1)
                            process_line(raw_line, now_ms, metrics, fps_samples, lines)
                    break

        if buf:
            now_ms = (time.perf_counter_ns() - t0) / 1e6
            process_line(buf, now_ms, metrics, fps_samples, lines)

        if not reaped:
            wait_deadline = max(time.monotonic() + 5.0, deadline)
            while time.monotonic() < wait_deadline:
                done, st, ru = os.wait4(proc.pid, os.WNOHANG)
                if done == proc.pid:
                    status = st
                    rusage = ru
                    reaped = True
                    break
                time.sleep(0.02)
            if not reaped:
                status, rusage = kill_pgrp(proc.pid)
                reaped = True
    finally:
        if slave_fd >= 0:
            os.close(slave_fd)
        os.close(master_fd)
        if proc is not None and not reaped:
            status, rusage = kill_pgrp(proc.pid)
            reaped = True
        if proc is not None and reaped:
            proc.returncode = os.waitstatus_to_exitcode(status)

    assert rusage is not None and proc is not None
    wall_ms = (time.perf_counter_ns() - t0) / 1e6
    cpu_ms = (rusage.ru_utime + rusage.ru_stime) * 1000.0
    return {
        "exit_code": proc.returncode,
        "wall_ms": wall_ms,
        **metrics,
        "cpu_ms": cpu_ms,
        "rss_kib": rusage.ru_maxrss,
        "fps_samples": fps_samples,
        "tail": " | ".join(lines[-4:]),
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--subject", required=True)
    ap.add_argument("--bin", required=True)
    ap.add_argument("--serial", default="")
    ap.add_argument("--warmup", type=int, default=1)
    ap.add_argument("--runs", type=int, default=3)
    ap.add_argument("--time-limit", type=int, default=3)
    ap.add_argument("--mode", choices=["windowed", "headless-record"], default="windowed")
    ap.add_argument("--extra-arg", action="append", default=[])
    ap.add_argument("--server-path", default="")
    args = ap.parse_args()

    serial = wait_for_device(args.serial)
    bin_path = Path(args.bin).resolve()
    bin_size = bin_path.stat().st_size

    env = os.environ.copy()
    if args.server_path:
        env["SCRCPY_SERVER_PATH"] = args.server_path
    host_adb = subprocess.check_output(["which", "adb"], text=True).strip()
    env["ADB"] = host_adb

    total = args.warmup + args.runs
    measured = []
    with tempfile.TemporaryDirectory(prefix="hydraulics-bench-") as tmpdir:
        for i in range(total):
            cmd = [
                str(bin_path),
                "-s",
                serial,
                "--no-audio",
                f"--time-limit={args.time_limit}",
                "--print-fps",
            ]
            if args.mode == "headless-record":
                rec = os.path.join(tmpdir, f"{args.subject}-{i}.mkv")
                cmd.extend(["--no-window", f"--record={rec}"])
            cmd.extend(args.extra_arg)

            res = run_once(cmd, env, timeout_s=args.time_limit + 20.0)
            tag = "warmup" if i < args.warmup else f"run={i - args.warmup + 1}"
            print(
                f"{tag} exit={res['exit_code']} dev_ms={res['device_ready_ms']:.1f} "
                f"ren_ms={res['renderer_ready_ms']:.1f} tex_ms={res['first_texture_ms']:.1f} "
                f"rec_ms={res['recording_started_ms']:.1f} cpu_ms={res['cpu_ms']:.1f} "
                f"rss_mib={res['rss_kib']/1024.0:.2f} fps={res['fps_samples']} tail={res['tail']}",
                file=sys.stderr,
            )
            if i >= args.warmup:
                measured.append(res)

    failed = [r for r in measured if r["exit_code"] != 0]
    if failed:
        print(f"ERROR: {len(failed)}/{len(measured)} measured runs failed for {args.subject}", file=sys.stderr)
        return 1

    print(f"subject={args.subject} mode={args.mode} runs={len(measured)}/{args.runs} bin_bytes={bin_size}")
    for key in ("device_ready_ms", "renderer_ready_ms", "first_texture_ms", "recording_started_ms"):
        vals = [float(r[key]) for r in measured if float(r[key]) >= 0]
        if vals:
            print(f"{key}_median={statistics.median(vals):.2f}")
    print(f"cpu_ms_median={statistics.median(float(r['cpu_ms']) for r in measured):.2f}")
    print(f"peak_rss_mib_median={statistics.median(float(r['rss_kib']) / 1024.0 for r in measured):.2f}")
    all_fps = [f for r in measured for f in r["fps_samples"]]
    if all_fps:
        print(f"fps_median={statistics.median(all_fps):.1f}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
