// SPDX-License-Identifier: Apache-2.0
// Minimal glibc-to-Bionic compatibility shim for compiling android/server with
// `blood build --target linux-x64 --emit cdylib` against Android NDK API 28+.
// Compiled ONLY by scripts/build-android-server.sh (never listed in package.blood).

extern int *__errno(void);

int *__errno_location(void) {
    return __errno();
}
