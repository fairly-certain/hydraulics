#!/usr/bin/env python3
"""Shift-left contract and hygiene guard for hydraulics.

Checks:
  1. JNI parameter contract sync across exports.blood, hyd_jni_bridge.c, and NativeBridge.java.
  2. Clean Linux/macOS C11 header hygiene without vendored sysroot_inc/.
  3. Tracked file privacy hygiene (no personal home paths or RFC 6598 CGNAT/Tailscale IPs).
"""

from __future__ import annotations

import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent

# Canonical slot-to-expression tokens tying NativeBridge.java P_*/S_* names to exports.blood.
EXPECTED_INT_FIELD_HINTS: dict[str, str] = {
    "P_SCID": "options.scid",
    "P_TUNNEL_FORWARD": "options.tunnel_forward",
    "P_VIDEO": "options.video",
    "P_AUDIO": "options.audio",
    "P_CONTROL": "options.control",
    "P_VIDEO_CODEC_ID": "options.video_codec.id()",
    "P_AUDIO_CODEC_ID": "options.audio_codec.id()",
    "P_MAX_SIZE": "options.max_size",
    "P_VIDEO_BIT_RATE": "options.video_bit_rate",
    "P_AUDIO_BIT_RATE": "options.audio_bit_rate",
    "P_MAX_FPS_MILLI": "options.max_fps",
    "P_DISPLAY_ID": "options.display_id",
    "P_SEND_DEVICE_META": "options.send_device_meta",
    "P_SEND_FRAME_META": "options.send_frame_meta",
    "P_SEND_DUMMY_BYTE": "options.send_dummy_byte",
    "P_SEND_STREAM_META": "options.send_stream_meta",
    "P_RAW_STREAM": "options.raw_stream",
    "P_CLEANUP": "options.cleanup",
    "P_POWER_OFF_ON_CLOSE": "options.power_off_on_close",
    "P_STAY_AWAKE": "options.stay_awake",
    "P_SHOW_TOUCHES": "options.show_touches",
    "P_CLIPBOARD_AUTOSYNC": "options.clipboard_autosync",
    "P_POWER_ON": "options.power_on",
    "P_LIST_FLAGS": "options.list_flags()",
    "P_VIDEO_SOURCE": "options.video_source",
    "P_AUDIO_DUP": "options.audio_dup",
    "P_MIN_SIZE_ALIGNMENT": "options.min_size_alignment",
    "P_ANGLE_MILLI": "options.angle",
    "P_CAPTURE_ORIENT_ORD": "co_ord",
    "P_CAPTURE_ORIENT_LOCKED": "co_locked",
    "P_CAPTURE_ORIENT_INITIAL": "co_initial",
    "P_DOWNSIZE_ON_ERROR": "options.downsize_on_error",
    "P_SCREEN_OFF_TIMEOUT": "options.screen_off_timeout",
    "P_VD_DESTROY_CONTENT": "options.vd_destroy_content",
    "P_VD_SYSTEM_DECORATIONS": "options.vd_system_decorations",
    "P_VD_DESKTOP_MODE": "options.vd_desktop_mode",
    "P_DISPLAY_IME_POLICY": "ime_policy",
    "P_CAMERA_FACING": "cam_facing",
    "P_CAMERA_FPS": "options.camera_fps",
    "P_CAMERA_HIGH_SPEED": "options.camera_high_speed",
    "P_CAMERA_TORCH": "options.camera_torch",
    "P_CAMERA_ZOOM_MILLI": "options.camera_zoom",
    "P_KEEP_ACTIVE": "options.keep_active",
    "P_IGNORE_VIDEO_ENCODER_CONSTRAINTS": "options.ignore_video_encoder_constraints",
    "P_FLEX_DISPLAY": "options.flex_display",
    "P_LOG_LEVEL": "options.log_level",
    "P_KEEP_JAR": "options.keep_jar",
}

EXPECTED_STR_FIELD_HINTS: dict[str, str] = {
    "S_VIDEO_ENCODER": "options.video_encoder",
    "S_AUDIO_ENCODER": "options.audio_encoder",
    "S_VIDEO_CODEC_OPTIONS": "options.video_codec_options_raw",
    "S_AUDIO_CODEC_OPTIONS": "options.audio_codec_options_raw",
    "S_CROP": "options.crop_raw",
    "S_NEW_DISPLAY": "options.new_display_raw",
    "S_VD_NAME": "options.vd_name",
    "S_AUDIO_SOURCE": "options.audio_source.to_name()",
    "S_CAMERA_ID": "options.camera_id",
    "S_CAMERA_SIZE": "options.camera_size_raw",
    "S_CAMERA_AR": "options.camera_ar_raw",
}


def check_jni_contract() -> list[str]:
    errors: list[str] = []
    exports_path = ROOT / "android/server/exports.blood"
    bridge_path = ROOT / "android/server/c/hyd_jni_bridge.c"
    java_path = ROOT / "android/java-shim/src/com/hydraulics/server/NativeBridge.java"

    exports_txt = exports_path.read_text(encoding="utf-8")
    bridge_txt = bridge_path.read_text(encoding="utf-8")
    java_txt = java_path.read_text(encoding="utf-8")

    # 1. Counts across all 3 files.
    m_exp = re.search(
        r"out_ints\.len\(\)\s*<\s*(\d+)\s*\|\|\s*out_str_offsets\.len\(\)\s*<\s*(\d+)\s*\|\|\s*out_str_lens\.len\(\)\s*<\s*(\d+)",
        exports_txt,
    )
    if not m_exp:
        errors.append("exports.blood: could not find out_ints/out_str_offsets/out_str_lens guard")
        return errors
    exp_int, exp_str_off, exp_str_len = (int(m_exp.group(1)), int(m_exp.group(2)), int(m_exp.group(3)))
    if exp_str_off != exp_str_len:
        errors.append(f"exports.blood: mismatched str guards ({exp_str_off} vs {exp_str_len})")

    m_c_int = re.search(r"#define\s+HYD_INT_PARAM_COUNT\s+(\d+)\b", bridge_txt)
    m_c_str = re.search(r"#define\s+HYD_STR_PARAM_COUNT\s+(\d+)\b", bridge_txt)
    if not m_c_int or not m_c_str:
        errors.append("hyd_jni_bridge.c: missing HYD_INT_PARAM_COUNT or HYD_STR_PARAM_COUNT")
        return errors
    c_int, c_str = int(m_c_int.group(1)), int(m_c_str.group(1))

    m_j_int = re.search(r"\bINT_PARAM_COUNT\s*=\s*(\d+)\b", java_txt)
    m_j_str = re.search(r"\bSTR_PARAM_COUNT\s*=\s*(\d+)\b", java_txt)
    if not m_j_int or not m_j_str:
        errors.append("NativeBridge.java: missing INT_PARAM_COUNT or STR_PARAM_COUNT")
        return errors
    j_int, j_str = int(m_j_int.group(1)), int(m_j_str.group(1))

    if not (exp_int == c_int == j_int):
        errors.append(f"INT_PARAM_COUNT mismatch: exports={exp_int} c={c_int} java={j_int}")
    if not (exp_str_off == c_str == j_str):
        errors.append(f"STR_PARAM_COUNT mismatch: exports={exp_str_off} c={c_str} java={j_str}")

    # 2. Every P_* and S_* constant in NativeBridge.java (and any matching #define in C if added).
    j_p: dict[str, int] = {}
    j_s: dict[str, int] = {}
    for name, val in re.findall(r"\bstatic\s+final\s+int\s+(P_[A-Z0-9_]+|S_[A-Z0-9_]+)\s*=\s*(\d+)\b", java_txt):
        target = j_p if name.startswith("P_") else j_s
        if name in target:
            errors.append(f"NativeBridge.java: duplicate constant {name}")
        target[name] = int(val)
    for line in java_txt.splitlines():
        if "static final int " not in line:
            continue
        for name, val in re.findall(r"\b(P_[A-Z0-9_]+|S_[A-Z0-9_]+)\s*=\s*(\d+)\b", line):
            target = j_p if name.startswith("P_") else j_s
            if name in target and target[name] != int(val):
                errors.append(f"NativeBridge.java: conflicting value for {name}: {target[name]} vs {val}")
            target[name] = int(val)

    for label, mapping, count in (("P_*", j_p, j_int), ("S_*", j_s, j_str)):
        by_idx: dict[int, str] = {}
        for name, idx in mapping.items():
            if idx in by_idx:
                errors.append(f"NativeBridge.java: duplicate index {idx} for {by_idx[idx]} and {name}")
            by_idx[idx] = name
        expected_set = set(range(count))
        if set(by_idx.keys()) != expected_set:
            missing = sorted(expected_set - set(by_idx.keys()))
            extra = sorted(set(by_idx.keys()) - expected_set)
            errors.append(f"NativeBridge.java: {label} index mismatch missing={missing} extra={extra}")

    # Check any optional P_*/S_* defines in hyd_jni_bridge.c stay strictly synced with Java.
    for name, val in re.findall(r"#define\s+(?:HYD_)?(P_[A-Z0-9_]+|S_[A-Z0-9_]+)\s+(\d+)\b", bridge_txt):
        ref = j_p if name.startswith("P_") else j_s
        if name not in ref:
            errors.append(f"hyd_jni_bridge.c: constant {name}={val} absent from NativeBridge.java")
        elif ref[name] != int(val):
            errors.append(f"hyd_jni_bridge.c: {name}={val} disagrees with NativeBridge.java ({ref[name]})")

    # 3. Verify every slot assignment in exports.blood matches Java indices and field hints.
    exp_ints: dict[int, str] = {}
    for idx_s, rhs in re.findall(r"out_ints\[(\d+)\]\s*=\s*(.+)", exports_txt):
        idx = int(idx_s)
        if idx in exp_ints:
            errors.append(f"exports.blood: duplicate out_ints[{idx}] assignment")
        exp_ints[idx] = rhs.strip()

    exp_strs: dict[int, str] = {}
    for idx_s, rhs in re.findall(r"write_packed_str\((\d+),\s*([^,]+),", exports_txt):
        idx = int(idx_s)
        if idx in exp_strs:
            errors.append(f"exports.blood: duplicate write_packed_str({idx}, ...)")
        exp_strs[idx] = rhs.strip()

    if set(exp_ints.keys()) != set(range(exp_int)):
        errors.append(
            f"exports.blood: out_ints indices mismatch "
            f"missing={sorted(set(range(exp_int)) - set(exp_ints.keys()))} "
            f"extra={sorted(set(exp_ints.keys()) - set(range(exp_int)))}"
        )
    if set(exp_strs.keys()) != set(range(exp_str_off)):
        errors.append(
            f"exports.blood: write_packed_str indices mismatch "
            f"missing={sorted(set(range(exp_str_off)) - set(exp_strs.keys()))} "
            f"extra={sorted(set(exp_strs.keys()) - set(range(exp_str_off)))}"
        )

    for name, idx in sorted(j_p.items(), key=lambda kv: kv[1]):
        hint = EXPECTED_INT_FIELD_HINTS.get(name)
        if hint is None:
            errors.append(f"check-contracts.py: missing EXPECTED_INT_FIELD_HINTS entry for {name}")
            continue
        rhs = exp_ints.get(idx, "")
        if not re.search(rf"(?<![A-Za-z0-9_.]){re.escape(hint)}(?![A-Za-z0-9_])", rhs):
            errors.append(f"JNI slot mismatch at P index {idx} ({name}): expected '{hint}' in '{rhs}'")

    for name, idx in sorted(j_s.items(), key=lambda kv: kv[1]):
        hint = EXPECTED_STR_FIELD_HINTS.get(name)
        if hint is None:
            errors.append(f"check-contracts.py: missing EXPECTED_STR_FIELD_HINTS entry for {name}")
            continue
        rhs = exp_strs.get(idx, "")
        if rhs != hint:
            errors.append(f"JNI slot mismatch at S index {idx} ({name}): expected '{hint}', got '{rhs}'")

    if not errors:
        print(f"[check-contracts] JNI sync OK (INT_PARAM_COUNT={j_int}, STR_PARAM_COUNT={j_str})")
    return errors


def check_header_hygiene() -> list[str]:
    errors: list[str] = []
    sources = ["pkg/media_native/c/hydraulics_vk_wl.c", "pkg/media_native/c/hydraulics_wl_csd.c"]
    missing = [s for s in sources if not (ROOT / s).is_file()]
    if missing:
        errors.append(f"header hygiene: missing C source(s): {', '.join(missing)}")
        return errors

    # Explicitly forbid gitignored wayland-protocols/ includes across all C sources.
    for c_file in sorted((ROOT / "pkg/media_native/c").glob("*.[ch]")):
        txt = c_file.read_text(encoding="utf-8", errors="ignore")
        for lineno, line in enumerate(txt.splitlines(), 1):
            if re.search(r'^\s*#\s*include\s+[<"]wayland-protocols/', line):
                errors.append(
                    f"header hygiene: {c_file.relative_to(ROOT)}:{lineno} includes gitignored wayland-protocols/ header"
                )
    if errors:
        return errors

    tmp_inc: tempfile.TemporaryDirectory[str] | None = None
    try:
        if sys.platform.startswith("linux"):
            compiler = shutil.which("gcc") or shutil.which("cc")
            if not compiler:
                return ["header hygiene: gcc/cc not found on Linux"]
            extra_inc: list[str] = []
            # On clean Ubuntu CI, libvulkan-dev and libavcodec-dev live under /usr/include.
            # On local dev machines without sudo dev packages, mirror only the exact CI-installed
            # header families from sysroot_inc (never wayland-protocols/).
            if not pathlib.Path("/usr/include/vulkan/vulkan.h").is_file():
                sysroot = ROOT / "pkg/media_native/c/sysroot_inc"
                if sysroot.is_dir():
                    tmp_inc = tempfile.TemporaryDirectory(prefix="hyd-ci-inc-")
                    allowed_dirs = (
                        "vulkan", "vk_video", "libavcodec", "libavformat", "libavutil",
                        "libswscale", "libswresample", "SDL3", "xkbcommon",
                        "pipewire-0.3", "spa-0.2", "opus", "libusb-1.0",
                    )
                    for name in allowed_dirs:
                        src = sysroot / name
                        if src.exists():
                            os.symlink(src, pathlib.Path(tmp_inc.name) / name)
                    for hdr in sysroot.glob("wayland-*.h"):
                        os.symlink(hdr, pathlib.Path(tmp_inc.name) / hdr.name)
                    extra_inc.append(f"-I{tmp_inc.name}")
                    label = "Linux CI-equivalent headers (excluding wayland-protocols/)"
                else:
                    label = "clean Linux headers (no sysroot_inc/)"
            else:
                label = "clean Linux system headers (no sysroot_inc/)"
            cmd = [
                compiler,
                "-std=c11",
                "-D_GNU_SOURCE",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-Ipkg/media_native/c",
                "-Ipkg/media_native/c/protocols",
                "-I/usr/include/pipewire-0.3",
                "-I/usr/include/spa-0.2",
                *extra_inc,
                "-fsyntax-only",
                *sources,
            ]
        else:
            compiler = shutil.which("clang") or shutil.which("cc")
            if not compiler:
                return ["header hygiene: clang/cc not found"]
            extra_inc = []
            for d in ("/opt/homebrew/include", "/usr/local/include"):
                if pathlib.Path(d).is_dir():
                    extra_inc.append(f"-I{d}")
            cmd = [
                compiler,
                "-std=c11",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-Ipkg/media_native/c",
                *extra_inc,
                "-fsyntax-only",
                *sources,
            ]
            label = "non-Linux stub headers"

        proc = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
        if proc.returncode != 0:
            detail = (proc.stderr or proc.stdout).strip()
            errors.append(f"header hygiene failed ({label}):\n{detail}")
        else:
            print(f"[check-contracts] C header hygiene OK ({label})")
        return errors
    finally:
        if tmp_inc is not None:
            tmp_inc.cleanup()


def check_privacy_hygiene() -> list[str]:
    errors: list[str] = []
    proc = subprocess.run(["git", "ls-files", "-z"], cwd=ROOT, capture_output=True)
    if proc.returncode != 0:
        detail = proc.stderr.decode("utf-8", errors="replace").strip()
        return [f"privacy hygiene: git ls-files failed: {detail}"]

    forbidden_paths = (
        "/home/" + "micheal",
        "/Users/" + "micheal",
    )
    tailscale_re = re.compile(
        r"\b100\.(?:6[4-9]|[7-9]\d|1[01]\d|12[0-7])\.(?:25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)\.(?:25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)\b"
    )

    scanned = 0
    for raw_rel in proc.stdout.split(b"\x00"):
        if not raw_rel:
            continue
        rel = raw_rel.decode("utf-8", errors="surrogateescape")
        if rel.startswith("upstream/"):
            continue
        path = ROOT / rel
        if not path.is_file():
            continue
        data = path.read_bytes()
        if b"\x00" in data:
            continue
        text = data.decode("utf-8", errors="ignore")
        scanned += 1
        for lineno, line in enumerate(text.splitlines(), 1):
            for pat in forbidden_paths:
                if pat in line:
                    errors.append(f"privacy leak in {rel}:{lineno}: contains '{pat}'")
            m_ts = tailscale_re.search(line)
            if m_ts:
                errors.append(f"privacy leak in {rel}:{lineno}: contains Tailscale IP '{m_ts.group(0)}'")

    if not errors:
        print(f"[check-contracts] Privacy hygiene OK ({scanned} tracked text files scanned)")
    return errors


def main() -> int:
    all_errors: list[str] = []
    all_errors.extend(check_jni_contract())
    all_errors.extend(check_header_hygiene())
    all_errors.extend(check_privacy_hygiene())
    if all_errors:
        for err in all_errors:
            print(f"[check-contracts] ERROR: {err}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
