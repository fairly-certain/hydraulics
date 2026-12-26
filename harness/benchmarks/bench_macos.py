#!/usr/bin/env python3
"""Paired macOS benchmark suite for standalone hydraulics/scrcpy and cradle.

Runs directly on macOS or remotely from Linux via `--ssh mac` (streams this
script over SSH so nothing is left behind on the remote host).

Safety and privacy invariants:
  - Always passes `--no-control` on every physical USB mirror invocation
    (and refuses to exec inside the C tap if `--no-control` is missing).
  - Never prints or writes device serials, hardware IDs, private LAN/Tailscale
    IPs, or personal `/Users/...` / `/home/...` paths.
  - Uses Darwin byte units for `rusage.ru_maxrss` (`ru_maxrss / 1048576` MiB).
  - Uses `proc.terminate()` + `os.wait4` with PTY draining and timeout fallback
    to `proc.kill()` (never `os.killpg` on `start_new_session=True` children).
"""

from __future__ import annotations

import argparse
import errno
import json
import math
import os
import pty
import re
import select
import shlex
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any

_SCRIPT_FILE = globals().get("__file__", "")
_SCRIPT_PATH = Path(_SCRIPT_FILE).resolve() if _SCRIPT_FILE and _SCRIPT_FILE != "<stdin>" else Path.cwd()
HYD_DIR = _SCRIPT_PATH.parents[2] if len(_SCRIPT_PATH.parents) > 2 else _SCRIPT_PATH
HISTORY_TSV = HYD_DIR / "harness/benchmarks/macos-history.tsv"
TSV_HEADER = (
    "timestamp\twave\tsubject\tversion_or_commit\tbenchmark\tmetric\t"
    "value\tunit\tbaseline_ref\tdelta_pct\tnotes\n"
)

DEVICE_RE = re.compile(r"INFO:\s+Device:|\[hydraulics\].*device_ready", re.IGNORECASE)
RENDERER_RE = re.compile(r"INFO:\s+Renderer:|\[hydraulics\].*renderer_ready", re.IGNORECASE)
TEXTURE_RE = re.compile(
    r"INFO:\s+Texture(?:\s+\([^)]+\))?:|\[hydraulics\].*first_frame",
    re.IGNORECASE,
)
FPS_RE = re.compile(r"INFO:\s+(\d+)\s+fps\b")
TELEMETRY_RE = re.compile(r"\[hydraulics\]\s+telemetry:\s*(\{.*\})")
ANSI_RE = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]|\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)")

USER_PATH_RE = re.compile(r"/(?:Users|home)/[^/\s'\";,)]+")
PRIVATE_IP_RE = re.compile(
    r"\b(?:192\.168\.\d{1,3}\.\d{1,3}"
    r"|10\.\d{1,3}\.\d{1,3}\.\d{1,3}"
    r"|172\.(?:1[6-9]|2\d|3[01])\.\d{1,3}\.\d{1,3}"
    r"|100\.(?:6[4-9]|[7-9]\d|1[01]\d|12[0-7])\.\d{1,3}\.\d{1,3})\b"
)
# Common hardware serial/UDID shapes that must never leak into logs/TSV
UDID_RE = re.compile(r"\b[0-9A-Fa-f]{8}-[0-9A-Fa-f]{16}\b|\b[0-9A-Fa-f]{8}(?:-[0-9A-Fa-f]{4}){3}-[0-9A-Fa-f]{12}\b")

RESULT_MARKER = "__BENCH_MACOS_JSON__="

EXEC_TAP_SRC = r"""
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static unsigned long long monotonic_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (unsigned long long)ts.tv_sec * 1000000000ULL + (unsigned long long)ts.tv_nsec;
}

int main(int argc, char **argv) {
    const char *target = getenv("CRADLE_BENCH_TARGET");
    if (!target || !target[0]) {
        fprintf(stderr, "bench_macos_tap: CRADLE_BENCH_TARGET not set\n");
        return 126;
    }

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--list-sessions") == 0 ||
            strcmp(argv[i], "--focus-serial") == 0 ||
            strncmp(argv[i], "--focus-serial=", 15) == 0 ||
            strcmp(argv[i], "--version") == 0 ||
            strcmp(argv[i], "-V") == 0 ||
            strcmp(argv[i], "--help") == 0) {
            execv(target, argv);
            fprintf(stderr, "bench_macos_tap: execv failed: %s\n", strerror(errno));
            return 127;
        }
    }

    const char *refuse_launch = getenv("CRADLE_BENCH_REFUSE_LAUNCH");
    if (refuse_launch && refuse_launch[0] && strcmp(refuse_launch, "0") != 0) {
        const char *meta_path = getenv("CRADLE_BENCH_META");
        if (meta_path && meta_path[0]) {
            int mfd = open(meta_path, O_WRONLY | O_CREAT | O_APPEND, 0600);
            if (mfd >= 0) {
                char line[256];
                unsigned long long now_ns = monotonic_ns();
                int n = snprintf(line, sizeof(line), "refused pid=%ld mono_ns=%llu\n",
                                 (long)getpid(), now_ns);
                if (n > 0) {
                    size_t wlen = (size_t)n;
                    if (wlen >= sizeof(line)) {
                        wlen = sizeof(line) - 1;
                        line[wlen - 1] = '\n';
                    }
                    ssize_t ignored = write(mfd, line, wlen);
                    (void)ignored;
                }
                close(mfd);
            }
        }
        fprintf(stderr, "bench_macos_tap: refusing new mirror launch during focus benchmark\n");
        return 124;
    }

    const char *safe_args = getenv("CRADLE_BENCH_SAFE_ARGS");
    int extra_cap = 16;
    char *extra_copy = NULL;
    char **new_argv = (char **)calloc((size_t)(argc + extra_cap + 2), sizeof(char *));
    if (!new_argv) {
        return 126;
    }

    int out_i = 0;
    for (int i = 0; i < argc; i++) {
        if (safe_args && safe_args[0] && strcmp(argv[i], "--stay-awake") == 0) {
            continue;
        }
        new_argv[out_i++] = argv[i];
    }
    if (safe_args && safe_args[0]) {
        extra_copy = strdup(safe_args);
        if (extra_copy) {
            char *saveptr = NULL;
            char *tok = strtok_r(extra_copy, " \t", &saveptr);
            while (tok && out_i < argc + extra_cap) {
                new_argv[out_i++] = tok;
                tok = strtok_r(NULL, " \t", &saveptr);
            }
        }
    }
    new_argv[out_i] = NULL;

    int has_no_control = 0;
    for (int i = 1; i < out_i; i++) {
        if (strcmp(new_argv[i], "--no-control") == 0) {
            has_no_control = 1;
            break;
        }
    }
    if (!has_no_control) {
        fprintf(stderr, "bench_macos_tap: refusing physical mirror without --no-control\n");
        free(extra_copy);
        free(new_argv);
        return 125;
    }

    const char *tty_path = getenv("CRADLE_BENCH_TTY");
    if (tty_path && tty_path[0]) {
        int fd = open(tty_path, O_WRONLY | O_NOCTTY);
        if (fd >= 0) {
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            if (fd > STDERR_FILENO) {
                close(fd);
            }
        }
    }

    const char *meta_path = getenv("CRADLE_BENCH_META");
    if (meta_path && meta_path[0]) {
        int mfd = open(meta_path, O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (mfd >= 0) {
            char line[256];
            unsigned long long now_ns = monotonic_ns();
            int n = snprintf(line, sizeof(line), "exec pid=%ld mono_ns=%llu\n",
                             (long)getpid(), now_ns);
            if (n > 0) {
                size_t wlen = (size_t)n;
                if (wlen >= sizeof(line)) {
                    wlen = sizeof(line) - 1;
                    line[wlen - 1] = '\n';
                }
                ssize_t ignored = write(mfd, line, wlen);
                (void)ignored;
            }
            close(mfd);
        }
    }

    execv(target, new_argv);
    fprintf(stderr, "bench_macos_tap: execv failed: %s\n", strerror(errno));
    free(extra_copy);
    free(new_argv);
    return 127;
}
"""


def rss_bytes_divisor() -> float:
    return 1024.0 * 1024.0 if sys.platform == "darwin" else 1024.0


def sanitize_text(text: str, secrets: list[str] | None = None) -> str:
    out = text
    if secrets:
        for secret in secrets:
            if secret and len(secret) >= 4:
                out = out.replace(secret, "<SERIAL>")
    out = USER_PATH_RE.sub("~", out)
    out = PRIVATE_IP_RE.sub("<IP>", out)
    out = UDID_RE.sub("<UDID>", out)
    return out


def percentile_nearest_rank(values: list[float], pct: int) -> float:
    if not values:
        return 0.0
    ordered = sorted(values)
    idx = max(0, math.ceil((pct / 100.0) * len(ordered)) - 1)
    idx = min(idx, len(ordered) - 1)
    return ordered[idx]


def drain_pty_nonblocking(
    master_fd: int,
    t0_ns: int,
    buf: bytearray,
    on_line: Any,
) -> None:
    while True:
        try:
            chunk = os.read(master_fd, 8192)
        except BlockingIOError:
            break
        except OSError as exc:
            if exc.errno in (errno.EIO, errno.EBADF):
                break
            raise
        if not chunk:
            break
        now_ms = (time.perf_counter_ns() - t0_ns) / 1e6
        buf.extend(chunk)
        while True:
            nl = buf.find(b"\n")
            if nl < 0:
                break
            raw = bytes(buf[:nl])
            del buf[: nl + 1]
            on_line(raw, now_ms)


def wait4_reap(pid: int, flags: int) -> tuple[int, int, os.struct_rusage | None]:
    try:
        done, st, ru = os.wait4(pid, flags)
        return done, st, ru
    except ChildProcessError:
        return pid, 0, None


def terminate_and_reap(
    proc: subprocess.Popen[bytes],
    master_fd: int | None,
    t0_ns: int,
    buf: bytearray | None,
    on_line: Any,
    grace_s: float = 2.0,
) -> tuple[int, os.struct_rusage | None]:
    try:
        proc.terminate()
    except ProcessLookupError:
        pass
    deadline = time.monotonic() + grace_s
    while time.monotonic() < deadline:
        if master_fd is not None and buf is not None and on_line is not None:
            drain_pty_nonblocking(master_fd, t0_ns, buf, on_line)
        done, st, ru = wait4_reap(proc.pid, os.WNOHANG)
        if done == proc.pid:
            if master_fd is not None and buf is not None and on_line is not None:
                drain_pty_nonblocking(master_fd, t0_ns, buf, on_line)
            proc.returncode = os.waitstatus_to_exitcode(st)
            return st, ru
        time.sleep(0.05)

    try:
        proc.kill()
    except ProcessLookupError:
        pass
    if master_fd is not None and buf is not None and on_line is not None:
        drain_pty_nonblocking(master_fd, t0_ns, buf, on_line)
    _, st, ru = wait4_reap(proc.pid, 0)
    if master_fd is not None and buf is not None and on_line is not None:
        drain_pty_nonblocking(master_fd, t0_ns, buf, on_line)
    proc.returncode = os.waitstatus_to_exitcode(st)
    return st, ru


def kill_detached_pid(pid: int, grace_s: float = 2.0) -> None:
    if pid <= 1:
        return
    try:
        os.kill(pid, signal.SIGTERM)
    except (ProcessLookupError, PermissionError):
        return
    deadline = time.monotonic() + grace_s
    while time.monotonic() < deadline:
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return
        except PermissionError:
            break
        time.sleep(0.05)
    try:
        os.kill(pid, signal.SIGKILL)
    except (ProcessLookupError, PermissionError):
        pass


def parse_ps_cputime_ms(raw: str) -> float | None:
    """Parse POSIX/Darwin `ps` cputime formats: [[DD-]HH:]MM:SS[.frac]."""
    val = raw.strip()
    if not val:
        return None
    days = 0.0
    if "-" in val:
        day_s, val = val.split("-", 1)
        days = float(day_s)
    parts = val.split(":")
    try:
        if len(parts) == 2:
            hours = 0.0
            mins = float(parts[0])
            secs = float(parts[1])
        elif len(parts) == 3:
            hours = float(parts[0])
            mins = float(parts[1])
            secs = float(parts[2])
        else:
            return None
    except ValueError:
        return None
    total_s = days * 86400.0 + hours * 3600.0 + mins * 60.0 + secs
    return total_s * 1000.0


def read_pid_ps_stats(pid: int) -> tuple[float | None, float | None]:
    """Read (cpu_ms, rss_mib) via `ps -o cputime=,rss= -p <pid>` (Darwin rss is KiB)."""
    res = subprocess.run(
        ["ps", "-o", "cputime=,rss=", "-p", str(pid)],
        capture_output=True,
        text=True,
        timeout=5,
    )
    if res.returncode != 0:
        return None, None
    line = res.stdout.strip()
    if not line:
        return None, None
    parts = line.split()
    if len(parts) < 2:
        return None, None
    cpu_ms = parse_ps_cputime_ms(parts[0])
    try:
        rss_mib = int(parts[1]) / 1024.0
    except ValueError:
        rss_mib = None
    return cpu_ms, rss_mib


def discover_usb_android_serial(adb_bin: str) -> str:
    res = subprocess.run([adb_bin, "devices", "-l"], capture_output=True, text=True, timeout=10)
    if res.returncode != 0:
        raise RuntimeError(f"adb devices failed (rc={res.returncode}): {res.stderr.strip()}")
    candidates: list[str] = []
    for line in res.stdout.splitlines()[1:]:
        parts = line.split()
        if len(parts) >= 2 and parts[1] == "device":
            serial = parts[0]
            if not serial.startswith("emulator-") and ":" not in serial and "._adb" not in serial:
                candidates.append(serial)
    if not candidates:
        raise RuntimeError("No online USB Android device found on macOS")
    return candidates[0]


def discover_usb_target_name(cradle_bin: Path, cfg_path: Path, serial: str) -> str:
    env = os.environ.copy()
    env["CRADLE_CONFIG"] = str(cfg_path)
    res = subprocess.run(
        [str(cradle_bin), "list", "--json"],
        env=env,
        capture_output=True,
        text=True,
        timeout=15,
    )
    if res.returncode != 0:
        raise RuntimeError(f"cradle list failed (rc={res.returncode}): {sanitize_text(res.stderr.strip(), [serial])}")
    data = json.loads(res.stdout)
    for t in data.get("targets", []):
        if (
            t.get("platform") == "android"
            and t.get("transport") == "usb"
            and t.get("state") == "ready"
            and t.get("peer", "") == ""
            and t.get("serial") == serial
        ):
            return str(t["name"])
    raise RuntimeError("Matching USB Android target not found in cradle list --json")


def run_mirror_once(
    cmd: list[str],
    env: dict[str, str],
    timeout_s: float,
    secrets: list[str],
) -> dict[str, Any]:
    if "--no-control" not in cmd:
        raise ValueError("Refusing to run mirror benchmark without --no-control")

    master_fd, slave_fd = pty.openpty()
    proc: subprocess.Popen[bytes] | None = None
    reaped = False
    status = 0
    rusage: os.struct_rusage | None = None

    metrics: dict[str, float] = {
        "device_ready_ms": -1.0,
        "renderer_ready_ms": -1.0,
        "first_texture_ms": -1.0,
    }
    fps_samples: list[int] = []
    telemetry: dict[str, Any] | None = None
    lines: list[str] = []
    buf = bytearray()

    def on_line(raw_line: bytes, now_ms: float) -> None:
        nonlocal telemetry
        text = ANSI_RE.sub("", raw_line.decode("utf-8", errors="replace")).strip()
        if not text:
            return
        safe_text = sanitize_text(text, secrets)
        lines.append(safe_text)
        if metrics["device_ready_ms"] < 0 and DEVICE_RE.search(text):
            metrics["device_ready_ms"] = now_ms
        if metrics["renderer_ready_ms"] < 0 and RENDERER_RE.search(text):
            metrics["renderer_ready_ms"] = now_ms
        if metrics["first_texture_ms"] < 0 and TEXTURE_RE.search(text):
            metrics["first_texture_ms"] = now_ms
        m_fps = FPS_RE.search(text)
        if m_fps:
            fps_samples.append(int(m_fps.group(1)))
        m_tel = TELEMETRY_RE.search(text)
        if m_tel:
            try:
                telemetry = json.loads(m_tel.group(1))
            except json.JSONDecodeError:
                pass

    t0_ns = time.perf_counter_ns()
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
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                status, rusage = terminate_and_reap(proc, master_fd, t0_ns, buf, on_line)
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
                        break
                    raise
                if not chunk:
                    break
                now_ms = (time.perf_counter_ns() - t0_ns) / 1e6
                buf.extend(chunk)
                while True:
                    nl = buf.find(b"\n")
                    if nl < 0:
                        break
                    raw = bytes(buf[:nl])
                    del buf[: nl + 1]
                    on_line(raw, now_ms)
            else:
                done, st, ru = wait4_reap(proc.pid, os.WNOHANG)
                if done == proc.pid:
                    status = st
                    rusage = ru
                    reaped = True
                    drain_pty_nonblocking(master_fd, t0_ns, buf, on_line)
                    break

        drain_pty_nonblocking(master_fd, t0_ns, buf, on_line)
        if buf:
            now_ms = (time.perf_counter_ns() - t0_ns) / 1e6
            on_line(bytes(buf), now_ms)
            buf.clear()

        if not reaped:
            wait_deadline = min(deadline, time.monotonic() + 5.0)
            while time.monotonic() < wait_deadline:
                drain_pty_nonblocking(master_fd, t0_ns, buf, on_line)
                done, st, ru = wait4_reap(proc.pid, os.WNOHANG)
                if done == proc.pid:
                    status = st
                    rusage = ru
                    reaped = True
                    break
                time.sleep(0.02)
            if not reaped:
                status, rusage = terminate_and_reap(proc, master_fd, t0_ns, buf, on_line)
                reaped = True
            proc.returncode = os.waitstatus_to_exitcode(status)
        else:
            proc.returncode = os.waitstatus_to_exitcode(status)
    finally:
        if slave_fd >= 0:
            os.close(slave_fd)
        if proc is not None and not reaped:
            status, rusage = terminate_and_reap(proc, master_fd, t0_ns, buf, on_line)
            reaped = True
        os.close(master_fd)

    assert proc is not None
    wall_ms = (time.perf_counter_ns() - t0_ns) / 1e6
    cpu_ms = ((rusage.ru_utime + rusage.ru_stime) * 1000.0) if rusage is not None else -1.0
    rss_mib = (rusage.ru_maxrss / rss_bytes_divisor()) if rusage is not None else -1.0
    return {
        "exit_code": proc.returncode,
        "wall_ms": wall_ms,
        **metrics,
        "cpu_ms": cpu_ms,
        "peak_rss_mib": rss_mib,
        "fps_samples": fps_samples,
        "telemetry": telemetry,
        "tail": " | ".join(lines[-4:]),
    }


def build_standalone_cmd(
    bin_path: Path,
    serial: str,
    time_limit: int,
    server_path: Path | None,
    use_telemetry: bool,
) -> list[str]:
    cmd = [
        str(bin_path),
        "-s",
        serial,
        "--no-control",
        "--no-audio",
        "--max-size=1280",
        f"--time-limit={time_limit}",
    ]
    if server_path is not None:
        cmd.append(f"--server-path={server_path}")
    if use_telemetry:
        cmd.append("--telemetry")
    else:
        cmd.append("--print-fps")
    return cmd


def resolve_scrcpy_server_path(raw: str) -> Path:
    if raw:
        p = Path(raw).expanduser()
        if not p.is_file():
            raise RuntimeError(f"scrcpy-server not found: {sanitize_text(str(p))}")
        return p.resolve()
    candidates = [
        Path("~/.local/share/hydraulics/scrcpy-server").expanduser(),
        Path("~/.local/share/scrcpy/scrcpy-server").expanduser(),
        HYD_DIR / "upstream/prebuilt/scrcpy-server-v5.2",
        Path("/opt/homebrew/share/scrcpy/scrcpy-server"),
        Path("/usr/local/share/scrcpy/scrcpy-server"),
        Path("/usr/share/scrcpy/scrcpy-server"),
    ]
    for cand in candidates:
        if cand.is_file():
            return cand.resolve()
    raise RuntimeError("scrcpy-server not found; pass --scrcpy-server=<path>")


def resolve_native_server_path(raw: str) -> Path:
    p = Path(raw).expanduser()
    if not p.is_file():
        raise RuntimeError(f"native server JAR not found: {sanitize_text(str(p))}")
    return p.resolve()


def build_standalone_env(
    base_env: dict[str, str],
    adb_bin: str,
    resolved_server: Path | None,
) -> dict[str, str]:
    env = dict(base_env)
    env["ADB"] = adb_bin
    env.pop("HYDRAULICS_SKIP_PUSH", None)
    if resolved_server is not None:
        env["SCRCPY_SERVER_PATH"] = str(resolved_server)
    else:
        env.pop("SCRCPY_SERVER_PATH", None)
    return env


def bench_standalone_subject(
    subject: str,
    bin_path: Path,
    serial: str,
    adb_bin: str,
    warmup: int,
    runs: int,
    time_limit: int,
    server_path: Path | None,
    use_telemetry: bool,
) -> dict[str, Any]:
    resolved_bin = bin_path.resolve()
    bin_size = resolved_bin.stat().st_size
    resolved_server: Path | None = None
    server_name: str | None = None
    server_size_bytes: int | None = None
    if server_path is not None:
        resolved_server = server_path.expanduser().resolve()
        if not resolved_server.is_file():
            raise RuntimeError(
                f"requested server JAR not found for {subject}: {sanitize_text(str(resolved_server))}"
            )
        server_name = resolved_server.name
        server_size_bytes = resolved_server.stat().st_size
    env = build_standalone_env(os.environ, adb_bin, resolved_server)

    measured: list[dict[str, Any]] = []
    for i in range(warmup + runs):
        cmd = build_standalone_cmd(
            bin_path=resolved_bin,
            serial=serial,
            time_limit=time_limit,
            server_path=resolved_server,
            use_telemetry=use_telemetry,
        )
        res = run_mirror_once(cmd, env, timeout_s=time_limit + 20.0, secrets=[serial])
        tag = "warmup" if i < warmup else f"run {i - warmup + 1}/{runs}"
        print(
            f"[{subject}] {tag}: rc={res['exit_code']} "
            f"dev={res['device_ready_ms']:.2f}ms ren={res['renderer_ready_ms']:.2f}ms "
            f"tex={res['first_texture_ms']:.2f}ms cpu={res['cpu_ms']:.2f}ms "
            f"rss={res['peak_rss_mib']:.2f}MiB",
            file=sys.stderr,
        )
        if i >= warmup:
            measured.append(res)
        time.sleep(0.35)

    failed = [r for r in measured if r["exit_code"] != 0]
    if failed:
        raise RuntimeError(f"{len(failed)}/{len(measured)} runs failed for {subject}: {failed[0]['tail']}")

    out: dict[str, Any] = {
        "subject": subject,
        "binary_size_bytes": bin_size,
        "runs": len(measured),
        "metrics": {},
    }
    if server_name is not None and server_size_bytes is not None:
        out["server_name"] = server_name
        out["server_size_bytes"] = server_size_bytes
    m = out["metrics"]
    m["binary_size_bytes"] = float(bin_size)
    for key in ("device_ready_ms", "renderer_ready_ms", "first_texture_ms", "cpu_ms", "peak_rss_mib"):
        vals = [float(r[key]) for r in measured if float(r[key]) >= 0]
        if vals:
            m[key] = statistics.median(vals)

    all_fps = [f for r in measured for f in r["fps_samples"]]
    if all_fps:
        out["fps_median"] = statistics.median(all_fps)

    tels = [r["telemetry"] for r in measured if isinstance(r.get("telemetry"), dict)]
    if tels:
        out["backend"] = str(tels[-1].get("backend", ""))
        tel_map = [
            ("host_decode_p50_us", "decode_p50_us"),
            ("host_present_p50_us", "present_p50_us"),
            ("host_total_p50_us", "total_p50_us"),
            ("host_total_p95_us", "total_p95_us"),
            ("steady_allocs", "steady_allocs"),
            ("dropped", "dropped"),
        ]
        for out_key, json_key in tel_map:
            vals = [float(t[json_key]) for t in tels if json_key in t]
            if vals:
                m[out_key] = statistics.median(vals)
        frame_vals = [float(t["frames"]) for t in tels if "frames" in t]
        if frame_vals:
            out["frames_median"] = statistics.median(frame_vals)
    return out


def compile_exec_tap(tmp_dir: Path) -> Path:
    src = tmp_dir / "bench_macos_tap.c"
    out = tmp_dir / "bench_macos_tap"
    src.write_text(EXEC_TAP_SRC)
    res = subprocess.run(
        ["cc", "-O2", "-Wall", "-Wextra", str(src), "-o", str(out)],
        capture_output=True,
        text=True,
    )
    if res.returncode != 0:
        raise RuntimeError(f"Failed compiling macOS exec tap: {res.stderr.strip()}")
    return out


def write_clean_cradle_config(tmp_dir: Path, name: str, use_hydraulics_key: bool) -> Path:
    key = "hydraulics_args" if use_hydraulics_key else "scrcpy_args"
    cfg = tmp_dir / name
    cfg.write_text(
        "peers = []\n"
        "wireless = []\n"
        "peer_timeout_ms = 3000\n"
        "default_ports = [3000, 8081]\n"
        f'{key} = ["--no-control", "--no-audio", "--max-size=1280"]\n'
        "enable_sw = false\n"
        "enable_ios_pilot = false\n"
    )
    return cfg


def parse_tap_events(meta_path: Path) -> list[dict[str, Any]]:
    out: list[dict[str, Any]] = []
    if not meta_path.exists():
        return out
    for line in meta_path.read_text().splitlines():
        parts = line.split()
        if not parts or parts[0] not in ("exec", "refused"):
            continue
        rec: dict[str, Any] = {"kind": parts[0]}
        for tok in parts[1:]:
            if "=" in tok:
                k, v = tok.split("=", 1)
                if k in ("pid", "mono_ns"):
                    try:
                        rec[k] = int(v)
                    except ValueError:
                        pass
        if "pid" in rec:
            out.append(rec)
    return out


def parse_tap_meta(meta_path: Path) -> list[dict[str, int]]:
    return [
        {k: int(v) for k, v in rec.items() if k in ("pid", "mono_ns")}
        for rec in parse_tap_events(meta_path)
        if rec.get("kind") == "exec"
    ]


def check_cradle_mirror_response(stdout: str, tap_pids: set[int]) -> None:
    stripped = stdout.strip()
    if not stripped:
        return
    try:
        j = json.loads(stripped)
    except json.JSONDecodeError:
        return
    if not isinstance(j, dict):
        return
    msg = str(j.get("message", ""))
    msg_lower = msg.lower()
    if "already running" in msg_lower or "focused existing" in msg_lower:
        raise RuntimeError(
            "refusing to benchmark against pre-existing live mirror session"
            + (" (no tap exec occurred)" if not tap_pids else "")
        )


def evaluate_focus_sample(
    returncode: int,
    stdout: str,
    new_tap_events: list[dict[str, Any]],
) -> tuple[bool, str]:
    if new_tap_events:
        kinds = ",".join(str(ev.get("kind", "unknown")) for ev in new_tap_events)
        return False, f"unexpected tap launch attempt ({kinds})"
    if returncode != 0:
        return False, f"rc={returncode}"
    stripped = stdout.strip()
    if not stripped:
        return False, "empty stdout"
    try:
        j = json.loads(stripped)
    except json.JSONDecodeError:
        return False, "invalid JSON stdout"
    if not isinstance(j, dict):
        return False, "non-object JSON stdout"
    if not j.get("ok"):
        return False, "ok=false"
    msg = str(j.get("message", ""))
    if "focused" not in msg.lower():
        return False, "message did not confirm focus"
    return True, ""


def build_cradle_commit(cradle_repo: Path, commit: str, tmp_dir: Path) -> tuple[Path, Path]:
    dest = tmp_dir / f"cradle-{commit}"
    dest.mkdir(parents=True, exist_ok=True)
    archive = subprocess.Popen(
        ["git", "-C", str(cradle_repo), "archive", commit],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    untar = subprocess.Popen(
        ["tar", "-x", "-C", str(dest)],
        stdin=archive.stdout,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    assert archive.stdout is not None
    archive.stdout.close()
    _, untar_err = untar.communicate(timeout=30)
    _, arch_err = archive.communicate(timeout=30)
    if archive.returncode != 0 or untar.returncode != 0:
        raise RuntimeError(
            f"git archive {commit} failed: {arch_err.decode('utf-8', 'replace')} "
            f"{untar_err.decode('utf-8', 'replace')}"
        )
    env = os.environ.copy()
    env["BLOOD"] = str(Path.home() / ".blood/bin/blood")
    res = subprocess.run(
        ["make", "build-all"],
        cwd=dest,
        env=env,
        capture_output=True,
        text=True,
        timeout=120,
    )
    if res.returncode != 0:
        raise RuntimeError(f"make build-all for cradle@{commit} failed: {res.stderr.strip()}")
    return dest / "cradle", dest / "cradle-gui"


def run_cradle_mirror_once(
    cradle_bin: Path,
    target_name: str,
    tool_name: str,
    real_bin: Path,
    tap_bin: Path,
    cfg_path: Path,
    adb_bin: str,
    serial: str,
    safe_args: str = "",
    steady_s: float = 3.0,
    timeout_s: float = 10.0,
) -> dict[str, Any]:
    m_fd, s_fd = pty.openpty()
    tty_path = os.ttyname(s_fd)
    tap_dir = Path(tempfile.mkdtemp(prefix=f"cradle_mac_tap_{tool_name}_"))
    meta_fd, meta_s = tempfile.mkstemp(prefix="cradle_mac_meta_", suffix=".log")
    os.close(meta_fd)
    meta_path = Path(meta_s)
    shutil.copy2(tap_bin, tap_dir / tool_name)

    env = os.environ.copy()
    env["CRADLE_CONFIG"] = str(cfg_path)
    env["ADB"] = adb_bin
    env["PATH"] = f"{tap_dir}:{env.get('PATH', '')}"
    env["CRADLE_BENCH_TARGET"] = str(real_bin.resolve())
    env["CRADLE_BENCH_TTY"] = tty_path
    env["CRADLE_BENCH_META"] = str(meta_path)
    if safe_args:
        env["CRADLE_BENCH_SAFE_ARGS"] = safe_args
    else:
        env.pop("CRADLE_BENCH_SAFE_ARGS", None)
    env.pop("CRADLE_BENCH_REFUSE_LAUNCH", None)
    env.pop("SCRCPY_SERVER_PATH", None)
    env.pop("HYDRAULICS_SKIP_PUSH", None)

    spawned_pid = 0
    tap_pids: set[int] = set()
    proc: subprocess.CompletedProcess[str] | None = None
    try:
        t0_ns = time.monotonic_ns()
        proc = subprocess.run(
            [str(cradle_bin), "mirror", target_name, "--json"],
            env=env,
            capture_output=True,
            text=True,
            timeout=15,
        )
        cradle_ms = (time.monotonic_ns() - t0_ns) / 1e6
        if proc.returncode != 0:
            raise RuntimeError(
                f"cradle mirror failed (rc={proc.returncode}): "
                f"{sanitize_text(proc.stderr.strip() or proc.stdout.strip(), [serial])}"
            )

        recs = parse_tap_meta(meta_path)
        for rec in recs:
            tap_pids.add(rec["pid"])
        check_cradle_mirror_response(proc.stdout, tap_pids)

        exec_ms: float | None = None
        first_frame_ms: float | None = None
        tex_ts: float | None = None
        buf = b""
        deadline = time.monotonic() + timeout_s
        os.set_blocking(m_fd, False)

        while time.monotonic() < deadline:
            recs = parse_tap_meta(meta_path)
            for rec in recs:
                tap_pids.add(rec["pid"])
            if recs and spawned_pid == 0:
                spawned_pid = recs[0]["pid"]
                if "mono_ns" in recs[0] and recs[0]["mono_ns"] > 0:
                    exec_ms = (recs[0]["mono_ns"] - t0_ns) / 1e6

            rlist, _, _ = select.select([m_fd], [], [], 0.02)
            if rlist:
                try:
                    chunk = os.read(m_fd, 4096)
                except BlockingIOError:
                    chunk = b""
                except OSError:
                    chunk = b""
                if chunk:
                    now_ns = time.monotonic_ns()
                    buf += chunk
                    text = ANSI_RE.sub("", buf.decode("utf-8", "replace"))
                    if first_frame_ms is None and TEXTURE_RE.search(text):
                        first_frame_ms = (now_ns - t0_ns) / 1e6
                        tex_ts = time.monotonic()

            if tex_ts is not None and (time.monotonic() - tex_ts) >= steady_s:
                break
            if spawned_pid > 0:
                try:
                    os.kill(spawned_pid, 0)
                except ProcessLookupError:
                    break

        cpu_ms, rss_mib = read_pid_ps_stats(spawned_pid) if spawned_pid > 0 else (None, None)
        if first_frame_ms is None:
            safe_tail = sanitize_text(ANSI_RE.sub("", buf.decode("utf-8", "replace"))[-300:], [serial])
            raise RuntimeError(f"cradle mirror timed out before first frame: {safe_tail}")
        return {
            "cradle_dispatch_ms": cradle_ms,
            "exec_ms": exec_ms,
            "first_frame_ms": first_frame_ms,
            "client_cpu_3s_ms": cpu_ms,
            "client_rss_mib": rss_mib,
        }
    finally:
        # Only ever terminate PIDs whose creation was verified via our exec tap.
        # Never parse or kill a PID reported in Cradle's message.
        for rec in parse_tap_meta(meta_path):
            tap_pids.add(rec["pid"])
        for verified_pid in sorted(tap_pids):
            kill_detached_pid(verified_pid)
        os.close(m_fd)
        os.close(s_fd)
        shutil.rmtree(tap_dir, ignore_errors=True)
        meta_path.unlink(missing_ok=True)
        time.sleep(0.35)


def start_live_safe_mirror(
    real_bin: Path,
    serial: str,
    adb_bin: str,
    env: dict[str, str],
) -> tuple[subprocess.Popen[bytes], int]:
    """Start a safe `--no-control` mirror and wait until first texture/frame."""
    live_env = env.copy()
    live_env["ADB"] = adb_bin
    live_env.pop("SCRCPY_SERVER_PATH", None)
    m_fd, s_fd = pty.openpty()
    cmd = [
        str(real_bin.resolve()),
        "-s",
        serial,
        "--no-control",
        "--no-audio",
        "--max-size=1280",
        "--window-title",
        "cradle: macos-bench",
    ]
    proc = subprocess.Popen(
        cmd,
        env=live_env,
        stdin=subprocess.DEVNULL,
        stdout=s_fd,
        stderr=s_fd,
        start_new_session=True,
        close_fds=True,
    )
    os.close(s_fd)
    os.set_blocking(m_fd, False)
    t0 = time.monotonic()
    buf = b""
    ready = False
    while time.monotonic() - t0 < 8.0:
        rlist, _, _ = select.select([m_fd], [], [], 0.05)
        if rlist:
            try:
                chunk = os.read(m_fd, 4096)
            except BlockingIOError:
                chunk = b""
            except OSError:
                break
            if chunk:
                buf += chunk
                if TEXTURE_RE.search(ANSI_RE.sub("", buf.decode("utf-8", "replace"))):
                    ready = True
                    break
        done, _, _ = wait4_reap(proc.pid, os.WNOHANG)
        if done == proc.pid:
            break
    if not ready:
        terminate_and_reap(proc, m_fd, time.perf_counter_ns(), bytearray(), lambda *_: None)
        os.close(m_fd)
        raise RuntimeError(f"Live mirror failed to reach first frame for {real_bin.name}")
    time.sleep(0.3)
    return proc, m_fd


def bench_cradle_suite(
    subject: str,
    cradle_bin: Path,
    cradle_gui_bin: Path,
    tool_name: str,
    real_bin: Path,
    tap_bin: Path,
    cfg_path: Path,
    target_name: str,
    serial: str,
    adb_bin: str,
    query_mode: str,
    warmup: int,
    runs: int,
    focus_warmup: int,
    focus_runs: int,
    refresh_iters: int,
    headless_warmup: int,
    headless_runs: int,
    safe_args: str = "",
) -> dict[str, Any]:
    env = os.environ.copy()
    env["CRADLE_CONFIG"] = str(cfg_path)
    env["ADB"] = adb_bin

    # 1. mirror_usb_clean (1w + 3r)
    mirror_runs: list[dict[str, Any]] = []
    for i in range(warmup + runs):
        res = run_cradle_mirror_once(
            cradle_bin=cradle_bin,
            target_name=target_name,
            tool_name=tool_name,
            real_bin=real_bin,
            tap_bin=tap_bin,
            cfg_path=cfg_path,
            adb_bin=adb_bin,
            serial=serial,
            safe_args=safe_args,
            steady_s=3.0,
        )
        tag = "warmup" if i < warmup else f"run {i - warmup + 1}/{runs}"
        print(
            f"[{subject}] mirror_usb_clean {tag}: ff={res['first_frame_ms']:.2f}ms "
            f"dispatch={res['cradle_dispatch_ms']:.2f}ms "
            f"cpu={res['client_cpu_3s_ms'] or -1:.1f}ms rss={res['client_rss_mib'] or -1:.2f}MiB",
            file=sys.stderr,
        )
        if i >= warmup:
            mirror_runs.append(res)

    benchmarks: dict[str, dict[str, float]] = {
        "mirror_usb_clean": {
            "first_frame_ms": statistics.median(r["first_frame_ms"] for r in mirror_runs),
            "cradle_dispatch_ms": statistics.median(r["cradle_dispatch_ms"] for r in mirror_runs),
        }
    }
    cpu_vals = [float(r["client_cpu_3s_ms"]) for r in mirror_runs if r["client_cpu_3s_ms"] is not None]
    rss_vals = [float(r["client_rss_mib"]) for r in mirror_runs if r["client_rss_mib"] is not None]
    if cpu_vals:
        benchmarks["mirror_usb_clean"]["client_cpu_3s_ms"] = statistics.median(cpu_vals)
    if rss_vals:
        benchmarks["mirror_usb_clean"]["client_rss_mib"] = statistics.median(rss_vals)

    # 2. focus_single_instance + 3. gui_session_refresh + 4. gui_headless_check
    live_proc, m_fd = start_live_safe_mirror(real_bin, serial, adb_bin, env)
    focus_tap_dir = Path(tempfile.mkdtemp(prefix=f"cradle_mac_focus_tap_{tool_name}_"))
    focus_meta_fd, focus_meta_s = tempfile.mkstemp(prefix="cradle_mac_focus_meta_", suffix=".log")
    os.close(focus_meta_fd)
    focus_meta_path = Path(focus_meta_s)
    shutil.copy2(tap_bin, focus_tap_dir / tool_name)
    focus_env = env.copy()
    focus_env["PATH"] = f"{focus_tap_dir}:{env.get('PATH', '')}"
    focus_env["CRADLE_BENCH_TARGET"] = str(real_bin.resolve())
    focus_env["CRADLE_BENCH_META"] = str(focus_meta_path)
    focus_env["CRADLE_BENCH_REFUSE_LAUNCH"] = "1"
    if safe_args:
        focus_env["CRADLE_BENCH_SAFE_ARGS"] = safe_args
    else:
        focus_env.pop("CRADLE_BENCH_SAFE_ARGS", None)

    focus_ok = 0
    focus_times: list[float] = []
    focus_errors: list[str] = []
    query_times: list[float] = []
    headless_times: list[float] = []
    try:
        focus_cmd = [str(cradle_bin), "mirror", target_name, "--json"]
        for i in range(focus_warmup + focus_runs):
            events_before = len(parse_tap_events(focus_meta_path))
            t0 = time.perf_counter_ns()
            res = subprocess.run(focus_cmd, env=focus_env, capture_output=True, text=True, timeout=10)
            dt_ms = (time.perf_counter_ns() - t0) / 1e6
            new_events = parse_tap_events(focus_meta_path)[events_before:]
            if i >= focus_warmup:
                ok, reason = evaluate_focus_sample(res.returncode, res.stdout, new_events)
                if ok:
                    focus_ok += 1
                    focus_times.append(dt_ms)
                else:
                    focus_errors.append(f"run{i - focus_warmup + 1}:{reason}")
        if focus_ok == 0:
            raise RuntimeError(
                f"focus_single_instance failed all {focus_runs} runs for {subject}: "
                f"{'; '.join(focus_errors[:5])}"
            )
        if focus_ok < focus_runs:
            print(
                f"[{subject}] WARNING focus_single_instance partial: ok={focus_ok}/{focus_runs} "
                f"({'; '.join(focus_errors[:5])})",
                file=sys.stderr,
            )
        print(
            f"[{subject}] focus_single_instance: median={statistics.median(focus_times):.2f}ms "
            f"ok={focus_ok}/{focus_runs}",
            file=sys.stderr,
        )

        # Session refresh (5 warmup + refresh_iters timed)
        q_cmd = (
            [str(real_bin.resolve()), "--list-sessions", "--json"]
            if query_mode == "hydraulics_ipc"
            else ["ps", "-eo", "pid=,args="]
        )
        for i in range(5 + refresh_iters):
            t0 = time.perf_counter_ns()
            res = subprocess.run(q_cmd, env=env, capture_output=True, text=True, timeout=5)
            dt_ms = (time.perf_counter_ns() - t0) / 1e6
            if res.returncode != 0:
                raise RuntimeError(f"session query ({query_mode}) failed rc={res.returncode}")
            if i >= 5:
                query_times.append(dt_ms)
        print(
            f"[{subject}] gui_session_refresh ({query_mode}, {refresh_iters}x): "
            f"p50={statistics.median(query_times):.3f}ms "
            f"p95={percentile_nearest_rank(query_times, 95):.3f}ms "
            f"total={sum(query_times):.2f}ms",
            file=sys.stderr,
        )

        # Headless GUI check (1w + 5r)
        if cradle_gui_bin.exists():
            for i in range(headless_warmup + headless_runs):
                t0 = time.perf_counter_ns()
                res = subprocess.run(
                    [str(cradle_gui_bin), "--headless-check"],
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=15,
                )
                dt_ms = (time.perf_counter_ns() - t0) / 1e6
                if res.returncode != 0:
                    raise RuntimeError(
                        f"cradle-gui --headless-check failed rc={res.returncode}: "
                        f"{sanitize_text(res.stderr.strip(), [serial])}"
                    )
                if i >= headless_warmup:
                    headless_times.append(dt_ms)
            print(
                f"[{subject}] gui_headless_check: p50={statistics.median(headless_times):.2f}ms "
                f"({headless_warmup}w+{headless_runs}r)",
                file=sys.stderr,
            )
    finally:
        for ev in parse_tap_events(focus_meta_path):
            if ev.get("kind") == "exec":
                kill_detached_pid(int(ev["pid"]))
        shutil.rmtree(focus_tap_dir, ignore_errors=True)
        focus_meta_path.unlink(missing_ok=True)
        terminate_and_reap(live_proc, m_fd, time.perf_counter_ns(), bytearray(), lambda *_: None)
        os.close(m_fd)
        time.sleep(0.35)

    benchmarks["focus_single_instance"] = {
        "clean_median_ms": statistics.median(focus_times),
    }
    benchmarks["gui_session_refresh"] = {
        "query_p50_ms": statistics.median(query_times),
        "query_p95_ms": percentile_nearest_rank(query_times, 95),
        "query_50x_total_ms": sum(query_times),
    }
    if headless_times:
        benchmarks["gui_headless_check"] = {
            "wall_p50_ms": statistics.median(headless_times),
        }

    return {
        "subject": subject,
        "query_mode": query_mode,
        "focus_warmup": focus_warmup,
        "focus_ok": focus_ok,
        "focus_runs": focus_runs,
        "focus_errors": focus_errors,
        "refresh_iters": refresh_iters,
        "headless_warmup": headless_warmup,
        "headless_runs": headless_runs,
        "tap_safe_args": bool(safe_args),
        "benchmarks": benchmarks,
    }


def run_local(args: argparse.Namespace) -> dict[str, Any]:
    adb_bin = shutil.which("adb")
    if not adb_bin:
        raise RuntimeError("adb not found in PATH")
    scrcpy_bin = Path(args.scrcpy_bin).expanduser()
    hydraulics_bin = Path(args.hydraulics_bin).expanduser()
    cradle_bin = Path(args.cradle_bin).expanduser()
    cradle_gui_bin = Path(args.cradle_gui_bin).expanduser()
    cradle_repo = Path(args.cradle_dir).expanduser()

    for label, path in [("scrcpy", scrcpy_bin), ("hydraulics", hydraulics_bin)]:
        if not path.exists():
            raise RuntimeError(f"{label} binary not found")

    serial = discover_usb_android_serial(adb_bin)
    ts = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())

    # Capture environment metadata without personal paths/serials
    os_ver = subprocess.check_output(["sw_vers", "-productVersion"], text=True).strip()
    arch = subprocess.check_output(["uname", "-m"], text=True).strip()

    cradle_head_commit = args.cradle_commit
    if not cradle_head_commit and (cradle_repo / ".git").exists():
        cradle_head_commit = subprocess.check_output(
            ["git", "-C", str(cradle_repo), "rev-parse", "--short", "HEAD"],
            text=True,
        ).strip()
    if not cradle_head_commit:
        cradle_head_commit = "unknown"

    hydraulics_commit = args.hydraulics_commit or "unknown"

    payload: dict[str, Any] = {
        "timestamp": ts,
        "wave": args.wave,
        "platform": f"macOS-{os_ver}-{arch}",
        "warmup": args.warmup,
        "runs": args.runs,
        "time_limit": args.time_limit,
        "hydraulics_commit": hydraulics_commit,
        "cradle_commit": cradle_head_commit,
        "cradle_baseline_commit": args.cradle_baseline_commit,
        "standalone": [],
        "cradle": [],
    }

    if not args.skip_standalone:
        scrcpy_server_path = resolve_scrcpy_server_path(args.scrcpy_server)
        native_server_path = resolve_native_server_path(args.native_server)
        payload["standalone"].append(
            bench_standalone_subject(
                subject="scrcpy-v5.2",
                bin_path=scrcpy_bin,
                serial=serial,
                adb_bin=adb_bin,
                warmup=args.warmup,
                runs=args.runs,
                time_limit=args.time_limit,
                server_path=None,
                use_telemetry=False,
            )
        )
        payload["standalone"].append(
            bench_standalone_subject(
                subject="hydraulics-scrcpy-server",
                bin_path=hydraulics_bin,
                serial=serial,
                adb_bin=adb_bin,
                warmup=args.warmup,
                runs=args.runs,
                time_limit=args.time_limit,
                server_path=scrcpy_server_path,
                use_telemetry=True,
            )
        )
        payload["standalone"].append(
            bench_standalone_subject(
                subject="hydraulics-native-server",
                bin_path=hydraulics_bin,
                serial=serial,
                adb_bin=adb_bin,
                warmup=args.warmup,
                runs=args.runs,
                time_limit=args.time_limit,
                server_path=native_server_path,
                use_telemetry=True,
            )
        )

    if not args.skip_cradle:
        if not cradle_bin.exists():
            raise RuntimeError("installed cradle binary not found")
        with tempfile.TemporaryDirectory(prefix="hydraulics-macos-bench-") as tmp_s:
            tmp_dir = Path(tmp_s)
            tap_bin = compile_exec_tap(tmp_dir)
            cfg_hyd = write_clean_cradle_config(tmp_dir, "cfg_hyd.toml", use_hydraulics_key=True)
            cfg_scr = write_clean_cradle_config(tmp_dir, "cfg_scr.toml", use_hydraulics_key=False)
            target_name = discover_usb_target_name(cradle_bin, cfg_hyd, serial)

            # Baseline: real pre-hydraulics cradle commit + Homebrew scrcpy 5.2
            if args.cradle_baseline_commit and (cradle_repo / ".git").exists():
                print(
                    f"[bench] building baseline cradle@{args.cradle_baseline_commit} in temp dir...",
                    file=sys.stderr,
                )
                old_cradle, old_gui = build_cradle_commit(cradle_repo, args.cradle_baseline_commit, tmp_dir)
                payload["cradle"].append(
                    bench_cradle_suite(
                        subject="cradle+scrcpy-v5.2",
                        cradle_bin=old_cradle,
                        cradle_gui_bin=old_gui,
                        tool_name="scrcpy",
                        real_bin=scrcpy_bin,
                        tap_bin=tap_bin,
                        cfg_path=cfg_scr,
                        target_name=target_name,
                        serial=serial,
                        adb_bin=adb_bin,
                        query_mode="ps",
                        warmup=args.warmup,
                        runs=args.runs,
                        focus_warmup=1,
                        focus_runs=5,
                        refresh_iters=50,
                        headless_warmup=1,
                        headless_runs=5,
                        # Pre-hydraulics cradle@e6e3913 hardcoded --stay-awake and ignored scrcpy_args;
                        # tap strips --stay-awake and appends safe physical-phone flags.
                        safe_args="--no-control --no-audio --max-size=1280",
                    )
                )
            else:
                print("[bench] baseline cradle repo/commit unavailable; skipping cradle+scrcpy-v5.2", file=sys.stderr)

            # Current installed cradle + hydraulics
            payload["cradle"].append(
                bench_cradle_suite(
                    subject="cradle+hydraulics",
                    cradle_bin=cradle_bin,
                    cradle_gui_bin=cradle_gui_bin,
                    tool_name="hydraulics",
                    real_bin=hydraulics_bin,
                    tap_bin=tap_bin,
                    cfg_path=cfg_hyd,
                    target_name=target_name,
                    serial=serial,
                    adb_bin=adb_bin,
                    query_mode="hydraulics_ipc",
                    warmup=args.warmup,
                    runs=args.runs,
                    focus_warmup=1,
                    focus_runs=5,
                    refresh_iters=50,
                    headless_warmup=1,
                    headless_runs=5,
                )
            )

    return payload


def build_remote_args(args: argparse.Namespace) -> list[str]:
    remote_args = [
        "--local",
        "--wave", args.wave,
        "--warmup", str(args.warmup),
        "--runs", str(args.runs),
        "--time-limit", str(args.time_limit),
        "--cradle-baseline-commit", args.cradle_baseline_commit,
    ]
    path_flags = [
        ("--scrcpy-bin", args.scrcpy_bin),
        ("--hydraulics-bin", args.hydraulics_bin),
        ("--scrcpy-server", args.scrcpy_server),
        ("--native-server", args.native_server),
        ("--cradle-bin", args.cradle_bin),
        ("--cradle-gui-bin", args.cradle_gui_bin),
        ("--cradle-dir", args.cradle_dir),
    ]
    for flag, val in path_flags:
        if val:
            remote_args.extend([flag, val])
    if args.hydraulics_commit:
        remote_args.extend(["--hydraulics-commit", args.hydraulics_commit])
    if args.cradle_commit:
        remote_args.extend(["--cradle-commit", args.cradle_commit])
    if args.skip_standalone:
        remote_args.append("--skip-standalone")
    if args.skip_cradle:
        remote_args.append("--skip-cradle")
    return remote_args


def run_remote_ssh(args: argparse.Namespace) -> dict[str, Any]:
    remote_args = build_remote_args(args)

    remote_path = (
        "export PATH=/opt/homebrew/bin:$HOME/.local/bin:$HOME/.blood/bin:"
        "$HOME/Library/Android/sdk/platform-tools:$PATH; "
        f"python3 - {' '.join(shlex.quote(a) for a in remote_args)}"
    )
    script_bytes = Path(__file__).read_bytes()
    proc = subprocess.Popen(
        ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", args.ssh, remote_path],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=sys.stderr,
    )
    stdout_bytes, _ = proc.communicate(input=script_bytes, timeout=300)
    if proc.returncode != 0:
        raise RuntimeError(f"Remote benchmark on {args.ssh} failed (rc={proc.returncode})")

    stdout_text = stdout_bytes.decode("utf-8", "replace")
    for line in reversed(stdout_text.splitlines()):
        if line.startswith(RESULT_MARKER):
            return json.loads(line[len(RESULT_MARKER) :])
    raise RuntimeError("Remote benchmark did not emit JSON result marker")


def format_delta(val: float, base: float | None) -> str:
    if base is None or base == 0.0:
        return "0.0"
    pct = ((val - base) / base) * 100.0
    if abs(pct) < 0.05:
        return "0.0"
    return f"{pct:+.1f}"


def metric_unit(metric: str) -> str:
    if metric == "binary_size_bytes":
        return "bytes"
    if metric.endswith("_ms"):
        return "ms"
    if metric.endswith("_mib"):
        return "MiB"
    if metric.endswith("_us"):
        return "us"
    if metric == "steady_allocs":
        return "allocs"
    if metric == "dropped":
        return "frames"
    return "unit"


def format_metric_value(metric: str, val: float) -> str:
    if metric in ("binary_size_bytes", "steady_allocs", "dropped") or metric.endswith("_us"):
        return f"{round(val)}"
    if metric in ("query_p50_ms", "query_p95_ms"):
        return f"{val:.4f}"
    return f"{val:.2f}"


def load_pre_w1_baselines() -> dict[str, float]:
    out: dict[str, float] = {}
    if not HISTORY_TSV.exists():
        return out
    for line in HISTORY_TSV.read_text().splitlines()[1:]:
        cols = line.split("\t")
        if len(cols) >= 7 and cols[1] == "pre-w1" and cols[2] == "hydraulics-bb4a0a6":
            try:
                out[cols[5]] = float(cols[6])
            except ValueError:
                pass
    return out


def build_tsv_rows(payload: dict[str, Any]) -> list[tuple[str, ...]]:
    ts = payload["timestamp"]
    wave = payload["wave"]
    plat = payload["platform"]
    warmup = payload.get("warmup", 1)
    runs = payload.get("runs", 3)
    time_limit = payload.get("time_limit", 3)
    run_spec = f"{warmup}w+{runs}r"
    hyd_commit = payload["hydraulics_commit"]
    cradle_commit = payload["cradle_commit"]
    cradle_base_commit = payload["cradle_baseline_commit"]

    pre_w1 = load_pre_w1_baselines()
    rows: list[tuple[str, ...]] = []

    standalone_by_sub = {s["subject"]: s["metrics"] for s in payload.get("standalone", [])}
    scrcpy_base = standalone_by_sub.get("scrcpy-v5.2", {})

    for item in payload.get("standalone", []):
        sub = item["subject"]
        ver = "5.2" if sub == "scrcpy-v5.2" else hyd_commit
        backend = item.get("backend", "")
        fps_med = item.get("fps_median")
        frames_med = item.get("frames_median")
        srv_name = item.get("server_name") or (
            "hydraulics-server.jar" if ("native" in sub or "blood" in sub) else "scrcpy-server"
        )
        srv_size = item.get("server_size_bytes")
        srv_label = f"{srv_name}({srv_size}B)" if srv_size is not None else srv_name
        for metric, val in item["metrics"].items():
            unit = metric_unit(metric)
            if sub == "scrcpy-v5.2":
                base_ref = "-"
                delta = "0.0"
                note = f"{plat} Homebrew dynamically linked {run_spec} {time_limit}s PTY --no-control --no-audio --max-size=1280"
                if fps_med is not None and metric == "first_texture_ms":
                    note += f" fps={fps_med:.0f}"
            else:
                if metric in scrcpy_base:
                    base_ref = f"scrcpy-v5.2:{metric}"
                    delta = format_delta(val, scrcpy_base[metric])
                elif metric in pre_w1:
                    base_ref = f"hydraulics-bb4a0a6:{metric}"
                    delta = format_delta(val, pre_w1[metric])
                else:
                    base_ref = "-"
                    delta = "0.0"
                note = f"{plat} {srv_label} {run_spec} {time_limit}s PTY --no-control --no-audio --max-size=1280"
                if backend:
                    note += f" backend={backend}"
                if frames_med is not None and metric == "host_total_p50_us":
                    note += f" frames={round(frames_med)}"
            rows.append((
                ts,
                wave,
                sub,
                ver,
                "standalone_usb",
                metric,
                format_metric_value(metric, val),
                unit,
                base_ref,
                delta,
                sanitize_text(note),
            ))

    cradle_by_sub = {c["subject"]: c["benchmarks"] for c in payload.get("cradle", [])}
    cradle_base = cradle_by_sub.get("cradle+scrcpy-v5.2", {})

    for item in payload.get("cradle", []):
        sub = item["subject"]
        ver = cradle_base_commit if sub == "cradle+scrcpy-v5.2" else cradle_commit
        qmode = item["query_mode"]
        focus_note = f"ok={item['focus_ok']}/{item['focus_runs']}"
        if item["focus_ok"] < item["focus_runs"]:
            focus_note += " partial"
        focus_spec = f"{item.get('focus_warmup', 1)}w+{item['focus_runs']}r"
        refresh_iters = item.get("refresh_iters", 50)
        headless_spec = f"{item.get('headless_warmup', 1)}w+{item.get('headless_runs', 5)}r"
        for bench_name, bmetrics in item["benchmarks"].items():
            for metric, val in bmetrics.items():
                unit = metric_unit(metric)
                if sub == "cradle+scrcpy-v5.2":
                    base_ref = "-"
                    delta = "0.0"
                else:
                    bval = cradle_base.get(bench_name, {}).get(metric)
                    if bval is not None:
                        base_ref = f"cradle+scrcpy-v5.2:{bench_name}:{metric}"
                        delta = format_delta(val, bval)
                    else:
                        base_ref = "-"
                        delta = "0.0"
                note = f"{plat} clean-cfg --no-control --no-audio --max-size=1280"
                if item.get("tap_safe_args") and bench_name == "mirror_usb_clean":
                    note += " tap-stripped-stay-awake"
                if bench_name == "focus_single_instance":
                    note += f" {focus_spec} {focus_note}"
                elif bench_name == "gui_session_refresh":
                    note += f" {refresh_iters}-iters mode={qmode}"
                elif bench_name == "gui_headless_check":
                    note += f" {headless_spec}"
                else:
                    note += f" {run_spec}"
                rows.append((
                    ts,
                    wave,
                    sub,
                    ver,
                    bench_name,
                    metric,
                    format_metric_value(metric, val),
                    unit,
                    base_ref,
                    delta,
                    sanitize_text(note),
                ))
    return rows


def append_tsv(rows: list[tuple[str, ...]]) -> None:
    HISTORY_TSV.parent.mkdir(parents=True, exist_ok=True)
    write_hdr = not HISTORY_TSV.exists() or HISTORY_TSV.stat().st_size == 0
    with HISTORY_TSV.open("a", encoding="utf-8") as f:
        if write_hdr:
            f.write(TSV_HEADER)
        for r in rows:
            f.write("\t".join(sanitize_text(col) for col in r) + "\n")


def print_summary(rows: list[tuple[str, ...]]) -> None:
    print("subject\tbenchmark\tmetric\tvalue\tunit\tbaseline_ref\tdelta_pct")
    for r in rows:
        # r = (ts, wave, sub, ver, bench, metric, val, unit, base_ref, delta, notes)
        print(f"{r[2]}\t{r[4]}\t{r[5]}\t{r[6]}\t{r[7]}\t{r[8]}\t{r[9]}%")


def run_self_test() -> int:
    """Verify safety invariants without touching a physical phone or macOS."""
    global kill_detached_pid
    orig_kill = kill_detached_pid
    with tempfile.TemporaryDirectory(prefix="bench_macos_selftest_") as tmp_s:
        tmp = Path(tmp_s)

        # 1. BLOCKING #3: already-running message must fail cleanly and never kill reported PID.
        fake_cradle = tmp / "fake_cradle.py"
        fake_cradle.write_text(
            "#!/usr/bin/env python3\n"
            "import json\n"
            'print(json.dumps({"ok": True, "message": "already running on usb (pid 7777), focused existing window"}))\n'
        )
        fake_cradle.chmod(0o755)
        fake_bin = tmp / "fake_hydraulics"
        fake_bin.write_text("#!/bin/sh\nexit 0\n")
        fake_bin.chmod(0o755)
        fake_tap = tmp / "fake_tap"
        fake_tap.write_text("#!/bin/sh\nexit 0\n")
        fake_tap.chmod(0o755)
        cfg = write_clean_cradle_config(tmp, "cfg.toml", use_hydraulics_key=True)

        killed: list[int] = []
        kill_detached_pid = lambda pid, grace_s=2.0: killed.append(pid)  # noqa: E731
        try:
            raised = False
            try:
                run_cradle_mirror_once(
                    cradle_bin=fake_cradle,
                    target_name="usb-phone",
                    tool_name="hydraulics",
                    real_bin=fake_bin,
                    tap_bin=fake_tap,
                    cfg_path=cfg,
                    adb_bin="adb",
                    serial="DUMMY",
                    steady_s=0.1,
                    timeout_s=0.5,
                )
            except RuntimeError as exc:
                assert "refusing to benchmark against pre-existing live mirror session" in str(exc), str(exc)
                raised = True
            assert raised, "expected RuntimeError on pre-existing live mirror session"
            assert killed == [], f"must never kill message-parsed PID, got {killed}"
        finally:
            kill_detached_pid = orig_kill

        # Also verify that if a tap PID was recorded, only that tap PID is killed (never pid 7777).
        fake_cradle_mixed = tmp / "fake_cradle_mixed.py"
        fake_cradle_mixed.write_text(
            "#!/usr/bin/env python3\n"
            "import json, os\n"
            'meta = os.environ["CRADLE_BENCH_META"]\n'
            'with open(meta, "a") as f: f.write("exec pid=8888 mono_ns=123\\n")\n'
            'print(json.dumps({"ok": True, "message": "already running (pid 7777), focused existing window"}))\n'
        )
        fake_cradle_mixed.chmod(0o755)
        killed = []
        kill_detached_pid = lambda pid, grace_s=2.0: killed.append(pid)  # noqa: E731
        try:
            try:
                run_cradle_mirror_once(
                    cradle_bin=fake_cradle_mixed,
                    target_name="usb-phone",
                    tool_name="hydraulics",
                    real_bin=fake_bin,
                    tap_bin=fake_tap,
                    cfg_path=cfg,
                    adb_bin="adb",
                    serial="DUMMY",
                    steady_s=0.1,
                    timeout_s=0.5,
                )
                raise AssertionError("expected RuntimeError on mixed already-running response")
            except RuntimeError as exc:
                assert "refusing to benchmark against pre-existing live mirror session" in str(exc)
            assert killed == [8888], f"expected only tap-verified pid [8888], got {killed}"
        finally:
            kill_detached_pid = orig_kill

        # 2. MODERATE #11: explicit --server-path=<...> for both hydraulics subjects + fail loudly when missing.
        scrcpy_jar = tmp / "scrcpy-server-v5.2"
        scrcpy_jar.write_bytes(b"S" * 1234)
        native_jar = tmp / "hydraulics-server.jar"
        native_jar.write_bytes(b"N" * 5678)
        cmd_scrcpy_v52 = build_standalone_cmd(fake_bin, "DUMMY", 7, None, False)
        cmd_hyd_scrcpy = build_standalone_cmd(fake_bin, "DUMMY", 7, scrcpy_jar, True)
        cmd_hyd_native = build_standalone_cmd(fake_bin, "DUMMY", 7, native_jar, True)
        assert not any(a.startswith("--server-path=") for a in cmd_scrcpy_v52)
        assert f"--server-path={scrcpy_jar}" in cmd_hyd_scrcpy
        assert f"--server-path={native_jar}" in cmd_hyd_native
        # Ensure caller HYDRAULICS_SKIP_PUSH=1 is stripped so pinned server JARs are always pushed.
        dirty_env = {"PATH": "/usr/bin", "HYDRAULICS_SKIP_PUSH": "1", "SCRCPY_SERVER_PATH": "/stale/jar"}
        clean_scrcpy_env = build_standalone_env(dirty_env, "adb", scrcpy_jar)
        clean_native_env = build_standalone_env(dirty_env, "adb", native_jar)
        clean_none_env = build_standalone_env(dirty_env, "adb", None)
        assert "HYDRAULICS_SKIP_PUSH" not in clean_scrcpy_env
        assert "HYDRAULICS_SKIP_PUSH" not in clean_native_env
        assert "HYDRAULICS_SKIP_PUSH" not in clean_none_env
        assert clean_scrcpy_env["SCRCPY_SERVER_PATH"] == str(scrcpy_jar)
        assert clean_native_env["SCRCPY_SERVER_PATH"] == str(native_jar)
        assert "SCRCPY_SERVER_PATH" not in clean_none_env
        for fn, missing in [
            (resolve_scrcpy_server_path, str(tmp / "missing-scrcpy.jar")),
            (resolve_native_server_path, str(tmp / "missing-native.jar")),
        ]:
            try:
                fn(missing)
                raise AssertionError(f"expected failure for missing {missing}")
            except RuntimeError:
                pass

        # 3. MODERATE #12: focus evaluation + refuse-to-launch tap behavior.
        ok, _ = evaluate_focus_sample(0, json.dumps({"ok": True, "message": "focused window"}), [])
        assert ok is True
        ok, _ = evaluate_focus_sample(1, json.dumps({"ok": True, "message": "focused window"}), [])
        assert ok is False
        ok, _ = evaluate_focus_sample(0, json.dumps({"ok": True, "message": "already running"}), [])
        assert ok is False
        ok, _ = evaluate_focus_sample(0, json.dumps({"ok": False, "message": "focused window"}), [])
        assert ok is False
        ok, _ = evaluate_focus_sample(
            0,
            json.dumps({"ok": True, "message": "focused window"}),
            [{"kind": "refused", "pid": 999, "mono_ns": 1}],
        )
        assert ok is False

        if shutil.which("cc"):
            tap_bin = compile_exec_tap(tmp)
            tap_meta = tmp / "tap_meta.log"
            tap_env = os.environ.copy()
            tap_env["CRADLE_BENCH_TARGET"] = str(fake_bin)
            tap_env["CRADLE_BENCH_META"] = str(tap_meta)
            # Refuse launch during focus benchmark
            tap_env["CRADLE_BENCH_REFUSE_LAUNCH"] = "1"
            r_ref = subprocess.run(
                [str(tap_bin), "-s", "DUMMY", "--stay-awake"],
                env=tap_env,
                capture_output=True,
                text=True,
            )
            assert r_ref.returncode == 124, f"expected rc=124, got {r_ref.returncode}: {r_ref.stderr}"
            evs = parse_tap_events(tap_meta)
            assert len(evs) == 1 and evs[0]["kind"] == "refused", evs
            # Allow --focus-serial through even with REFUSE_LAUNCH=1
            r_foc = subprocess.run(
                [str(tap_bin), "--focus-serial", "DUMMY"],
                env=tap_env,
                capture_output=True,
                text=True,
            )
            assert r_foc.returncode == 0, f"expected rc=0 for --focus-serial, got {r_foc.returncode}"
            # Without REFUSE_LAUNCH, refuse missing --no-control
            tap_env.pop("CRADLE_BENCH_REFUSE_LAUNCH", None)
            r_noc = subprocess.run(
                [str(tap_bin), "-s", "DUMMY", "--stay-awake"],
                env=tap_env,
                capture_output=True,
                text=True,
            )
            assert r_noc.returncode == 125, f"expected rc=125 without --no-control, got {r_noc.returncode}"

        # 4. MINOR #2: SSH arg forwarding + dynamic TSV notes (incl. server filename + size).
        ns = argparse.Namespace(
            wave="w2",
            warmup=2,
            runs=5,
            time_limit=7,
            cradle_baseline_commit="e6e3913",
            scrcpy_bin="/opt/custom/scrcpy",
            hydraulics_bin="/opt/custom/hydraulics",
            scrcpy_server="/opt/custom/scrcpy-server-v5.2",
            native_server="/opt/custom/hydraulics-server.jar",
            cradle_bin="/opt/custom/cradle",
            cradle_gui_bin="/opt/custom/cradle-gui",
            cradle_dir="/opt/custom/cradle-repo",
            hydraulics_commit="abc1234",
            cradle_commit="def5678",
            skip_standalone=False,
            skip_cradle=False,
        )
        fwd = build_remote_args(ns)
        for flag, val in [
            ("--scrcpy-bin", "/opt/custom/scrcpy"),
            ("--hydraulics-bin", "/opt/custom/hydraulics"),
            ("--scrcpy-server", "/opt/custom/scrcpy-server-v5.2"),
            ("--native-server", "/opt/custom/hydraulics-server.jar"),
            ("--cradle-bin", "/opt/custom/cradle"),
            ("--cradle-gui-bin", "/opt/custom/cradle-gui"),
            ("--cradle-dir", "/opt/custom/cradle-repo"),
        ]:
            idx = fwd.index(flag)
            assert fwd[idx + 1] == val, f"{flag} mismatch: {fwd[idx:idx+2]}"

        payload = {
            "timestamp": "2026-12-26T12:00:00Z",
            "wave": "w2",
            "platform": "macOS-27.3-arm64",
            "warmup": 2,
            "runs": 5,
            "time_limit": 7,
            "hydraulics_commit": "abc1234",
            "cradle_commit": "def5678",
            "cradle_baseline_commit": "e6e3913",
            "standalone": [
                {
                    "subject": "scrcpy-v5.2",
                    "metrics": {"first_texture_ms": 900.0},
                },
                {
                    "subject": "hydraulics-scrcpy-server",
                    "server_name": "scrcpy-server-v5.2",
                    "server_size_bytes": 1234,
                    "metrics": {"first_texture_ms": 800.0},
                },
                {
                    "subject": "hydraulics-native-server",
                    "server_name": "hydraulics-server.jar",
                    "server_size_bytes": 5678,
                    "metrics": {"first_texture_ms": 700.0},
                },
            ],
            "cradle": [
                {
                    "subject": "cradle+hydraulics",
                    "query_mode": "hydraulics_ipc",
                    "focus_warmup": 2,
                    "focus_ok": 4,
                    "focus_runs": 5,
                    "refresh_iters": 20,
                    "headless_warmup": 2,
                    "headless_runs": 4,
                    "tap_safe_args": False,
                    "benchmarks": {
                        "mirror_usb_clean": {"first_frame_ms": 1100.0},
                        "focus_single_instance": {"clean_median_ms": 50.0},
                        "gui_session_refresh": {"query_p50_ms": 8.0},
                        "gui_headless_check": {"wall_p50_ms": 280.0},
                    },
                }
            ],
        }
        rows = build_tsv_rows(payload)
        notes_by_key = {(r[2], r[4]): r[10] for r in rows}
        assert "2w+5r 7s" in notes_by_key[("scrcpy-v5.2", "standalone_usb")]
        assert "scrcpy-server-v5.2(1234B)" in notes_by_key[("hydraulics-scrcpy-server", "standalone_usb")]
        assert "2w+5r 7s" in notes_by_key[("hydraulics-scrcpy-server", "standalone_usb")]
        assert "hydraulics-server.jar(5678B)" in notes_by_key[("hydraulics-native-server", "standalone_usb")]
        assert "2w+5r ok=4/5 partial" in notes_by_key[("cradle+hydraulics", "focus_single_instance")]
        assert "20-iters mode=hydraulics_ipc" in notes_by_key[("cradle+hydraulics", "gui_session_refresh")]
        assert "2w+4r" in notes_by_key[("cradle+hydraulics", "gui_headless_check")]
        assert "2w+5r" in notes_by_key[("cradle+hydraulics", "mirror_usb_clean")]
        for r in rows:
            joined = "\t".join(r)
            assert not USER_PATH_RE.search(joined), joined
            assert not PRIVATE_IP_RE.search(joined), joined
            assert not UDID_RE.search(joined), joined

    print("bench_macos.py --self-test: PASS")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Live macOS paired benchmark suite for hydraulics & cradle")
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--ssh", default="", help="SSH host alias to run benchmark remotely (e.g. mac)")
    mode.add_argument("--local", action="store_true", help="Run directly on the current macOS machine")
    mode.add_argument("--self-test", action="store_true", help="Run offline safety and contract self-tests")
    ap.add_argument("--wave", default="w1")
    ap.add_argument("--hydraulics-commit", default="")
    ap.add_argument("--cradle-commit", default="")
    ap.add_argument("--cradle-baseline-commit", default="e6e3913")
    ap.add_argument("--scrcpy-bin", default="/opt/homebrew/bin/scrcpy")
    ap.add_argument("--hydraulics-bin", default="~/.local/bin/hydraulics")
    ap.add_argument("--scrcpy-server", default="", help="Explicit path to upstream scrcpy-server jar")
    ap.add_argument(
        "--native-server",
        "--blood-server-jar",
        dest="native_server",
        default="~/.local/share/hydraulics/hydraulics-server.jar",
        help="Explicit path to hydraulics-server.jar",
    )
    ap.add_argument("--cradle-bin", default="~/.local/bin/cradle")
    ap.add_argument("--cradle-gui-bin", default="~/.local/bin/cradle-gui")
    ap.add_argument("--cradle-dir", default="~/Development/fairly-certain/cradle")
    ap.add_argument("--warmup", type=int, default=1)
    ap.add_argument("--runs", type=int, default=3)
    ap.add_argument("--time-limit", type=int, default=3)
    ap.add_argument("--skip-standalone", action="store_true")
    ap.add_argument("--skip-cradle", action="store_true")
    ap.add_argument("--record", action="store_true", help="Append rows to harness/benchmarks/macos-history.tsv")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()

    if not args.hydraulics_commit and not args.local:
        git_dir = HYD_DIR / ".git"
        if git_dir.exists():
            args.hydraulics_commit = subprocess.check_output(
                ["git", "-C", str(HYD_DIR), "rev-parse", "--short", "HEAD"],
                text=True,
            ).strip()

    if args.ssh:
        payload = run_remote_ssh(args)
        rows = build_tsv_rows(payload)
        print_summary(rows)
        if args.record:
            append_tsv(rows)
            print(f"Appended {len(rows)} rows to macos-history.tsv", file=sys.stderr)
        return 0

    if sys.platform != "darwin":
        print("ERROR: bench_macos.py must run on macOS or with --ssh mac", file=sys.stderr)
        return 2

    payload = run_local(args)
    if args.local:
        print(RESULT_MARKER + json.dumps(payload, separators=(",", ":")))
        return 0

    rows = build_tsv_rows(payload)
    print_summary(rows)
    if args.record:
        append_tsv(rows)
        print(f"Appended {len(rows)} rows to macos-history.tsv", file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
