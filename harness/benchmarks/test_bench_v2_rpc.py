#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Regression unit tests for bench_v2_rpc.py output validation and sanitisation."""

from __future__ import annotations

import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bench_v2_rpc as b


def main() -> int:
    assert b.validate_uiautomator("<other><hierarchy></hierarchy></other>") is not None
    assert b.validate_uiautomator("<hierarchy></hierarchy><broken>") is not None
    assert b.validate_uiautomator("<hierarchy><broken></hierarchy>") is not None
    assert b.validate_uiautomator("") is not None
    assert b.validate_uiautomator(
        "<?xml version='1.0' encoding='UTF-8' standalone='yes' ?>"
        "<hierarchy rotation='0'><node text='ok'/></hierarchy>"
        "UI hierchary dumped to: /dev/tty\n"
    ) is None
    assert b.validate_uiautomator("<hierarchy rotation='0'/>\nUI hierarchy dumped to: /dev/tty\n") is None

    san = b.sanitise_text("err /home/alice/file.png /Users/bob/x ser-999", "ser-999")
    assert "/home/" not in san and "/Users/" not in san and "ser-999" not in san
    assert b.validate_cradle_json("", "shot") is not None
    assert b.validate_cradle_json('{"ok":true,"action":"open"}', "shot") is not None
    assert b.validate_cradle_json('{"ok":true,"action":"shot"}', "shot") is None
    print("PASS: test_bench_v2_rpc")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
