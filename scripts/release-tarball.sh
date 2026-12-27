#!/usr/bin/env bash
# Packages a self-contained release tarball for hydraulics plus SHA256SUMS.txt.
# Archive layout matches fairly-certain/homebrew-tap scripts/render-hydraulics-formula.py:
#   hydraulics
#   LICENSE
#   THIRD_PARTY_NOTICES.md
#   share/hydraulics/hydraulics-server.jar  (when built/supplied)
#   share/hydraulics/icon.png
#   share/hydraulics/icon.svg
#   hydraulics.desktop                      (Linux targets only)
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CALLER_PWD="$(pwd)"
OUT_DIR="${ROOT}/dist"
BIN_PATH="${ROOT}/build/hydraulics"
SERVER_JAR="${ROOT}/build/android/hydraulics-server.jar"
TARGET=""
REQUIRE_SERVER_JAR=0
WRITE_CHECKSUMS=1

resolve_path() {
    local p="$1"
    if [[ "${p}" = /* ]]; then
        printf '%s\n' "${p}"
    else
        printf '%s/%s\n' "${CALLER_PWD}" "${p}"
    fi
}

usage() {
    cat <<'EOF'
Usage: scripts/release-tarball.sh [options]
  --target <linux_amd64|linux_arm64|darwin_arm64>  Override host auto-detected target
  --out-dir <dir>                      Output directory (default: dist)
  --bin <path>                         Path to hydraulics binary (default: build/hydraulics)
  --server-jar <path>                  Path to hydraulics-server.jar (default: build/android/hydraulics-server.jar)
  --require-server-jar                 Fail if hydraulics-server.jar is missing
  --no-checksums                       Skip writing/updating SHA256SUMS.txt
  -h, --help                           Show this help
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --target)
            [ "$#" -ge 2 ] || { echo "Missing value for --target" >&2; exit 2; }
            TARGET="$2"
            shift 2
            ;;
        --out-dir)
            [ "$#" -ge 2 ] || { echo "Missing value for --out-dir" >&2; exit 2; }
            OUT_DIR="$2"
            shift 2
            ;;
        --bin)
            [ "$#" -ge 2 ] || { echo "Missing value for --bin" >&2; exit 2; }
            BIN_PATH="$2"
            shift 2
            ;;
        --server-jar)
            [ "$#" -ge 2 ] || { echo "Missing value for --server-jar" >&2; exit 2; }
            SERVER_JAR="$2"
            shift 2
            ;;
        --require-server-jar)
            REQUIRE_SERVER_JAR=1
            shift
            ;;
        --no-checksums)
            WRITE_CHECKSUMS=0
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "Unknown argument: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

BIN_PATH="$(resolve_path "${BIN_PATH}")"
SERVER_JAR="$(resolve_path "${SERVER_JAR}")"
OUT_DIR="$(resolve_path "${OUT_DIR}")"

if [ -z "${TARGET}" ]; then
    OS_NAME="$(uname -s)"
    ARCH_NAME="$(uname -m)"
    case "${OS_NAME}:${ARCH_NAME}" in
        Linux:x86_64|Linux:amd64) TARGET="linux_amd64" ;;
        Linux:aarch64|Linux:arm64) TARGET="linux_arm64" ;;
        Darwin:arm64|Darwin:aarch64) TARGET="darwin_arm64" ;;
        *)
            echo "Unsupported host platform ${OS_NAME}:${ARCH_NAME}; pass --target explicitly" >&2
            exit 1
            ;;
    esac
fi

case "${TARGET}" in
    linux_amd64|linux_arm64|darwin_arm64) ;;
    *)
        echo "Unsupported target '${TARGET}' (expected linux_amd64, linux_arm64, or darwin_arm64)" >&2
        exit 2
        ;;
esac

if [ ! -x "${BIN_PATH}" ]; then
    echo "Hydraulics binary not found or not executable: ${BIN_PATH}" >&2
    exit 1
fi

if [ ! -f "${ROOT}/LICENSE" ]; then
    echo "Missing LICENSE file at ${ROOT}/LICENSE" >&2
    exit 1
fi

if [ ! -f "${ROOT}/THIRD_PARTY_NOTICES.md" ]; then
    echo "Missing THIRD_PARTY_NOTICES.md file at ${ROOT}/THIRD_PARTY_NOTICES.md" >&2
    exit 1
fi

if [ ! -f "${ROOT}/docs/assets/icon.png" ] || [ ! -f "${ROOT}/docs/assets/icon.svg" ]; then
    echo "Missing required icon assets under ${ROOT}/docs/assets/" >&2
    exit 1
fi

if [ "${REQUIRE_SERVER_JAR}" -eq 1 ] && [ ! -f "${SERVER_JAR}" ]; then
    echo "Required server JAR missing: ${SERVER_JAR}" >&2
    exit 1
fi

if [ -z "${SOURCE_DATE_EPOCH:-}" ]; then
    SOURCE_DATE_EPOCH="$(git -C "${ROOT}" log -1 --format=%ct 2>/dev/null || echo 0)"
fi
case "${SOURCE_DATE_EPOCH}" in
    ''|*[!0-9]*)
        echo "Invalid SOURCE_DATE_EPOCH '${SOURCE_DATE_EPOCH}' (expected non-negative integer)" >&2
        exit 2
        ;;
esac
export SOURCE_DATE_EPOCH

mkdir -p "${OUT_DIR}"
OUT_DIR="$(cd "${OUT_DIR}" && pwd)"
ARCHIVE_NAME="hydraulics_${TARGET}.tar.gz"
ARCHIVE_PATH="${OUT_DIR}/${ARCHIVE_NAME}"

STAGE_DIR="$(mktemp -d "${TMPDIR:-/tmp}/hydraulics-release.XXXXXX")"
cleanup() {
    rm -rf "${STAGE_DIR}"
}
trap cleanup EXIT

mkdir -p "${STAGE_DIR}/share/hydraulics"
install -m 755 "${BIN_PATH}" "${STAGE_DIR}/hydraulics"
install -m 644 "${ROOT}/LICENSE" "${STAGE_DIR}/LICENSE"
install -m 644 "${ROOT}/THIRD_PARTY_NOTICES.md" "${STAGE_DIR}/THIRD_PARTY_NOTICES.md"
install -m 644 "${ROOT}/docs/assets/icon.png" "${STAGE_DIR}/share/hydraulics/icon.png"
install -m 644 "${ROOT}/docs/assets/icon.svg" "${STAGE_DIR}/share/hydraulics/icon.svg"

if [ -f "${SERVER_JAR}" ]; then
    install -m 644 "${SERVER_JAR}" "${STAGE_DIR}/share/hydraulics/hydraulics-server.jar"
fi

TAR_ITEMS=(LICENSE THIRD_PARTY_NOTICES.md hydraulics)
case "${TARGET}" in
    linux_amd64|linux_arm64)
        cat > "${STAGE_DIR}/hydraulics.desktop" <<'EOF'
[Desktop Entry]
Type=Application
Name=Hydraulics
Comment=Low-latency Android screen mirroring
Exec=hydraulics
Icon=hydraulics
StartupWMClass=hydraulics
Categories=Utility;
NoDisplay=true
EOF
        chmod 644 "${STAGE_DIR}/hydraulics.desktop"
        TAR_ITEMS+=(hydraulics.desktop)
        ;;
esac
if [ -f "${STAGE_DIR}/share/hydraulics/hydraulics-server.jar" ]; then
    TAR_ITEMS+=(share/hydraulics/hydraulics-server.jar)
fi
TAR_ITEMS+=(share/hydraulics/icon.png share/hydraulics/icon.svg)

# Normalize timestamps across all staged entries for deterministic archives on GNU and BSD tar.
python3 - "${STAGE_DIR}" "${SOURCE_DATE_EPOCH}" <<'PY'
import os
import sys

stage_dir = sys.argv[1]
ts = int(sys.argv[2])
for dirpath, dirnames, filenames in os.walk(stage_dir, topdown=False):
    for name in filenames:
        os.utime(os.path.join(dirpath, name), (ts, ts), follow_symlinks=False)
    for name in dirnames:
        os.utime(os.path.join(dirpath, name), (ts, ts), follow_symlinks=False)
os.utime(stage_dir, (ts, ts), follow_symlinks=False)
PY

TMP_ARCHIVE="${ARCHIVE_PATH}.tmp.$$"
rm -f "${TMP_ARCHIVE}"
if tar --version 2>/dev/null | grep -qi "GNU tar"; then
    (
        cd "${STAGE_DIR}"
        LC_ALL=C TZ=UTC tar \
            --format=gnu \
            --sort=name \
            --owner=0 \
            --group=0 \
            --numeric-owner \
            --mtime="@${SOURCE_DATE_EPOCH}" \
            -cf - "${TAR_ITEMS[@]}" \
            | gzip -n -9 > "${TMP_ARCHIVE}"
    )
else
    (
        cd "${STAGE_DIR}"
        LC_ALL=C TZ=UTC COPYFILE_DISABLE=1 tar \
            --format ustar \
            --uid 0 \
            --gid 0 \
            -cf - "${TAR_ITEMS[@]}" \
            | gzip -n -9 > "${TMP_ARCHIVE}"
    )
fi
mv -f "${TMP_ARCHIVE}" "${ARCHIVE_PATH}"

sha256_file() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$1" | awk '{print $1}'
    else
        echo "Neither sha256sum nor shasum found" >&2
        exit 1
    fi
}

DIGEST="$(sha256_file "${ARCHIVE_PATH}")"
if [ "${WRITE_CHECKSUMS}" -eq 1 ]; then
    CHECKSUMS_PATH="${OUT_DIR}/SHA256SUMS.txt"
    TMP_SUMS="${CHECKSUMS_PATH}.tmp.$$"
    {
        if [ -f "${CHECKSUMS_PATH}" ]; then
            awk -v target="${ARCHIVE_NAME}" '$2 != target { print }' "${CHECKSUMS_PATH}"
        fi
        printf '%s  %s\n' "${DIGEST}" "${ARCHIVE_NAME}"
    } | LC_ALL=C sort -k2,2 > "${TMP_SUMS}"
    mv -f "${TMP_SUMS}" "${CHECKSUMS_PATH}"
fi

echo "[release-tarball] Built ${ARCHIVE_PATH} (sha256=${DIGEST})"
