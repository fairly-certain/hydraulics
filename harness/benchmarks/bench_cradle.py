#!/usr/bin/env python3
"""
Phase 7 comparative benchmark harness for `fairly-certain/cradle`:
measures `cradle + scrcpy v3.3.4`, `cradle + scrcpy v5.2`,
`cradle + hydraulics (initial)`, and `cradle + hydraulics (hill-climbed)`
under identical conditions on the same machine.

Privacy note: never prints or writes personal device serials or LAN IPs into
TSV logs or stdout summaries.
"""
from __future__ import annotations

import argparse
import json
import os
import pty
import select
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any

CLK_TCK = os.sysconf(os.sysconf_names["SC_CLK_TCK"])
HYD_DIR = Path(__file__).resolve().parents[2]
CRADLE_DIR = Path(os.environ.get("CRADLE_DIR") or (HYD_DIR.parent / "cradle"))
HISTORY_TSV = HYD_DIR / "harness/benchmarks/cradle-history.tsv"
TAP_SRC = HYD_DIR / "harness/benchmarks/bench_exec_tap.c"
TAP_BIN = HYD_DIR / "harness/benchmarks/build/bench_exec_tap"

SCRCPY_334 = Path.home() / ".local/bin/scrcpy"
SCRCPY_52 = HYD_DIR / "upstream/prebuilt/scrcpy-linux-x86_64-v5.2/scrcpy"
SCRCPY_52_SRV = HYD_DIR / "upstream/prebuilt/scrcpy-linux-x86_64-v5.2/scrcpy-server"
HYDRAULICS_BIN = Path.home() / ".local/bin/hydraulics"


def ensure_tap_compiled() -> Path:
    TAP_BIN.parent.mkdir(parents=True, exist_ok=True)
    if not TAP_BIN.exists() or TAP_BIN.stat().st_mtime < TAP_SRC.stat().st_mtime:
        subprocess.check_call(["cc", "-O2", "-Wall", "-Wextra", str(TAP_SRC), "-o", str(TAP_BIN)])
    return TAP_BIN


def read_proc_cpu_ms(pid: int) -> float | None:
    try:
        raw = Path(f"/proc/{pid}/stat").read_text()
        rparen = raw.rfind(")")
        if rparen < 0:
            return None
        fields = raw[rparen + 2 :].split()
        utime = int(fields[11])
        stime = int(fields[12])
        return (utime + stime) * 1000.0 / CLK_TCK
    except (FileNotFoundError, ProcessLookupError, ValueError, IndexError):
        return None


def read_proc_rss_mib(pid: int) -> tuple[float | None, float | None]:
    rss_kb = None
    hwm_kb = None
    try:
        for line in Path(f"/proc/{pid}/status").read_text().splitlines():
            if line.startswith("VmRSS:"):
                rss_kb = int(line.split()[1])
            elif line.startswith("VmHWM:"):
                hwm_kb = int(line.split()[1])
    except (FileNotFoundError, ProcessLookupError, ValueError):
        return None, None
    return (
        rss_kb / 1024.0 if rss_kb is not None else None,
        hwm_kb / 1024.0 if hwm_kb is not None else None,
    )


def kill_pid_and_group(pid: int) -> None:
    if pid <= 1:
        return
    try:
        pgid = os.getpgid(pid)
        os.killpg(pgid, signal.SIGTERM)
    except (ProcessLookupError, PermissionError):
        try:
            os.kill(pid, signal.SIGTERM)
        except ProcessLookupError:
            return
    deadline = time.monotonic() + 2.0
    while time.monotonic() < deadline:
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return
        time.sleep(0.05)
    try:
        pgid = os.getpgid(pid)
        os.killpg(pgid, signal.SIGKILL)
    except (ProcessLookupError, PermissionError):
        try:
            os.kill(pid, signal.SIGKILL)
        except ProcessLookupError:
            pass


def parse_tap_meta(meta_path: Path) -> list[dict[str, Any]]:
    out = []
    if not meta_path.exists():
        return out
    for line in meta_path.read_text().splitlines():
        parts = line.split()
        if not parts or parts[0] != "exec":
            continue
        rec: dict[str, Any] = {}
        for tok in parts[1:]:
            if "=" in tok:
                k, v = tok.split("=", 1)
                rec[k] = int(v) if k in ("pid", "mono_ns") else v
        out.append(rec)
    return out


def make_tap_dir(tool_name: str, real_bin: Path, extra_args: str, tty_path: str, meta_path: Path, env: dict[str, str]) -> Path:
    tap = ensure_tap_compiled()
    d = Path(tempfile.mkdtemp(prefix=f"cradle_tap_{tool_name}_"))
    shutil.copy2(tap, d / tool_name)
    env["PATH"] = f"{d}:{env.get('PATH', '')}"
    env["CRADLE_BENCH_TARGET"] = str(real_bin)
    env["CRADLE_BENCH_TTY"] = tty_path
    env["CRADLE_BENCH_META"] = str(meta_path)
    if extra_args:
        env["CRADLE_BENCH_EXTRA_ARGS"] = extra_args
    else:
        env.pop("CRADLE_BENCH_EXTRA_ARGS", None)
    return d


def write_temp_config(peers: list[str], enable_sw: bool, mirror_args: list[str], use_hydraulics_key: bool) -> Path:
    fd, path_s = tempfile.mkstemp(prefix="cradle_bench_cfg_", suffix=".toml")
    os.close(fd)
    key = "hydraulics_args" if use_hydraulics_key else "scrcpy_args"
    peers_toml = "[" + ", ".join(f'"{p}"' for p in peers) + "]"
    args_toml = "[" + ", ".join(f'"{a}"' for a in mirror_args) + "]"
    content = (
        f"peers = {peers_toml}\n"
        f"wireless = []\n"
        f"peer_timeout_ms = 3000\n"
        f"default_ports = [3000, 8081]\n"
        f"{key} = {args_toml}\n"
        f"enable_sw = {'true' if enable_sw else 'false'}\n"
        f"enable_ios_pilot = false\n"
    )
    Path(path_s).write_text(content)
    return Path(path_s)


def run_mirror_once(
    cradle_bin: Path,
    target_query: str,
    tool_name: str,
    real_bin: Path,
    server_path: Path | None,
    cfg_path: Path,
    extra_args: str,
    steady_s: float = 3.0,
    timeout_s: float = 8.0,
    extra_cradle_args: list[str] | None = None,
) -> dict[str, Any]:
    m_fd, s_fd = pty.openpty()
    tty_path = os.ttyname(s_fd)
    meta_fd, meta_s = tempfile.mkstemp(prefix="cradle_bench_meta_", suffix=".log")
    os.close(meta_fd)
    meta_path = Path(meta_s)
    env = os.environ.copy()
    env["CRADLE_CONFIG"] = str(cfg_path)
    if server_path is not None:
        env["SCRCPY_SERVER_PATH"] = str(server_path)
    else:
        env.pop("SCRCPY_SERVER_PATH", None)
    tap_dir = make_tap_dir(tool_name, real_bin, extra_args, tty_path, meta_path, env)

    cmd = [str(cradle_bin), "mirror", target_query, "--json"]
    if extra_cradle_args:
        cmd.extend(extra_cradle_args)

    spawned_pid = 0
    proc: subprocess.CompletedProcess[str] | None = None
    try:
        t0_ns = time.monotonic_ns()
        proc = subprocess.run(cmd, env=env, capture_output=True, text=True)
        t_cradle_ns = time.monotonic_ns()
        cradle_ms = (t_cradle_ns - t0_ns) / 1e6

        exec_ms = None
        tex_ms = None
        ren_ms = None
        err_line = None
        buf = b""

        deadline = time.monotonic() + timeout_s
        tex_ts = None
        while time.monotonic() < deadline:
            recs = parse_tap_meta(meta_path)
            if recs and spawned_pid == 0:
                spawned_pid = recs[0]["pid"]
                exec_ms = (recs[0]["mono_ns"] - t0_ns) / 1e6

            r, _, _ = select.select([m_fd], [], [], 0.02)
            if r:
                try:
                    chunk = os.read(m_fd, 4096)
                    if chunk:
                        now_ns = time.monotonic_ns()
                        buf += chunk
                        text = buf.decode("utf-8", "replace")
                        if ren_ms is None and "INFO: Renderer:" in text:
                            ren_ms = (now_ns - t0_ns) / 1e6
                        if tex_ms is None and "INFO: Texture" in text:
                            tex_ms = (now_ns - t0_ns) / 1e6
                            tex_ts = time.monotonic()
                        if err_line is None and ("ERROR: Server connection failed" in text or "[hydraulics] error:" in text):
                            for l in text.splitlines():
                                if "ERROR:" in l or "[hydraulics] error:" in l:
                                    err_line = l.strip()
                                    break
                except OSError:
                    break

            if tex_ts is not None and (time.monotonic() - tex_ts) >= steady_s:
                break
            if spawned_pid > 0:
                try:
                    os.kill(spawned_pid, 0)
                except ProcessLookupError:
                    # Drain any remaining PTY bytes
                    while True:
                        r2, _, _ = select.select([m_fd], [], [], 0.05)
                        if not r2:
                            break
                        try:
                            c2 = os.read(m_fd, 4096)
                            if not c2:
                                break
                            buf += c2
                        except OSError:
                            break
                    break
            elif proc.returncode != 0:
                break

        cpu_ms = read_proc_cpu_ms(spawned_pid) if spawned_pid > 0 else None
        rss_mib, hwm_mib = read_proc_rss_mib(spawned_pid) if spawned_pid > 0 else (None, None)

        return {
            "cradle_rc": proc.returncode,
            "cradle_ms": cradle_ms,
            "exec_ms": exec_ms,
            "ren_ms": ren_ms,
            "first_frame_ms": tex_ms,
            "cpu_ms": cpu_ms,
            "rss_mib": rss_mib,
            "hwm_mib": hwm_mib,
            "error": err_line,
        }
    finally:
        if spawned_pid > 0:
            kill_pid_and_group(spawned_pid)
        if proc is not None and proc.stdout.strip():
            try:
                j = json.loads(proc.stdout.strip())
                msg = j.get("message", "")
                if "(pid " in msg:
                    w_pid = int(msg.split("(pid ", 1)[1].split(")", 1)[0])
                    if w_pid != spawned_pid:
                        kill_pid_and_group(w_pid)
            except Exception:
                pass
        os.close(m_fd)
        os.close(s_fd)
        shutil.rmtree(tap_dir, ignore_errors=True)
        meta_path.unlink(missing_ok=True)
        time.sleep(0.25)


def bench_focus_single_instance(
    cradle_bin: Path,
    target_query: str,
    tool_name: str,
    real_bin: Path,
    server_path: Path | None,
    cfg_path: Path,
    warmup: int = 1,
    runs: int = 5,
    extra_cradle_args: list[str] | None = None,
) -> dict[str, Any]:
    """Start one live mirror on emulator-5554, then time `cradle mirror emulator-5554 --json` focus calls."""
    env = os.environ.copy()
    env["CRADLE_CONFIG"] = str(cfg_path)
    if server_path is not None:
        env["SCRCPY_SERVER_PATH"] = str(server_path)
    else:
        env.pop("SCRCPY_SERVER_PATH", None)

    m_fd, s_fd = pty.openpty()
    live_cmd = [str(real_bin), "-s", target_query, "--stay-awake", "--no-audio", "--window-title", "cradle: focus-bench"]
    live = subprocess.Popen(live_cmd, env=env, stdin=subprocess.DEVNULL, stdout=s_fd, stderr=s_fd, start_new_session=True)
    os.close(s_fd)

    try:
        # Wait for first frame so session IPC socket & window are live
        t0 = time.monotonic()
        buf = b""
        ready = False
        while time.monotonic() - t0 < 8.0:
            r, _, _ = select.select([m_fd], [], [], 0.05)
            if r:
                try:
                    buf += os.read(m_fd, 4096)
                    if b"INFO: Texture" in buf:
                        ready = True
                        break
                except OSError:
                    break
            if live.poll() is not None:
                break

        times_ms: list[float] = []
        sample_msg = ""
        ok_count = 0
        activated_count = 0
        if ready:
            time.sleep(0.3)
            focus_cmd = [str(cradle_bin), "mirror", target_query, "--json"]
            if extra_cradle_args:
                focus_cmd.extend(extra_cradle_args)
            for i in range(warmup + runs):
                t_start = time.monotonic_ns()
                res = subprocess.run(focus_cmd, env=env, capture_output=True, text=True)
                dt_ms = (time.monotonic_ns() - t_start) / 1e6
                if i >= warmup:
                    times_ms.append(dt_ms)
                if res.returncode == 0 and res.stdout.strip():
                    try:
                        j = json.loads(res.stdout.strip())
                        sample_msg = j.get("message", "")
                        if j.get("ok") and ("focused" in sample_msg or "already running" in sample_msg):
                            if i >= warmup:
                                ok_count += 1
                                if "focused existing window" in sample_msg:
                                    activated_count += 1
                    except Exception:
                        pass

        return {
            "ready": ready,
            "ok_count": ok_count,
            "activated_count": activated_count,
            "runs": runs,
            "median_ms": statistics.median(times_ms) if times_ms else None,
            "min_ms": min(times_ms) if times_ms else None,
            "max_ms": max(times_ms) if times_ms else None,
            "sample_msg": sample_msg,
        }
    finally:
        kill_pid_and_group(live.pid)
        try:
            live.wait(timeout=2)
        except subprocess.TimeoutExpired:
            live.kill()
            live.wait()
        os.close(m_fd)
        time.sleep(0.25)


def bench_gui_session_refresh(
    cradle_gui_bin: Path,
    tool_mode: str,
    cfg_path: Path,
    iters: int = 50,
) -> dict[str, Any]:
    """
    Measures:
      1) Active-session query latency across `iters` iterations:
         - scrcpy mode: `ps -eo pid=,args=` (exact command run by active_scrcpy_serials)
         - hydraulics_ipc mode: `hydraulics --list-sessions --json`
         - hydraulics_fs mode: direct in-process read of $XDG_RUNTIME_DIR/hydraulics/sessions/*.json + /proc/<pid>/stat
      2) Full `cradle-gui --headless-check` wall time (1w + 5r) under clean config.
    """
    env = os.environ.copy()
    env["CRADLE_CONFIG"] = str(cfg_path)

    # Start one live mirror on emulator-5554 so session listing is non-empty!
    live_bin = HYDRAULICS_BIN if tool_mode.startswith("hydraulics") else SCRCPY_334
    m_fd, s_fd = pty.openpty()
    live = subprocess.Popen(
        [str(live_bin), "-s", "emulator-5554", "--no-audio", "--stay-awake"],
        env=env,
        stdin=subprocess.DEVNULL,
        stdout=s_fd,
        stderr=s_fd,
        start_new_session=True,
    )
    os.close(s_fd)
    try:
        t0 = time.monotonic()
        buf = b""
        while time.monotonic() - t0 < 8.0:
            r, _, _ = select.select([m_fd], [], [], 0.05)
            if r:
                try:
                    buf += os.read(m_fd, 4096)
                    if b"INFO: Texture" in buf:
                        break
                except OSError:
                    break
            if live.poll() is not None:
                break
        time.sleep(0.2)

        query_ms: list[float] = []
        if tool_mode == "scrcpy":
            for i in range(5 + iters):
                ts = time.monotonic_ns()
                r = subprocess.run(["ps", "-eo", "pid=,args="], capture_output=True, text=True)
                dt = (time.monotonic_ns() - ts) / 1e6
                assert r.returncode == 0
                if i >= 5:
                    query_ms.append(dt)
        elif tool_mode == "hydraulics_ipc":
            for i in range(5 + iters):
                ts = time.monotonic_ns()
                r = subprocess.run([str(HYDRAULICS_BIN), "--list-sessions", "--json"], capture_output=True, text=True)
                dt = (time.monotonic_ns() - ts) / 1e6
                assert r.returncode == 0
                if i >= 5:
                    query_ms.append(dt)
        elif tool_mode == "hydraulics_fs":
            sdir = Path(os.environ.get("XDG_RUNTIME_DIR") or str(Path.home() / ".cache")) / "hydraulics/sessions"
            for i in range(5 + iters):
                ts = time.monotonic_ns()
                found = []
                if sdir.exists():
                    for p in sdir.iterdir():
                        if p.name.startswith("session-") and p.name.endswith(".json"):
                            rec = json.loads(p.read_text())
                            if Path(f"/proc/{rec['pid']}/stat").exists():
                                found.append(rec["serial"])
                dt = (time.monotonic_ns() - ts) / 1e6
                if i >= 5:
                    query_ms.append(dt)

        gui_ms: list[float] = []
        if cradle_gui_bin.exists():
            for i in range(1 + 5):
                ts = time.monotonic_ns()
                r = subprocess.run([str(cradle_gui_bin), "--headless-check"], env=env, capture_output=True, text=True)
                dt = (time.monotonic_ns() - ts) / 1e6
                if r.returncode == 0 and i >= 1:
                    gui_ms.append(dt)

        return {
            "query_iters": iters,
            "query_p50_ms": statistics.median(query_ms) if query_ms else None,
            "query_p95_ms": sorted(query_ms)[int(0.95 * len(query_ms))] if query_ms else None,
            "query_total_ms": sum(query_ms) if query_ms else None,
            "gui_headless_p50_ms": statistics.median(gui_ms) if gui_ms else None,
        }
    finally:
        kill_pid_and_group(live.pid)
        try:
            live.wait(timeout=2)
        except subprocess.TimeoutExpired:
            live.kill()
            live.wait()
        os.close(m_fd)
        time.sleep(0.25)


def bench_multi_device_footprint(
    tool_name: str,
    real_bin: Path,
    server_path: Path | None,
    mac_serial: str,
    steady_s: float = 3.0,
) -> dict[str, Any]:
    """
    Runs 2 concurrent active mirrors:
      1. Local emulator-5554
      2. SSH-peer mac USB phone (--no-control --max-size=1280)
    For scrcpy, opens a dual SSH tunnel (-L adb + -L 27183 --force-adb-forward) because
    scrcpy fails on a single SSH ADB tunnel; for hydraulics, opens a single SSH ADB tunnel.
    Measures combined RSS MiB and combined CPU ms over steady_s seconds.
    """
    ctl = f"/tmp/ssh_ctl_multi_{os.getpid()}"
    adb_port = 15291
    ssh_cmd = [
        "ssh", "-M", "-S", ctl, "-f", "-N",
        "-o", "BatchMode=yes", "-o", "ExitOnForwardFailure=yes",
        "-L", f"{adb_port}:127.0.0.1:5037",
    ]
    if tool_name == "scrcpy":
        ssh_cmd.extend(["-L", "27183:127.0.0.1:27183"])
    ssh_cmd.append("mac")
    subprocess.check_call(ssh_cmd, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    procs = []
    mfds = []
    try:
        env_local = os.environ.copy()
        env_peer = os.environ.copy()
        env_peer["ADB_SERVER_SOCKET"] = f"tcp:127.0.0.1:{adb_port}"
        if server_path is not None:
            env_local["SCRCPY_SERVER_PATH"] = str(server_path)
            env_peer["SCRCPY_SERVER_PATH"] = str(server_path)
        else:
            env_local.pop("SCRCPY_SERVER_PATH", None)
            env_peer.pop("SCRCPY_SERVER_PATH", None)

        cmd1 = [str(real_bin), "-s", "emulator-5554", "--no-audio", "--stay-awake"]
        cmd2 = [str(real_bin), "-s", mac_serial, "--no-control", "--no-audio", "--max-size=1280"]
        if tool_name == "scrcpy":
            cmd2.extend(["--force-adb-forward", "--port=27183"])

        for cmd, env in [(cmd1, env_local), (cmd2, env_peer)]:
            m_fd, s_fd = pty.openpty()
            p = subprocess.Popen(cmd, env=env, stdin=subprocess.DEVNULL, stdout=s_fd, stderr=s_fd, start_new_session=True)
            os.close(s_fd)
            procs.append(p)
            mfds.append(m_fd)

        bufs = [b"", b""]
        ready = [False, False]
        t0 = time.monotonic()
        while time.monotonic() - t0 < 8.0 and not all(ready):
            r, _, _ = select.select(mfds, [], [], 0.05)
            for idx, fd in enumerate(mfds):
                if fd in r:
                    try:
                        chunk = os.read(fd, 4096)
                        if chunk:
                            bufs[idx] += chunk
                            if b"INFO: Texture" in bufs[idx]:
                                ready[idx] = True
                    except OSError:
                        pass

        if all(ready):
            c0 = [read_proc_cpu_ms(p.pid) or 0.0 for p in procs]
            time.sleep(steady_s)
            c1 = [read_proc_cpu_ms(p.pid) or 0.0 for p in procs]
            rss_vals = [read_proc_rss_mib(p.pid)[0] or 0.0 for p in procs]
            hwm_vals = [read_proc_rss_mib(p.pid)[1] or 0.0 for p in procs]
            return {
                "both_ready": True,
                "steady_cpu_ms_total": (c1[0] - c0[0]) + (c1[1] - c0[1]),
                "total_cpu_ms": c1[0] + c1[1],
                "rss_mib_total": sum(rss_vals),
                "hwm_mib_total": sum(hwm_vals),
                "rss_each": rss_vals,
            }
        return {"both_ready": False, "ready_flags": ready}
    finally:
        for p in procs:
            kill_pid_and_group(p.pid)
            try:
                p.wait(timeout=2)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait()
        for fd in mfds:
            os.close(fd)
        subprocess.run(["ssh", "-S", ctl, "-O", "exit", "mac"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(0.3)


def append_history(rows: list[tuple[str, str, str, str, str, str, str]]) -> None:
    HISTORY_TSV.parent.mkdir(parents=True, exist_ok=True)
    write_hdr = not HISTORY_TSV.exists() or HISTORY_TSV.stat().st_size == 0
    with HISTORY_TSV.open("a") as f:
        if write_hdr:
            f.write("timestamp\tvariant\tcradle_commit\tbenchmark\tmetric\tvalue\tnotes\n")
        for r in rows:
            f.write("\t".join(r) + "\n")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--variant", required=True, help="e.g. cradle+scrcpy-v3.3.4, cradle+scrcpy-v5.2, cradle+hydraulics-initial, cradle+hydraulics-hc1")
    ap.add_argument("--tool", choices=["scrcpy-v3.3.4", "scrcpy-v5.2", "hydraulics"], required=True)
    ap.add_argument("--query-mode", choices=["scrcpy", "hydraulics_ipc", "hydraulics_fs"], default=None)
    ap.add_argument("--runs", type=int, default=3)
    ap.add_argument("--warmup", type=int, default=1)
    ap.add_argument("--record", action="store_true", help="Append results to cradle-history.tsv")
    args = ap.parse_args()

    cradle_bin = CRADLE_DIR / "cradle"
    cradle_gui_bin = CRADLE_DIR / "cradle-gui"
    cradle_commit = subprocess.check_output(["git", "-C", str(CRADLE_DIR), "rev-parse", "--short", "HEAD"], text=True).strip()
    ts = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())

    if args.tool == "scrcpy-v3.3.4":
        tool_name, real_bin, srv = "scrcpy", SCRCPY_334, None
        use_hyd_key = False
        qmode = args.query_mode or "scrcpy"
    elif args.tool == "scrcpy-v5.2":
        tool_name, real_bin, srv = "scrcpy", SCRCPY_52, SCRCPY_52_SRV
        use_hyd_key = False
        qmode = args.query_mode or "scrcpy"
    else:
        tool_name, real_bin, srv = "hydraulics", HYDRAULICS_BIN, None
        use_hyd_key = True
        qmode = args.query_mode or "hydraulics_ipc"

    # Discover mac USB Android target slug & serial (never written to files/logs)
    mac_target_name = None
    mac_serial = None
    try:
        l_out = subprocess.check_output([str(cradle_bin), "list", "--peer", "mac", "--json"], text=True)
        ldata = json.loads(l_out)
        for t in ldata.get("targets", []):
            if t.get("peer") == "mac" and t.get("transport") == "usb" and t.get("platform") == "android" and t.get("state") == "ready":
                mac_target_name = t["name"]
                mac_serial = t["serial"]
                break
    except Exception as e:
        print(f"warn: mac peer discovery failed: {e}", file=sys.stderr)

    cfg_clean = write_temp_config([], False, ["--stay-awake"], use_hyd_key)
    cfg_full = write_temp_config(["mac"], True, ["--stay-awake"], use_hyd_key)
    # Physical mac phone test uses --no-control (which is mutually exclusive with --stay-awake
    # in both upstream scrcpy and hydraulics).
    cfg_peer = write_temp_config(["mac"], True, ["--no-control", "--no-audio", "--max-size=1280"], use_hyd_key)

    hyd_commit = subprocess.check_output(
        ["git", "-C", str(HYD_DIR), "rev-parse", "--short", "HEAD"], text=True
    ).strip()
    tsv_rows: list[tuple[str, str, str, str, str, str, str]] = []
    def add_row(bench: str, metric: str, val: str, notes: str) -> None:
        tsv_rows.append((ts, args.variant, f"{cradle_commit}+hyd@{hyd_commit}", bench, metric, val, notes))

    try:
        print(f"=== Benchmarking {args.variant} (cradle@{cradle_commit}, hyd@{hyd_commit}, tool={args.tool}, query_mode={qmode}) ===")

        # 1a. Local mirror launch-to-first-frame (clean local config)
        local_clean = []
        for i in range(args.warmup + args.runs):
            r = run_mirror_once(cradle_bin, "emulator-5554", tool_name, real_bin, srv, cfg_clean, "--no-audio", steady_s=3.0)
            if i >= args.warmup:
                local_clean.append(r)
        lc_ff = [x["first_frame_ms"] for x in local_clean if x["first_frame_ms"] is not None]
        lc_cradle = [x["cradle_ms"] for x in local_clean]
        lc_cpu = [x["cpu_ms"] for x in local_clean if x["cpu_ms"] is not None]
        lc_rss = [x["rss_mib"] for x in local_clean if x["rss_mib"] is not None]
        print(f"1a. local_clean (1w+{args.runs}r): first_frame={statistics.median(lc_ff):.1f}ms cradle={statistics.median(lc_cradle):.1f}ms cpu={statistics.median(lc_cpu):.1f}ms rss={statistics.median(lc_rss):.1f}MiB")
        add_row("mirror_local_clean", "first_frame_ms", f"{statistics.median(lc_ff):.2f}", f"1w+{args.runs}r,no-audio,emulator-5554")
        add_row("mirror_local_clean", "cradle_dispatch_ms", f"{statistics.median(lc_cradle):.2f}", f"1w+{args.runs}r")
        add_row("mirror_local_clean", "client_cpu_3s_ms", f"{statistics.median(lc_cpu):.2f}", f"1w+{args.runs}r,startup+3s-total")
        add_row("mirror_local_clean", "client_rss_mib", f"{statistics.median(lc_rss):.2f}", f"1w+{args.runs}r,startup+3s-total")

        # 1b. Local mirror launch-to-first-frame (real multi-peer config: peers=['mac'], enable_sw=true)
        local_full = []
        for i in range(args.warmup + args.runs):
            r = run_mirror_once(cradle_bin, "emulator-5554", tool_name, real_bin, srv, cfg_full, "--no-audio", steady_s=1.0)
            if i >= args.warmup:
                local_full.append(r)
        lf_ff = [x["first_frame_ms"] for x in local_full if x["first_frame_ms"] is not None]
        lf_cradle = [x["cradle_ms"] for x in local_full]
        print(f"1b. local_fullcfg (peers=[mac]+sw, 1w+{args.runs}r): first_frame={statistics.median(lf_ff):.1f}ms cradle={statistics.median(lf_cradle):.1f}ms")
        add_row("mirror_local_fullcfg", "first_frame_ms", f"{statistics.median(lf_ff):.2f}", f"1w+{args.runs}r,peers=[mac]+sw")
        add_row("mirror_local_fullcfg", "cradle_dispatch_ms", f"{statistics.median(lf_cradle):.2f}", f"1w+{args.runs}r,peers=[mac]+sw")

        # 2. Single-instance focus latency (clean config & full config)
        foc_clean = bench_focus_single_instance(cradle_bin, "emulator-5554", tool_name, real_bin, srv, cfg_clean, warmup=1, runs=5)
        foc_full = bench_focus_single_instance(cradle_bin, "emulator-5554", tool_name, real_bin, srv, cfg_full, warmup=1, runs=5)
        print(f"2. focus_single_instance: clean={foc_clean['median_ms']:.1f}ms (ok={foc_clean['ok_count']}/{foc_clean['runs']},act={foc_clean['activated_count']}/{foc_clean['runs']}), fullcfg={foc_full['median_ms']:.1f}ms msg={foc_clean['sample_msg']!r}")
        add_row("focus_single_instance", "clean_median_ms", f"{foc_clean['median_ms']:.2f}", f"1w+5r,ok={foc_clean['ok_count']}/{foc_clean['runs']},act={foc_clean['activated_count']}/{foc_clean['runs']}")
        add_row("focus_single_instance", "fullcfg_median_ms", f"{foc_full['median_ms']:.2f}", f"1w+5r,peers=[mac]+sw,act={foc_full['activated_count']}/{foc_full['runs']}")

        # 3. SSH-peer tunnelled mirror startup (mac USB phone, --no-control --no-audio --max-size=1280)
        if mac_target_name:
            peer_runs = []
            peer_extra = "" if use_hyd_key else "--no-control --no-audio --max-size=1280"
            for i in range(1 + args.runs):
                r = run_mirror_once(
                    cradle_bin, mac_target_name, tool_name, real_bin, srv, cfg_peer,
                    peer_extra, steady_s=1.0, timeout_s=8.0,
                )
                if i >= 1:
                    peer_runs.append(r)
            p_ff = [x["first_frame_ms"] for x in peer_runs if x["first_frame_ms"] is not None]
            p_exec = [x["exec_ms"] for x in peer_runs if x["exec_ms"] is not None]
            p_errs = [x["error"] for x in peer_runs if x["error"]]
            if p_ff:
                print(f"3. ssh_peer_mirror (1w+{args.runs}r): first_frame={statistics.median(p_ff):.1f}ms exec={statistics.median(p_exec):.1f}ms")
                add_row("mirror_ssh_peer", "first_frame_ms", f"{statistics.median(p_ff):.2f}", f"1w+{args.runs}r,mac-usb,576x1280,no-control")
                add_row("mirror_ssh_peer", "exec_ms", f"{statistics.median(p_exec):.2f}", f"1w+{args.runs}r,tunnel-ready+dispatch")
            else:
                err_tag = "server_connection_failed" if any("Server connection failed" in e for e in p_errs) else ("error" if p_errs else "timeout")
                print(f"3. ssh_peer_mirror: FAILED ({len(p_errs)}/{args.runs}), exec={statistics.median(p_exec) if p_exec else -1:.1f}ms, err_tag={err_tag}")
                add_row("mirror_ssh_peer", "first_frame_ms", "FAILED", f"single-ssh-tunnel:{err_tag}")
                if p_exec:
                    add_row("mirror_ssh_peer", "exec_ms", f"{statistics.median(p_exec):.2f}", "includes-sleep-0.6")

        # 4. cradle-gui active-session refresh latency & headless check
        gui_res = bench_gui_session_refresh(cradle_gui_bin, qmode, cfg_clean, iters=50)
        print(f"4. gui_session_refresh ({qmode}, 50 iters): p50={gui_res['query_p50_ms']:.3f}ms p95={gui_res['query_p95_ms']:.3f}ms total_50={gui_res['query_total_ms']:.2f}ms headless_gui={gui_res['gui_headless_p50_ms'] or -1:.1f}ms")
        add_row("gui_session_refresh", "query_p50_ms", f"{gui_res['query_p50_ms']:.4f}", f"50-iters,mode={qmode}")
        add_row("gui_session_refresh", "query_p95_ms", f"{gui_res['query_p95_ms']:.4f}", f"50-iters,mode={qmode}")
        add_row("gui_session_refresh", "query_50x_total_ms", f"{gui_res['query_total_ms']:.2f}", f"50-iters,mode={qmode}")
        if gui_res["gui_headless_p50_ms"] is not None:
            add_row("gui_headless_check", "wall_p50_ms", f"{gui_res['gui_headless_p50_ms']:.2f}", "1w+5r,clean-cfg")

        # 5. Multi-device concurrent footprint (2 active devices: emulator-5554 + mac USB phone)
        if mac_serial:
            multi = bench_multi_device_footprint(tool_name, real_bin, srv, mac_serial, steady_s=3.0)
            if multi.get("both_ready"):
                print(f"5. multi_device_2x (3s steady): steady_cpu={multi['steady_cpu_ms_total']:.1f}ms total_cpu={multi['total_cpu_ms']:.1f}ms total_rss={multi['rss_mib_total']:.1f}MiB total_hwm={multi['hwm_mib_total']:.1f}MiB")
                add_row("multi_device_2x", "steady_cpu_3s_ms", f"{multi['steady_cpu_ms_total']:.2f}", "2-devices:emu+mac-usb,3s")
                add_row("multi_device_2x", "total_cpu_ms", f"{multi['total_cpu_ms']:.2f}", "2-devices:emu+mac-usb,startup+3s")
                add_row("multi_device_2x", "total_rss_mib", f"{multi['rss_mib_total']:.2f}", "2-devices:emu+mac-usb")
                add_row("multi_device_2x", "total_hwm_mib", f"{multi['hwm_mib_total']:.2f}", "2-devices:emu+mac-usb")
            else:
                print(f"5. multi_device_2x: FAILED ready_flags={multi.get('ready_flags')}")
                add_row("multi_device_2x", "total_rss_mib", "FAILED", str(multi.get("ready_flags")))

        if args.record:
            append_history(tsv_rows)
            print(f"Appended {len(tsv_rows)} rows to {HISTORY_TSV}")
    finally:
        cfg_clean.unlink(missing_ok=True)
        cfg_full.unlink(missing_ok=True)
        cfg_peer.unlink(missing_ok=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
