#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Repeatable benchmark harness for Hydraulics v2 agent RPCs and daemon warm/cold startup."""

from __future__ import annotations

import argparse
import json
import os
import re
import statistics
import subprocess
import sys
import tempfile
import time
import xml.etree.ElementTree as ET
from typing import Callable

PNG_MAGIC = b"\x89PNG\r\n\x1a\n"
HOME_PATH_RE = re.compile(r"/(?:home|Users)/[^\s'\":]+")


def percentile(samples: list[float], pct: float) -> float:
    ordered = sorted(samples)
    if not ordered:
        return 0.0
    idx = min(len(ordered) - 1, int(len(ordered) * pct))
    return ordered[idx]


def sanitise_text(raw: str, serial: str) -> str:
    clean = raw.strip().replace("\r", " ").replace("\n", " ")
    if serial:
        clean = clean.replace(serial, "<serial>")
    clean = HOME_PATH_RE.sub("<path>", clean)
    return clean[:180]


def validate_png(path: str) -> str | None:
    if not os.path.isfile(path):
        return "screenshot file was not created"
    size = os.path.getsize(path)
    if size < len(PNG_MAGIC) + 16:
        return f"screenshot file too small ({size} bytes)"
    with open(path, "rb") as f:
        hdr = f.read(len(PNG_MAGIC))
    if hdr != PNG_MAGIC:
        return "screenshot file missing PNG header"
    return None


def validate_cradle_json(stdout: str, expected_action: str) -> str | None:
    text = stdout.strip()
    if not text:
        return "empty JSON stdout"
    try:
        obj = json.loads(text)
    except json.JSONDecodeError as exc:
        return f"invalid JSON stdout ({exc.msg})"
    if not isinstance(obj, dict) or obj.get("ok") is not True:
        return "cradle JSON response missing ok=true"
    if obj.get("action") != expected_action:
        return f"unexpected action {obj.get('action')!r} (expected {expected_action!r})"
    return None


UIAUTOMATOR_STATUS_RE = re.compile(r"\r?\n?UI hier(?:chary|archy) dumped to: [^\r\n]*\s*$")


def validate_uiautomator(stdout: str) -> str | None:
    xml_body = UIAUTOMATOR_STATUS_RE.sub("", stdout).strip()
    if not xml_body:
        return "uiautomator dump output is empty"
    try:
        root = ET.fromstring(xml_body)
    except ET.ParseError as exc:
        return f"uiautomator XML parse error: {exc}"
    if root.tag != "hierarchy":
        return f"unexpected uiautomator XML root tag: {root.tag}"
    return None


def run_timed(
    name: str,
    cmd: list[str],
    serial: str,
    warm: int,
    runs: int,
    validator: Callable[[str], str | None] | None = None,
    pre_run: Callable[[], None] | None = None,
    timeout_s: float = 20.0,
) -> tuple[float, float] | None:
    times: list[float] = []
    for i in range(warm + runs):
        if pre_run is not None:
            pre_run()
        t0 = time.monotonic()
        try:
            res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=timeout_s)
        except subprocess.TimeoutExpired:
            sys.stderr.write(f"[bench_v2_rpc] {name} timed out after {timeout_s:.1f}s\n")
            return None
        except OSError as exc:
            sys.stderr.write(f"[bench_v2_rpc] {name} exec failed: {sanitise_text(str(exc), serial)}\n")
            return None
        dt_ms = (time.monotonic() - t0) * 1000.0
        if res.returncode != 0:
            err = sanitise_text(res.stderr or res.stdout, serial)
            sys.stderr.write(f"[bench_v2_rpc] {name} failed rc={res.returncode}: {err}\n")
            return None
        if validator is not None:
            v_err = validator(res.stdout)
            if v_err is not None:
                sys.stderr.write(f"[bench_v2_rpc] {name} validation failed: {sanitise_text(v_err, serial)}\n")
                return None
        if i >= warm:
            times.append(dt_ms)
    med = statistics.median(times)
    p95 = percentile(times, 0.95)
    print(f"{name}\tmedian_ms={med:.2f}\tp95_ms={p95:.2f}\tsamples={[round(x, 1) for x in times]}")
    return (med, p95)


def main() -> int:
    ap = argparse.ArgumentParser(description="Benchmark Android shot, UI dump, open, and input RPCs.")
    ap.add_argument("--serial", required=True, help="Target ADB serial")
    ap.add_argument("--route", default="", help="Optional cradle --route filter")
    ap.add_argument("--read-only", action="store_true", help="Run read-only benchmarks only (safe for personal phones)")
    ap.add_argument("--warm", type=int, default=1)
    ap.add_argument("--runs", type=int, default=5)
    ap.add_argument("--cradle-bin", default="cradle")
    ap.add_argument("--adb-bin", default="adb")
    args = ap.parse_args()

    if args.warm < 0 or args.runs < 1:
        sys.stderr.write("[bench_v2_rpc] invalid --warm/--runs\n")
        return 2

    route_args = ["--route", args.route] if args.route else []
    failures = 0
    with tempfile.TemporaryDirectory(prefix="hyd-v2-rpc-") as tmp:
        shot_png = os.path.join(tmp, "shot.png")

        def reset_shot() -> None:
            if os.path.exists(shot_png):
                os.unlink(shot_png)

        def check_shot(stdout: str) -> str | None:
            err = validate_cradle_json(stdout, "shot")
            if err is not None:
                return err
            return validate_png(shot_png)

        if run_timed(
            "cradle_shot",
            [args.cradle_bin, "shot", args.serial, *route_args, "--out", shot_png, "--json"],
            args.serial,
            args.warm,
            args.runs,
            validator=check_shot,
            pre_run=reset_shot,
        ) is None:
            failures += 1

        if not args.route:
            if run_timed(
                "adb_uiautomator",
                [args.adb_bin, "-s", args.serial, "exec-out", "uiautomator", "dump", "/dev/tty"],
                args.serial,
                args.warm,
                args.runs,
                validator=validate_uiautomator,
            ) is None:
                failures += 1

        if not args.read_only:
            if run_timed(
                "cradle_open",
                [args.cradle_bin, "open", args.serial, *route_args, "https://example.com", "--json"],
                args.serial,
                args.warm,
                args.runs,
                validator=lambda out: validate_cradle_json(out, "open"),
            ) is None:
                failures += 1
            if not args.route:
                if run_timed(
                    "adb_input_tap",
                    [args.adb_bin, "-s", args.serial, "shell", "input", "tap", "500", "500"],
                    args.serial,
                    args.warm,
                    args.runs,
                ) is None:
                    failures += 1
                if run_timed(
                    "adb_input_key_back",
                    [args.adb_bin, "-s", args.serial, "shell", "input", "keyevent", "4"],
                    args.serial,
                    args.warm,
                    args.runs,
                ) is None:
                    failures += 1

    return 0 if failures == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
