#!/usr/bin/env bash
# Fetches version-matched Ubuntu/Debian C development headers into
# pkg/media_native/c/sysroot_inc without requiring root privileges.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEST="${ROOT}/pkg/media_native/c/sysroot_inc"
TMP="$(mktemp -d)"
trap 'rm -rf "${TMP}"' EXIT

rm -rf "${DEST}"
mkdir -p "${DEST}"
cd "${TMP}"
apt-get download \
    libvulkan-dev \
    wayland-protocols \
    libavcodec-dev \
    libavformat-dev \
    libavutil-dev \
    libswresample-dev \
    libavdevice-dev \
    libsdl3-dev \
    libopus-dev \
    libdav1d-dev \
    libusb-1.0-0-dev \
    libva-dev

mkdir -p "${TMP}/extract"
for deb in *.deb; do
    dpkg-deb -x "${deb}" "${TMP}/extract"
done

MULTIARCH="$(dpkg-architecture -qDEB_HOST_MULTIARCH 2>/dev/null || echo "$(uname -m)-linux-gnu")"
cp -a "${TMP}/extract/usr/include/." "${DEST}/"
if [ -d "${TMP}/extract/usr/include/${MULTIARCH}" ]; then
    cp -a "${TMP}/extract/usr/include/${MULTIARCH}/." "${DEST}/"
fi
echo "staged headers into ${DEST}"
