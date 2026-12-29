#!/usr/bin/env python3
"""Shift-left contract and hygiene guard for hydraulics.

Checks:
  1. JNI parameter contract sync across exports.blood, hyd_jni_bridge.c, and NativeBridge.java.
  2. HYD1 wire protocol constant sync across hyd1.blood, hyd_hyd1.h, and ShimLogic.java.
  3. Clean Linux/macOS C11 header hygiene without vendored sysroot_inc/.
  4. Tracked file privacy hygiene (no personal home paths or RFC 6598 CGNAT/Tailscale IPs).
  5. No legacy com.genymobile.scrcpy entry point or reference in android/java-shim/.
"""

from __future__ import annotations

import argparse
import hashlib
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

    for label, mapping, hints in (
        ("P_*", j_p, EXPECTED_INT_FIELD_HINTS),
        ("S_*", j_s, EXPECTED_STR_FIELD_HINTS),
    ):
        stale = sorted(set(hints.keys()) - set(mapping.keys()))
        if stale:
            errors.append(f"check-contracts.py: stale {label} hints not in NativeBridge.java: {stale}")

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


# Canonical HYD1 constants locked across pkg/proto/hyd1.blood, android/server/c/hyd_hyd1.h,
# and android/java-shim/src/com/hydraulics/server/ShimLogic.java.
# Maps canonical_name -> (blood_name, c_name, java_name).
HYD1_SHARED_CONST_NAMES: dict[str, tuple[str, str, str]] = {
    # Core framing & limits
    "HYD1_MAGIC": ("HYD1_MAGIC", "HYD1_MAGIC", "HYD1_MAGIC"),
    "HYD1_PROTO_VERSION": ("HYD1_PROTO_VERSION", "HYD1_PROTO_VERSION", "HYD1_PROTO_VERSION"),
    "HYD1_FRAME_HEADER_LEN": ("HYD1_FRAME_HEADER_LEN", "HYD1_FRAME_HEADER_LEN", "HYD1_FRAME_HEADER_LEN"),
    "HYD1_AUTH_TOKEN_LEN": ("HYD1_AUTH_TOKEN_LEN", "HYD1_AUTH_TOKEN_LEN", "HYD1_AUTH_TOKEN_LEN"),
    "HYD1_MAX_PAYLOAD_LEN": ("HYD1_MAX_PAYLOAD_LEN", "HYD1_MAX_PAYLOAD_LEN", "HYD1_MAX_PAYLOAD_LEN"),
    "HYD1_MAX_CTRL_LEN": ("HYD1_MAX_CTRL_LEN", "HYD1_MAX_CTRL_LEN", "HYD1_MAX_CTRL_LEN"),
    # 13 Frame types
    "HYD1_FRAME_CLIENT_HELLO": ("HYD1_FRAME_CLIENT_HELLO", "HYD1_FRAME_CLIENT_HELLO", "HYD1_FRAME_CLIENT_HELLO"),
    "HYD1_FRAME_SERVER_HELLO": ("HYD1_FRAME_SERVER_HELLO", "HYD1_FRAME_SERVER_HELLO", "HYD1_FRAME_SERVER_HELLO"),
    "HYD1_FRAME_ERROR": ("HYD1_FRAME_ERROR", "HYD1_FRAME_ERROR", "HYD1_FRAME_ERROR"),
    "HYD1_FRAME_VIDEO": ("HYD1_FRAME_VIDEO", "HYD1_FRAME_VIDEO", "HYD1_FRAME_VIDEO"),
    "HYD1_FRAME_AUDIO": ("HYD1_FRAME_AUDIO", "HYD1_FRAME_AUDIO", "HYD1_FRAME_AUDIO"),
    "HYD1_FRAME_CONTROL": ("HYD1_FRAME_CONTROL", "HYD1_FRAME_CONTROL", "HYD1_FRAME_CONTROL"),
    "HYD1_FRAME_DEVICE_MSG": ("HYD1_FRAME_DEVICE_MSG", "HYD1_FRAME_DEVICE_MSG", "HYD1_FRAME_DEVICE_MSG"),
    "HYD1_FRAME_EVENT": ("HYD1_FRAME_EVENT", "HYD1_FRAME_EVENT", "HYD1_FRAME_EVENT"),
    "HYD1_FRAME_STREAM_CTRL": ("HYD1_FRAME_STREAM_CTRL", "HYD1_FRAME_STREAM_CTRL", "HYD1_FRAME_STREAM_CTRL"),
    "HYD1_FRAME_PING": ("HYD1_FRAME_PING", "HYD1_FRAME_PING", "HYD1_FRAME_PING"),
    "HYD1_FRAME_PONG": ("HYD1_FRAME_PONG", "HYD1_FRAME_PONG", "HYD1_FRAME_PONG"),
    "HYD1_FRAME_RPC_REQ": ("HYD1_FRAME_RPC_REQ", "HYD1_FRAME_RPC_REQ", "HYD1_FRAME_RPC_REQ"),
    "HYD1_FRAME_RPC_RESP": ("HYD1_FRAME_RPC_RESP", "HYD1_FRAME_RPC_RESP", "HYD1_FRAME_RPC_RESP"),
    # 4 Stream IDs (Blood appends _ID)
    "HYD1_STREAM_CTRL": ("HYD1_STREAM_CTRL_ID", "HYD1_STREAM_CTRL", "HYD1_STREAM_CTRL"),
    "HYD1_STREAM_VIDEO": ("HYD1_STREAM_VIDEO_ID", "HYD1_STREAM_VIDEO", "HYD1_STREAM_VIDEO"),
    "HYD1_STREAM_AUDIO": ("HYD1_STREAM_AUDIO_ID", "HYD1_STREAM_AUDIO", "HYD1_STREAM_AUDIO"),
    "HYD1_STREAM_RPC_MIN": ("HYD1_STREAM_RPC_MIN_ID", "HYD1_STREAM_RPC_MIN", "HYD1_STREAM_RPC_MIN"),
    # 3 Flags
    "HYD1_FLAG_CONFIG": ("HYD1_FLAG_CONFIG", "HYD1_FLAG_CONFIG", "HYD1_FLAG_CONFIG"),
    "HYD1_FLAG_KEY_FRAME": ("HYD1_FLAG_KEY_FRAME", "HYD1_FLAG_KEY_FRAME", "HYD1_FLAG_KEY_FRAME"),
    "HYD1_FLAG_SESSION_RESET": ("HYD1_FLAG_SESSION_RESET", "HYD1_FLAG_SESSION_RESET", "HYD1_FLAG_SESSION_RESET"),
    # 8 Error codes
    "HYD1_ERR_AUTH_FAILED": ("HYD1_ERR_AUTH_FAILED", "HYD1_ERR_AUTH_FAILED", "HYD1_ERR_AUTH_FAILED"),
    "HYD1_ERR_UNSUP_VERSION": ("HYD1_ERR_UNSUP_VERSION", "HYD1_ERR_UNSUP_VERSION", "HYD1_ERR_UNSUP_VERSION"),
    "HYD1_ERR_INVALID_CONFIG": ("HYD1_ERR_INVALID_CONFIG", "HYD1_ERR_INVALID_CONFIG", "HYD1_ERR_INVALID_CONFIG"),
    "HYD1_ERR_ENCODER_FAILED": ("HYD1_ERR_ENCODER_FAILED", "HYD1_ERR_ENCODER_FAILED", "HYD1_ERR_ENCODER_FAILED"),
    "HYD1_ERR_DISPLAY_GONE": ("HYD1_ERR_DISPLAY_GONE", "HYD1_ERR_DISPLAY_GONE", "HYD1_ERR_DISPLAY_GONE"),
    "HYD1_ERR_BUSY": ("HYD1_ERR_BUSY", "HYD1_ERR_BUSY", "HYD1_ERR_BUSY"),
    "HYD1_ERR_RPC_FAILED": ("HYD1_ERR_RPC_FAILED", "HYD1_ERR_RPC_FAILED", "HYD1_ERR_RPC_FAILED"),
    "HYD1_ERR_INTERNAL": ("HYD1_ERR_INTERNAL", "HYD1_ERR_INTERNAL", "HYD1_ERR_INTERNAL"),
    # 6 Stream control actions
    "HYD1_SCTRL_SET_BITRATE": ("HYD1_SCTRL_SET_BITRATE", "HYD1_SCTRL_SET_BITRATE", "HYD1_SCTRL_SET_BITRATE"),
    "HYD1_SCTRL_SET_MAX_FPS": ("HYD1_SCTRL_SET_MAX_FPS", "HYD1_SCTRL_SET_MAX_FPS", "HYD1_SCTRL_SET_MAX_FPS"),
    "HYD1_SCTRL_REQUEST_KEYFRAME": ("HYD1_SCTRL_REQUEST_KEYFRAME", "HYD1_SCTRL_REQUEST_KEYFRAME", "HYD1_SCTRL_REQUEST_KEYFRAME"),
    "HYD1_SCTRL_PAUSE_STREAM": ("HYD1_SCTRL_PAUSE_STREAM", "HYD1_SCTRL_PAUSE_STREAM", "HYD1_SCTRL_PAUSE_STREAM"),
    "HYD1_SCTRL_RESUME_STREAM": ("HYD1_SCTRL_RESUME_STREAM", "HYD1_SCTRL_RESUME_STREAM", "HYD1_SCTRL_RESUME_STREAM"),
    "HYD1_SCTRL_SWITCH_DISPLAY": ("HYD1_SCTRL_SWITCH_DISPLAY", "HYD1_SCTRL_SWITCH_DISPLAY", "HYD1_SCTRL_SWITCH_DISPLAY"),
    # 6 Client capability bits
    "HYD1_CAP_VIDEO": ("HYD1_CAP_VIDEO", "HYD1_CAP_VIDEO", "HYD1_CAP_VIDEO"),
    "HYD1_CAP_AUDIO": ("HYD1_CAP_AUDIO", "HYD1_CAP_AUDIO", "HYD1_CAP_AUDIO"),
    "HYD1_CAP_CONTROL": ("HYD1_CAP_CONTROL", "HYD1_CAP_CONTROL", "HYD1_CAP_CONTROL"),
    "HYD1_CAP_RPC_ONLY": ("HYD1_CAP_RPC_ONLY", "HYD1_CAP_RPC_ONLY", "HYD1_CAP_RPC_ONLY"),
    "HYD1_CAP_ABR": ("HYD1_CAP_ABR", "HYD1_CAP_ABR", "HYD1_CAP_ABR"),
    "HYD1_CAP_PAUSE_RESUME": ("HYD1_CAP_PAUSE_RESUME", "HYD1_CAP_PAUSE_RESUME", "HYD1_CAP_PAUSE_RESUME"),
    # Shared RPC opcodes
    "HYD1_RPC_PING": ("HYD1_RPC_PING", "HYD1_RPC_PING", "HYD1_RPC_PING"),
    "HYD1_RPC_STATUS": ("HYD1_RPC_STATUS", "HYD1_RPC_STATUS", "HYD1_RPC_STATUS"),
    "HYD1_RPC_SHUTDOWN": ("HYD1_RPC_SHUTDOWN", "HYD1_RPC_SHUTDOWN", "HYD1_RPC_SHUTDOWN"),
    "HYD1_RPC_SNAPSHOT": ("HYD1_RPC_SNAPSHOT", "HYD1_RPC_SNAPSHOT", "HYD1_RPC_SNAPSHOT"),
    "HYD1_RPC_UI_TREE": ("HYD1_RPC_UI_TREE", "HYD1_RPC_UI_TREE", "HYD1_RPC_UI_TREE"),
    "HYD1_RPC_INPUT": ("HYD1_RPC_INPUT", "HYD1_RPC_INPUT", "HYD1_RPC_INPUT"),
    "HYD1_RPC_OPEN_URL": ("HYD1_RPC_OPEN_URL", "HYD1_RPC_OPEN_URL", "HYD1_RPC_OPEN_URL"),
    "HYD1_RPC_LAUNCH_APP": ("HYD1_RPC_LAUNCH_APP", "HYD1_RPC_LAUNCH_APP", "HYD1_RPC_LAUNCH_APP"),
    "HYD1_RPC_DEVICE_INFO": ("HYD1_RPC_DEVICE_INFO", "HYD1_RPC_DEVICE_INFO", "HYD1_RPC_DEVICE_INFO"),
    "HYD1_RPC_WAIT": ("HYD1_RPC_WAIT", "HYD1_RPC_WAIT", "HYD1_RPC_WAIT"),
    "HYD1_RPC_SEMANTIC_ACTION": ("HYD1_RPC_SEMANTIC_ACTION", "HYD1_RPC_SEMANTIC_ACTION", "HYD1_RPC_SEMANTIC_ACTION"),
    "HYD1_RPC_BATCH": ("HYD1_RPC_BATCH", "HYD1_RPC_BATCH", "HYD1_RPC_BATCH"),
    "HYD1_RPC_LOGCAT": ("HYD1_RPC_LOGCAT", "HYD1_RPC_LOGCAT", "HYD1_RPC_LOGCAT"),
    "HYD1_RPC_APP_STATE": ("HYD1_RPC_APP_STATE", "HYD1_RPC_APP_STATE", "HYD1_RPC_APP_STATE"),
    "HYD1_RPC_STREAM_EVENTS": ("HYD1_RPC_STREAM_EVENTS", "HYD1_RPC_STREAM_EVENTS", "HYD1_RPC_STREAM_EVENTS"),
    "HYD1_RPC_DISPLAY": ("HYD1_RPC_DISPLAY", "HYD1_RPC_DISPLAY", "HYD1_RPC_DISPLAY"),
    "HYD1_RPC_CLIPBOARD": ("HYD1_RPC_CLIPBOARD", "HYD1_RPC_CLIPBOARD", "HYD1_RPC_CLIPBOARD"),
    # Snapshot RPC response header constants
    "HYD1_SNAP_HEADER_LEN": ("HYD1_SNAP_HEADER_LEN", "HYD1_SNAP_HEADER_LEN", "HYD1_SNAP_HEADER_LEN"),
    "HYD1_SNAP_FMT_PNG": ("HYD1_SNAP_FMT_PNG", "HYD1_SNAP_FMT_PNG", "HYD1_SNAP_FMT_PNG"),
    "HYD1_SNAP_FMT_JPEG": ("HYD1_SNAP_FMT_JPEG", "HYD1_SNAP_FMT_JPEG", "HYD1_SNAP_FMT_JPEG"),
    "HYD1_SNAP_FMT_RGBA": ("HYD1_SNAP_FMT_RGBA", "HYD1_SNAP_FMT_RGBA", "HYD1_SNAP_FMT_RGBA"),
    "HYD1_SNAP_FMT_WEBP": ("HYD1_SNAP_FMT_WEBP", "HYD1_SNAP_FMT_WEBP", "HYD1_SNAP_FMT_WEBP"),
    # 41 TLV config tags (0x0001..0x0029)
    **{
        name: (name, name, name)
        for name in (
            "HYD1_TLV_VIDEO",
            "HYD1_TLV_AUDIO",
            "HYD1_TLV_CONTROL",
            "HYD1_TLV_VIDEO_CODEC",
            "HYD1_TLV_AUDIO_CODEC",
            "HYD1_TLV_MAX_SIZE",
            "HYD1_TLV_VIDEO_BIT_RATE",
            "HYD1_TLV_AUDIO_BIT_RATE",
            "HYD1_TLV_MAX_FPS_MILLI",
            "HYD1_TLV_DISPLAY_ID",
            "HYD1_TLV_VIDEO_SOURCE",
            "HYD1_TLV_AUDIO_SOURCE",
            "HYD1_TLV_AUDIO_DUP",
            "HYD1_TLV_CROP",
            "HYD1_TLV_NEW_DISPLAY",
            "HYD1_TLV_VIDEO_ENCODER",
            "HYD1_TLV_AUDIO_ENCODER",
            "HYD1_TLV_VIDEO_CODEC_OPTS",
            "HYD1_TLV_AUDIO_CODEC_OPTS",
            "HYD1_TLV_CAPTURE_ORIENT",
            "HYD1_TLV_CAPTURE_ANGLE_MDEG",
            "HYD1_TLV_STAY_AWAKE",
            "HYD1_TLV_SHOW_TOUCHES",
            "HYD1_TLV_POWER_OFF_CLOSE",
            "HYD1_TLV_POWER_ON",
            "HYD1_TLV_CLIPBOARD_AUTO",
            "HYD1_TLV_DOWNSIZE_ERR",
            "HYD1_TLV_CLEANUP",
            "HYD1_TLV_DISPLAY_IME",
            "HYD1_TLV_SCREEN_OFF_MS",
            "HYD1_TLV_CAMERA_ID",
            "HYD1_TLV_CAMERA_FACING",
            "HYD1_TLV_CAMERA_SIZE",
            "HYD1_TLV_CAMERA_FPS",
            "HYD1_TLV_CAMERA_HIGH_SPD",
            "HYD1_TLV_MIN_ALIGN",
            "HYD1_TLV_IGNORE_ENC_CON",
            "HYD1_TLV_FLEX_DISPLAY",
            "HYD1_TLV_VD_DESTROY",
            "HYD1_TLV_VD_SYSTEM_DEC",
            "HYD1_TLV_LOG_LEVEL",
            "HYD1_TLV_WARM_ENCODER",
            "HYD1_TLV_WARM_ENCODER_TTL_MS",
        )
    },
}

# RPC opcodes currently locked only in pkg/proto/hyd1.blood (all 9 opcodes are now 3-way synced).
HYD1_EXTENDED_RPC_OPCODES: dict[str, int] = {}

# Pairwise fixed-length constants that exist in two of the three files.
HYD1_PAIRWISE_CONSTS: tuple[tuple[str, str, str, str, str], ...] = (
    ("blood", "HYD1_VIDEO_META_LEN", "c", "HYD1_VIDEO_TS_HEADER_LEN", "video meta header len"),
    ("blood", "HYD1_AUDIO_META_LEN", "c", "HYD1_AUDIO_TS_HEADER_LEN", "audio meta header len"),
    ("blood", "HYD1_CLIENT_HELLO_FIXED_LEN", "java", "HYD1_CLIENT_HELLO_FIXED_LEN", "client hello fixed len"),
)

_HYD1_STRICT_PREFIXES = (
    "HYD1_FRAME_",
    "HYD1_ERR_",
    "HYD1_SCTRL_",
    "HYD1_CAP_",
    "HYD1_FLAG_",
    "HYD1_TLV_",
    "HYD1_SNAP_",
)


def _parse_hyd1_int(raw: str, allow_u_suffix: bool = False) -> int:
    s = raw.strip()
    if allow_u_suffix and s.endswith(("u", "U")):
        s = s[:-1]
    s = s.replace("_", "")
    if re.fullmatch(r"0[xX][0-9a-fA-F]+", s):
        return int(s, 16)
    if re.fullmatch(r"[0-9]+", s):
        return int(s, 10)
    raise ValueError(f"invalid integer literal: {raw!r}")


def _extract_hyd1_consts(
    text: str,
    pattern: re.Pattern[str],
    label: str,
    errors: list[str],
    allow_u_suffix: bool = False,
) -> dict[str, int]:
    found: dict[str, int] = {}
    for lineno, line in enumerate(text.splitlines(), 1):
        m = pattern.match(line)
        if not m:
            continue
        name, raw_val = m.group(1), m.group(2)
        try:
            val = _parse_hyd1_int(raw_val, allow_u_suffix=allow_u_suffix)
        except ValueError as exc:
            errors.append(f"{label}:{lineno}: {name}: {exc}")
            continue
        if name in found:
            errors.append(f"{label}:{lineno}: duplicate HYD1 constant {name} ({found[name]} vs {val})")
            continue
        found[name] = val
    return found


def check_hyd1_contract(
    blood_txt: str | None = None,
    c_txt: str | None = None,
    java_txt: str | None = None,
) -> list[str]:
    errors: list[str] = []
    if blood_txt is None:
        blood_txt = (ROOT / "pkg/proto/hyd1.blood").read_text(encoding="utf-8")
    if c_txt is None:
        c_txt = (ROOT / "android/server/c/hyd_hyd1.h").read_text(encoding="utf-8")
    if java_txt is None:
        java_txt = (ROOT / "android/java-shim/src/com/hydraulics/server/ShimLogic.java").read_text(encoding="utf-8")

    blood_re = re.compile(
        r"^\s*(?:pub|priv)\s+const\s+(HYD1_[A-Z0-9_]+)\s*:\s*[A-Za-z0-9_]+\s*=\s*(0[xX][0-9A-Fa-f_]+|[0-9_]+)\s*(?://.*)?$"
    )
    c_re = re.compile(
        r"^\s*#define\s+(HYD1_[A-Z0-9_]+)\s+(0[xX][0-9A-Fa-f]+|[0-9]+)[uU]?\s*(?:/\*.*?\*/|//.*)?$"
    )
    java_re = re.compile(
        r"^\s*public\s+static\s+final\s+int\s+(HYD1_[A-Z0-9_]+)\s*=\s*(0[xX][0-9A-Fa-f_]+|[0-9_]+)\s*;\s*(?://.*)?$"
    )

    blood = _extract_hyd1_consts(blood_txt, blood_re, "hyd1.blood", errors)
    c_hdr = _extract_hyd1_consts(c_txt, c_re, "hyd_hyd1.h", errors, allow_u_suffix=True)
    java = _extract_hyd1_consts(java_txt, java_re, "ShimLogic.java", errors)

    # 1. Verify every locked 3-way constant matches identically across Blood, C, and Java.
    for canon, (b_name, c_name, j_name) in HYD1_SHARED_CONST_NAMES.items():
        b_val = blood.get(b_name)
        c_val = c_hdr.get(c_name)
        j_val = java.get(j_name)
        if b_val is None or c_val is None or j_val is None:
            errors.append(
                f"HYD1 missing constant {canon}: "
                f"blood({b_name})={b_val!r} c({c_name})={c_val!r} java({j_name})={j_val!r}"
            )
            continue
        if not (b_val == c_val == j_val):
            errors.append(
                f"HYD1 mismatch for {canon}: "
                f"blood({b_name})={b_val} (0x{b_val:x}) "
                f"c({c_name})={c_val} (0x{c_val:x}) "
                f"java({j_name})={j_val} (0x{j_val:x})"
            )

    # 2. Verify extended RPC opcodes in Blood (and catch drift if added to C or Java).
    for name, expected_val in HYD1_EXTENDED_RPC_OPCODES.items():
        b_val = blood.get(name)
        if b_val != expected_val:
            errors.append(f"HYD1 RPC opcode mismatch in hyd1.blood for {name}: expected {expected_val}, got {b_val!r}")
        for label, table in (("hyd_hyd1.h", c_hdr), ("ShimLogic.java", java)):
            if name in table and table[name] != b_val:
                errors.append(
                    f"HYD1 RPC opcode drift for {name}: hyd1.blood={b_val!r} vs {label}={table[name]!r}"
                )

    # 3. Verify pairwise fixed-length constants.
    tables = {"blood": blood, "c": c_hdr, "java": java}
    for lhs_key, lhs_name, rhs_key, rhs_name, desc in HYD1_PAIRWISE_CONSTS:
        lv = tables[lhs_key].get(lhs_name)
        rv = tables[rhs_key].get(rhs_name)
        if lv is None or rv is None or lv != rv:
            errors.append(
                f"HYD1 pairwise mismatch ({desc}): {lhs_key}({lhs_name})={lv!r} vs {rhs_key}({rhs_name})={rv!r}"
            )

    # 4. Reject untracked extra constants in strict families (frames/errors/sctrl/caps/flags/TLVs).
    expected_blood = {names[0] for names in HYD1_SHARED_CONST_NAMES.values()}
    expected_c = {names[1] for names in HYD1_SHARED_CONST_NAMES.values()}
    expected_java = {names[2] for names in HYD1_SHARED_CONST_NAMES.values()}
    for label, table, expected in (
        ("hyd1.blood", blood, expected_blood),
        ("hyd_hyd1.h", c_hdr, expected_c),
        ("ShimLogic.java", java, expected_java),
    ):
        for name in sorted(table):
            if name.startswith(_HYD1_STRICT_PREFIXES) and name not in expected:
                errors.append(f"{label}: unexpected untracked HYD1 constant {name}={table[name]} (0x{table[name]:x})")

    # 5. Verify TLV tags cover 0x0001..0x002B with zero duplicates or gaps.
    tlv_names = [n for n in HYD1_SHARED_CONST_NAMES if n.startswith("HYD1_TLV_")]
    tlv_by_val: dict[int, str] = {}
    for n in tlv_names:
        v = blood.get(n)
        if v is None:
            continue
        if v in tlv_by_val:
            errors.append(f"HYD1 duplicate TLV tag 0x{v:04x}: {tlv_by_val[v]} and {n}")
        else:
            tlv_by_val[v] = n
    expected_tlv_vals = set(range(0x0001, 0x002C))
    if set(tlv_by_val.keys()) != expected_tlv_vals:
        missing = [f"0x{x:04x}" for x in sorted(expected_tlv_vals - set(tlv_by_val.keys()))]
        extra = [f"0x{x:04x}" for x in sorted(set(tlv_by_val.keys()) - expected_tlv_vals)]
        errors.append(f"HYD1 TLV tag range mismatch: missing={missing} extra={extra}")

    if not errors:
        print(
            f"[check-contracts] HYD1 sync OK "
            f"({len(HYD1_SHARED_CONST_NAMES)} 3-way constants, {len(tlv_names)} TLV tags)"
        )
    return errors


def check_header_hygiene() -> list[str]:
    errors: list[str] = []
    sources = [
        "pkg/media_native/c/hydraulics_vk_video.c",
        "pkg/media_native/c/hydraulics_vk_wl.c",
        "pkg/media_native/c/hydraulics_wl_csd.c",
        "pkg/media_native/c/hydraulics_audio.c",
    ]
    missing = [s for s in sources if not (ROOT / s).is_file()]
    if missing:
        errors.append(f"header hygiene: missing C source(s): {', '.join(missing)}")
        return errors

    # Explicitly forbid gitignored wayland-protocols/ includes across all C/ObjC sources.
    for c_file in sorted(
        list((ROOT / "pkg/media_native/c").glob("*.[ch]"))
        + list((ROOT / "pkg/media_native/c").glob("*.m"))
    ):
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
                "pkg/media_native/c/hydraulics_macos_metal_stub.c",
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

        if sys.platform == "darwin":
            objc_src = "pkg/media_native/c/hydraulics_macos_metal.m"
            if (ROOT / objc_src).is_file():
                objc_cmd = [
                    compiler,
                    "-std=c11",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-Ipkg/media_native/c",
                    "-fsyntax-only",
                    objc_src,
                ]
                objc_proc = subprocess.run(objc_cmd, cwd=ROOT, capture_output=True, text=True)
                if objc_proc.returncode != 0:
                    detail = (objc_proc.stderr or objc_proc.stdout).strip()
                    errors.append(f"macOS ObjC hygiene failed ({objc_src}):\n{detail}")
                else:
                    print(f"[check-contracts] macOS ObjC hygiene OK ({objc_src})")
            else:
                errors.append(f"macOS ObjC hygiene: missing {objc_src}")

        hyd1_c = "android/server/c/hyd_hyd1.c"
        if (ROOT / hyd1_c).is_file():
            hyd1_cmd = [
                compiler,
                "-std=c11",
                *(["-D_GNU_SOURCE"] if sys.platform.startswith("linux") else []),
                "-Wall",
                "-Wextra",
                "-Werror",
                "-Iandroid/server/c",
                "-fsyntax-only",
                hyd1_c,
            ]
            hyd1_proc = subprocess.run(hyd1_cmd, cwd=ROOT, capture_output=True, text=True)
            if hyd1_proc.returncode != 0:
                detail = (hyd1_proc.stderr or hyd1_proc.stdout).strip()
                errors.append(f"HYD1 C hygiene failed ({hyd1_c}):\n{detail}")
            else:
                print(f"[check-contracts] HYD1 C hygiene OK ({hyd1_c})")
        else:
            errors.append(f"HYD1 C hygiene: missing {hyd1_c}")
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


def check_no_legacy_scrcpy_shim() -> list[str]:
    errors: list[str] = []
    shim_root = ROOT / "android/java-shim"
    if not shim_root.is_dir():
        return [f"legacy shim guard: missing directory {shim_root.relative_to(ROOT)}"]

    for path in sorted(shim_root.rglob("*")):
        rel = path.relative_to(ROOT).as_posix()
        if "com/genymobile/scrcpy" in rel or "genymobile" in path.relative_to(shim_root).parts:
            errors.append(f"legacy scrcpy shim path forbidden: {rel}")
            continue
        if path.is_file():
            data = path.read_bytes()
            if b"\x00" in data:
                continue
            text = data.decode("utf-8", errors="ignore")
            for lineno, line in enumerate(text.splitlines(), 1):
                if "com.genymobile.scrcpy" in line or "com/genymobile/scrcpy" in line:
                    errors.append(f"legacy scrcpy shim reference in {rel}:{lineno}")

    apps_root = ROOT / "apps/hydraulics"
    if apps_root.is_dir():
        forbidden_runtime_tokens = (
            "SCRCPY_SERVER_PATH",
            "com.genymobile.scrcpy",
            "upstream/prebuilt/scrcpy-server",
        )
        for path in sorted(apps_root.glob("*.blood")):
            if path.name.endswith("_tests.blood"):
                continue
            rel = path.relative_to(ROOT).as_posix()
            text = path.read_text(encoding="utf-8", errors="ignore")
            for lineno, line in enumerate(text.splitlines(), 1):
                for tok in forbidden_runtime_tokens:
                    if tok in line:
                        errors.append(f"legacy scrcpy runtime reference '{tok}' in {rel}:{lineno}")

    if not errors:
        print("[check-contracts] No legacy scrcpy shim or runtime fallback references")
    return errors


def compute_contract_fingerprint() -> str | None:
    """Compute a sound SHA-256 fingerprint over every input scanned by check-contracts.py.

    Uses NUL-delimited `git ls-files -z` (handling spaces/quotes/newlines and unstaged
    deletions) plus complete recursive directory walks (including empty directories) over
    all scanned trees. Returns None if Git metadata is unavailable so checks always run.
    """
    proc = subprocess.run(["git", "ls-files", "-z"], cwd=ROOT, capture_output=True)
    if proc.returncode != 0:
        return None

    h = hashlib.sha256()

    def feed(tag: bytes, payload: bytes) -> None:
        h.update(tag)
        h.update(str(len(payload)).encode("ascii"))
        h.update(b":")
        h.update(payload)
        h.update(b"\n")

    feed(b"V", b"hydraulics-check-contracts-v1")
    feed(b"P", sys.platform.encode("utf-8"))

    # Compiler & system header probe state affecting check_header_hygiene().
    if sys.platform.startswith("linux"):
        compiler = shutil.which("gcc") or shutil.which("cc") or ""
        feed(b"H", b"vk_sys" if pathlib.Path("/usr/include/vulkan/vulkan.h").is_file() else b"vk_sysroot")
        feed(b"H", b"sysroot_yes" if (ROOT / "pkg/media_native/c/sysroot_inc").is_dir() else b"sysroot_no")
    else:
        compiler = shutil.which("clang") or shutil.which("cc") or ""
        feed(b"H", b"hb_yes" if pathlib.Path("/opt/homebrew/include").is_dir() else b"hb_no")
        feed(b"H", b"ul_yes" if pathlib.Path("/usr/local/include").is_dir() else b"ul_no")
    feed(b"C", compiler.encode("utf-8", errors="surrogateescape"))
    if compiler:
        try:
            cp = pathlib.Path(compiler).resolve()
            st = cp.stat()
            feed(b"CV", f"{cp}:{st.st_size}:{st.st_mtime_ns}".encode("utf-8", errors="surrogateescape"))
        except OSError:
            feed(b"CV", b"ERR")

    # Script itself (even if untracked/modified outside git).
    self_path = pathlib.Path(__file__).resolve()
    feed(b"SELF", self_path.read_bytes())

    # All tracked Git paths (NUL-delimited) with content or explicit MISSING marker.
    tracked_raw = sorted(p for p in proc.stdout.split(b"\x00") if p)
    for raw_rel in tracked_raw:
        if raw_rel.startswith(b"upstream/"):
            continue
        feed(b"GP", raw_rel)
        rel = raw_rel.decode("utf-8", errors="surrogateescape")
        full = ROOT / rel
        if full.is_symlink():
            try:
                feed(b"GL", os.readlink(full).encode("utf-8", errors="surrogateescape"))
            except OSError:
                feed(b"GL", b"ERR")
        if full.is_file():
            feed(b"GF", hashlib.sha256(full.read_bytes()).digest())
        else:
            feed(b"GM", b"MISSING")

    # Complete recursive walk (directories INCLUDING empty dirs + all files) over scanned trees.
    walk_roots = (
        "android/java-shim",
        "pkg/media_native/c",
        "android/server/c",
        "apps/hydraulics",
    )
    skip_dirs = {".git", "__pycache__"}
    for rel_root in walk_roots:
        base = ROOT / rel_root
        feed(b"WR", rel_root.encode("utf-8"))
        if not base.exists():
            feed(b"WM", b"MISSING")
            continue
        for dirpath, dirnames, filenames in os.walk(base, followlinks=False):
            dirnames[:] = sorted(d for d in dirnames if d not in skip_dirs)
            dp = pathlib.Path(dirpath)
            rel_dir = dp.relative_to(ROOT).as_posix().encode("utf-8", errors="surrogateescape")
            feed(b"WD", rel_dir)
            for dname in dirnames:
                dpath = dp / dname
                if dpath.is_symlink():
                    rel_dl = dpath.relative_to(ROOT).as_posix().encode("utf-8", errors="surrogateescape")
                    feed(b"WDL", rel_dl)
                    try:
                        feed(b"WDLT", os.readlink(dpath).encode("utf-8", errors="surrogateescape"))
                    except OSError:
                        feed(b"WDLT", b"ERR")
            for fname in sorted(filenames):
                fp = dp / fname
                rel_fp = fp.relative_to(ROOT).as_posix().encode("utf-8", errors="surrogateescape")
                feed(b"WF", rel_fp)
                if fp.is_symlink():
                    try:
                        feed(b"WFL", os.readlink(fp).encode("utf-8", errors="surrogateescape"))
                    except OSError:
                        feed(b"WFL", b"ERR")
                if fp.is_file():
                    feed(b"WFC", hashlib.sha256(fp.read_bytes()).digest())
                else:
                    feed(b"WFM", b"NONFILE")

    return h.hexdigest()


def _write_stamp_atomic(stamp_path: pathlib.Path, digest: str) -> None:
    stamp_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = stamp_path.parent / f".{stamp_path.name}.tmp.{os.getpid()}"
    try:
        tmp_path.write_text(f"{digest}\n", encoding="utf-8")
        os.replace(tmp_path, stamp_path)
    except Exception:
        tmp_path.unlink(missing_ok=True)
        raise


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Shift-left contract and hygiene guard for hydraulics.")
    parser.add_argument(
        "--stamp",
        type=pathlib.Path,
        default=None,
        help="Optional content-hashed stamp file to skip re-running when all contract inputs are unchanged.",
    )
    args = parser.parse_args(argv)

    stamp_path: pathlib.Path | None = args.stamp
    fingerprint: str | None = None
    if stamp_path is not None:
        fingerprint = compute_contract_fingerprint()
        if fingerprint is not None and stamp_path.is_file():
            try:
                if stamp_path.read_text(encoding="utf-8").strip() == fingerprint:
                    return 0
            except OSError:
                pass
        stamp_path.unlink(missing_ok=True)

    all_errors: list[str] = []
    all_errors.extend(check_jni_contract())
    all_errors.extend(check_hyd1_contract())
    all_errors.extend(check_header_hygiene())
    all_errors.extend(check_privacy_hygiene())
    all_errors.extend(check_no_legacy_scrcpy_shim())
    if all_errors:
        for err in all_errors:
            print(f"[check-contracts] ERROR: {err}", file=sys.stderr)
        return 1
    if stamp_path is not None and fingerprint is not None:
        _write_stamp_atomic(stamp_path, fingerprint)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
