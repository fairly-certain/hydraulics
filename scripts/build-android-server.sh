#!/usr/bin/env bash
# Builds the hybrid Android server artifact: build/android/hydraulics-server.jar
# containing classes.dex and (unless --skip-native) uncompressed lib/arm64-v8a/libhydraulics_server.so.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_DIR="${ROOT}/build/android"
CLASSES_DIR="${OUT_DIR}/classes"
STUBS_DIR="${OUT_DIR}/stubs-classes"
DEX_DIR="${OUT_DIR}/dex"
JAR_OUT="${OUT_DIR}/hydraulics-server.jar"
NATIVE_SO="${OUT_DIR}/libhydraulics_server.so"
JAVA_SHIM_DIR="${ROOT}/android/java-shim"
NATIVE_PKG_DIR="${ROOT}/android/server"

SKIP_NATIVE=0
for arg in "$@"; do
    case "${arg}" in
        --skip-native) SKIP_NATIVE=1 ;;
        -h|--help)
            echo "Usage: $0 [--skip-native]"
            exit 0
            ;;
        *)
            echo "Unknown argument: ${arg}" >&2
            exit 2
            ;;
    esac
done

SDK_ROOT="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/Android/Sdk}}"
if [ ! -d "${SDK_ROOT}" ]; then
    echo "Android SDK not found at ${SDK_ROOT}" >&2
    exit 1
fi

find_android_jar() {
    if [ -f "${SDK_ROOT}/platforms/android-35/android.jar" ]; then
        echo "${SDK_ROOT}/platforms/android-35/android.jar"
        return 0
    fi
    local best=""
    for candidate in "${SDK_ROOT}"/platforms/android-*/android.jar; do
        [ -f "${candidate}" ] && best="${candidate}"
    done
    if [ -z "${best}" ]; then
        echo "No android.jar found under ${SDK_ROOT}/platforms" >&2
        exit 1
    fi
    echo "${best}"
}

find_d8() {
    if [ -x "${SDK_ROOT}/build-tools/35.0.0/d8" ]; then
        echo "${SDK_ROOT}/build-tools/35.0.0/d8"
        return 0
    fi
    local best=""
    for candidate in "${SDK_ROOT}"/build-tools/*/d8; do
        [ -x "${candidate}" ] && best="${candidate}"
    done
    if [ -n "${best}" ]; then
        echo "${best}"
        return 0
    fi
    if [ -x "${SDK_ROOT}/cmdline-tools/latest/bin/d8" ]; then
        echo "${SDK_ROOT}/cmdline-tools/latest/bin/d8"
        return 0
    fi
    if command -v d8 >/dev/null 2>&1; then
        command -v d8
        return 0
    fi
    echo "d8 not found under ${SDK_ROOT} or PATH" >&2
    exit 1
}

find_ndk() {
    if [ -n "${ANDROID_NDK_HOME:-}" ] && [ -d "${ANDROID_NDK_HOME}" ]; then
        echo "${ANDROID_NDK_HOME}"
        return 0
    fi
    if [ -d "${SDK_ROOT}/ndk/29.0.14206865" ]; then
        echo "${SDK_ROOT}/ndk/29.0.14206865"
        return 0
    fi
    local best=""
    for candidate in "${SDK_ROOT}"/ndk/*; do
        [ -d "${candidate}" ] && best="${candidate}"
    done
    if [ -n "${best}" ]; then
        echo "${best}"
        return 0
    fi
    echo "Android NDK not found under ${SDK_ROOT}/ndk" >&2
    exit 1
}

ANDROID_JAR="$(find_android_jar)"
D8="$(find_d8)"
JAVAC="$(command -v javac || true)"
ZIP="$(command -v zip || true)"
[ -n "${JAVAC}" ] || { echo "javac not found in PATH" >&2; exit 1; }
[ -n "${ZIP}" ] || { echo "zip not found in PATH" >&2; exit 1; }

mkdir -p "${OUT_DIR}"

if [ "${SKIP_NATIVE}" -eq 0 ]; then
    ANDROID_NDK_HOME="$(find_ndk)"
    export ANDROID_NDK_HOME
    if [ ! -d "${NATIVE_PKG_DIR}" ]; then
        echo "Native server directory missing: ${NATIVE_PKG_DIR} (use --skip-native for Java-only builds)" >&2
        exit 1
    fi
    echo "[build-android-server] Building native Blood cdylib with NDK ${ANDROID_NDK_HOME}..."
    (
        cd "${ROOT}"
        blood build --release --target android-arm64 --emit cdylib android/server -o "${NATIVE_SO}"
    )
    if [ ! -f "${NATIVE_SO}" ]; then
        echo "Expected native library was not produced: ${NATIVE_SO}" >&2
        exit 1
    fi
else
    echo "[build-android-server] Skipping native build (--skip-native)"
fi

rm -rf "${CLASSES_DIR}" "${STUBS_DIR}" "${DEX_DIR}" "${JAR_OUT}"
mkdir -p "${CLASSES_DIR}" "${STUBS_DIR}" "${DEX_DIR}"

mapfile -t STUB_SOURCES < <(find "${JAVA_SHIM_DIR}/stubs" -name '*.java' | sort)
mapfile -t JAVA_SOURCES < <(find "${JAVA_SHIM_DIR}/src" -name '*.java' | sort)

if [ "${#JAVA_SOURCES[@]}" -eq 0 ]; then
    echo "No Java sources found under ${JAVA_SHIM_DIR}/src" >&2
    exit 1
fi

echo "[build-android-server] Compiling ${#STUB_SOURCES[@]} compile-only stub(s) and ${#JAVA_SOURCES[@]} shim source(s) against ${ANDROID_JAR}..."
if [ "${#STUB_SOURCES[@]}" -gt 0 ]; then
    "${JAVAC}" --release 11 -Xlint:all -Werror -cp "${ANDROID_JAR}" -d "${STUBS_DIR}" "${STUB_SOURCES[@]}"
    "${JAVAC}" --release 11 -Xlint:all,-classfile -Werror -cp "${ANDROID_JAR}:${STUBS_DIR}" -d "${CLASSES_DIR}" "${JAVA_SOURCES[@]}"
else
    "${JAVAC}" --release 11 -Xlint:all,-classfile -Werror -cp "${ANDROID_JAR}" -d "${CLASSES_DIR}" "${JAVA_SOURCES[@]}"
fi

mapfile -t CLASS_FILES < <(find "${CLASSES_DIR}" -name '*.class' | sort)
echo "[build-android-server] Dexing ${#CLASS_FILES[@]} class file(s) with ${D8}..."
"${D8}" --min-api 26 --lib "${ANDROID_JAR}" --output "${DEX_DIR}" "${CLASS_FILES[@]}"

if [ ! -f "${DEX_DIR}/classes.dex" ]; then
    echo "Expected classes.dex was not produced by d8" >&2
    exit 1
fi

echo "[build-android-server] Packaging ${JAR_OUT}..."
(
    cd "${DEX_DIR}"
    "${ZIP}" -q -X -9 "${JAR_OUT}" classes.dex
)

if [ "${SKIP_NATIVE}" -eq 0 ] && [ -f "${NATIVE_SO}" ]; then
    STAGE_DIR="${OUT_DIR}/jar-stage"
    rm -rf "${STAGE_DIR}"
    mkdir -p "${STAGE_DIR}/lib/arm64-v8a"
    cp "${NATIVE_SO}" "${STAGE_DIR}/lib/arm64-v8a/libhydraulics_server.so"
    (
        cd "${STAGE_DIR}"
        "${ZIP}" -q -X -0 "${JAR_OUT}" lib/arm64-v8a/libhydraulics_server.so
    )
    rm -rf "${STAGE_DIR}"
    echo "[build-android-server] Packaged classes.dex + uncompressed lib/arm64-v8a/libhydraulics_server.so -> ${JAR_OUT}"
else
    if [ "${SKIP_NATIVE}" -eq 1 ]; then
        echo "[build-android-server] Packaged classes.dex (--skip-native; native .so omitted) -> ${JAR_OUT}"
    else
        echo "[build-android-server] Packaged classes.dex (no native .so present) -> ${JAR_OUT}"
    fi
fi
