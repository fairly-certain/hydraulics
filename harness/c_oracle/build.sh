#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
SCRCPY_SRC="${ROOT}/upstream/scrcpy/app/src"
OUT_DIR="${SCRIPT_DIR}/build"
OUT_BIN="${OUT_DIR}/bench_scrcpy_c"

mkdir -p "${OUT_DIR}"

clang-21 -O3 -DNDEBUG -march=native -std=c11 \
    -Wall -Wextra -Wno-unused-parameter \
    -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 \
    -I"${SCRIPT_DIR}/shim" \
    -I"${SCRCPY_SRC}" \
    "${SCRIPT_DIR}/bench_scrcpy_c.c" \
    "${SCRCPY_SRC}/control_msg.c" \
    "${SCRCPY_SRC}/device_msg.c" \
    "${SCRCPY_SRC}/options.c" \
    "${SCRCPY_SRC}/adb/adb_device.c" \
    "${SCRCPY_SRC}/adb/adb_parser.c" \
    "${SCRCPY_SRC}/util/audiobuf.c" \
    "${SCRCPY_SRC}/util/memory.c" \
    "${SCRCPY_SRC}/util/str.c" \
    "${SCRCPY_SRC}/util/strbuf.c" \
    -o "${OUT_BIN}"

echo "built ${OUT_BIN}"
