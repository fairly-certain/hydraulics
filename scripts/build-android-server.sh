#!/usr/bin/env bash
# Builds the hybrid Android server artifact: build/android/hydraulics-server.jar
# containing classes.dex and (unless --skip-native) uncompressed native libraries:
#   lib/arm64-v8a/libhydraulics_server.so
#   lib/x86_64/libhydraulics_server.so (unless --arm64-only)
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_DIR="${ROOT}/build/android"
CLASSES_DIR="${OUT_DIR}/classes"
STUBS_DIR="${OUT_DIR}/stubs-classes"
DEX_DIR="${OUT_DIR}/dex"
JAR_OUT="${OUT_DIR}/hydraulics-server.jar"
NATIVE_ARM64_SO="${OUT_DIR}/libhydraulics_server_arm64.so"
NATIVE_X64_SO="${OUT_DIR}/libhydraulics_server_x86_64.so"
JAVA_SHIM_DIR="${ROOT}/android/java-shim"
NATIVE_PKG_DIR="${ROOT}/android/server"
BIONIC_COMPAT_C="${NATIVE_PKG_DIR}/c/bionic_compat.c"

SKIP_NATIVE=0
ARM64_ONLY=0
for arg in "$@"; do
    case "${arg}" in
        --skip-native) SKIP_NATIVE=1 ;;
        --arm64-only) ARM64_ONLY=1 ;;
        -h|--help)
            echo "Usage: $0 [--skip-native] [--arm64-only]"
            exit 0
            ;;
        *)
            echo "Unknown argument: ${arg}" >&2
            exit 2
            ;;
    esac
done

TMP_DIR=""
STAGE_DIR=""
JAR_TMP=""
ALIGNED_TMP=""
cleanup() {
    if [ -n "${JAR_TMP}" ] && [ -f "${JAR_TMP}" ]; then
        rm -f "${JAR_TMP}"
    fi
    if [ -n "${ALIGNED_TMP}" ] && [ -f "${ALIGNED_TMP}" ]; then
        rm -f "${ALIGNED_TMP}"
    fi
    if [ -n "${STAGE_DIR}" ] && [ -d "${STAGE_DIR}" ]; then
        rm -rf "${STAGE_DIR}"
    fi
    if [ -n "${TMP_DIR}" ] && [ -d "${TMP_DIR}" ]; then
        rm -rf "${TMP_DIR}"
    fi
}
trap cleanup EXIT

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

find_ndk_host_tag() {
    local ndk_root="$1"
    local prebuilt="${ndk_root}/toolchains/llvm/prebuilt"
    local uname_s
    uname_s="$(uname -s)"
    case "${uname_s}" in
        Linux)
            if [ -d "${prebuilt}/linux-x86_64/bin" ]; then
                echo "linux-x86_64"
                return 0
            fi
            ;;
        Darwin)
            if [ -d "${prebuilt}/darwin-x86_64/bin" ]; then
                echo "darwin-x86_64"
                return 0
            fi
            if [ -d "${prebuilt}/darwin-arm64/bin" ]; then
                echo "darwin-arm64"
                return 0
            fi
            ;;
    esac
    for candidate in "${prebuilt}"/*; do
        if [ -d "${candidate}/bin" ]; then
            basename "${candidate}"
            return 0
        fi
    done
    echo "No NDK LLVM prebuilt toolchain found under ${prebuilt}" >&2
    exit 1
}

verify_so() {
    local so_path="$1"
    local label="$2"
    local readelf_bin="${3:-}"
    if [ -z "${readelf_bin}" ]; then
        if command -v readelf >/dev/null 2>&1; then
            readelf_bin="$(command -v readelf)"
        else
            echo "[build-android-server] readelf not found; skipping ELF check for ${label}"
            return 0
        fi
    fi
    local dyn_syms
    if ! dyn_syms="$("${readelf_bin}" -Ws --dyn-syms "${so_path}")"; then
        echo "ELF verification failed for ${label}: readelf failed on ${so_path}" >&2
        exit 1
    fi
    if ! printf '%s\n' "${dyn_syms}" | awk '
        $4 == "FUNC" && $5 == "GLOBAL" && $6 == "DEFAULT" && $7 != "UND" && ($8 == "JNI_OnLoad" || $8 ~ /^JNI_OnLoad@/) { found = 1 }
        END { exit(found ? 0 : 1) }
    '; then
        echo "ELF verification failed for ${label}: defined global default JNI_OnLoad not exported in ${so_path}" >&2
        exit 1
    fi
    local dynamic_sec
    if ! dynamic_sec="$("${readelf_bin}" -d "${so_path}")"; then
        echo "ELF verification failed for ${label}: readelf -d failed on ${so_path}" >&2
        exit 1
    fi
    local bad_needed
    bad_needed="$(printf '%s\n' "${dynamic_sec}" | grep '(NEEDED)' | grep -E 'libc\.so\.6|ld-linux|libpthread\.so\.0|librt\.so\.1' || true)"
    if [ -n "${bad_needed}" ]; then
        echo "ELF verification failed for ${label}: unexpected glibc NEEDED entries:" >&2
        echo "${bad_needed}" >&2
        exit 1
    fi
    echo "[build-android-server] Verified ${label}: JNI_OnLoad exported, no glibc NEEDED entries"
}

find_zipalign() {
    local d8_dir
    d8_dir="$(dirname "${D8}")"
    if [ -x "${d8_dir}/zipalign" ]; then
        echo "${d8_dir}/zipalign"
        return 0
    fi
    if [ -x "${SDK_ROOT}/build-tools/35.0.0/zipalign" ]; then
        echo "${SDK_ROOT}/build-tools/35.0.0/zipalign"
        return 0
    fi
    local best=""
    for candidate in "${SDK_ROOT}"/build-tools/*/zipalign; do
        [ -x "${candidate}" ] && best="${candidate}"
    done
    if [ -n "${best}" ]; then
        echo "${best}"
        return 0
    fi
    if command -v zipalign >/dev/null 2>&1; then
        command -v zipalign
        return 0
    fi
    echo "zipalign not found under ${SDK_ROOT}/build-tools or PATH" >&2
    exit 1
}

ANDROID_JAR="$(find_android_jar)"
D8="$(find_d8)"
ZIPALIGN="$(find_zipalign)"
ZIPALIGN_USAGE="$("${ZIPALIGN}" 2>&1 || true)"
if ! printf '%s\n' "${ZIPALIGN_USAGE}" | grep -Eq -- '-P[[:space:]]+<pagesize_kb>'; then
    echo "zipalign at ${ZIPALIGN} does not support -P 16 (requires Android SDK build-tools 35.0.0 or newer)" >&2
    exit 1
fi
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
    HOST_TAG="$(find_ndk_host_tag "${ANDROID_NDK_HOME}")"
    NDK_BIN="${ANDROID_NDK_HOME}/toolchains/llvm/prebuilt/${HOST_TAG}/bin"
    READELF_BIN=""
    if [ -x "${NDK_BIN}/llvm-readelf" ]; then
        READELF_BIN="${NDK_BIN}/llvm-readelf"
    elif command -v readelf >/dev/null 2>&1; then
        READELF_BIN="$(command -v readelf)"
    fi

    echo "[build-android-server] Building arm64-v8a Blood cdylib with NDK ${ANDROID_NDK_HOME}..."
    (
        cd "${ROOT}"
        blood build --release --target android-arm64 --emit cdylib android/server -o "${NATIVE_ARM64_SO}"
    )
    if [ ! -f "${NATIVE_ARM64_SO}" ]; then
        echo "Expected native library was not produced: ${NATIVE_ARM64_SO}" >&2
        exit 1
    fi
    verify_so "${NATIVE_ARM64_SO}" "arm64-v8a" "${READELF_BIN}"

    if [ "${ARM64_ONLY}" -eq 0 ]; then
        X64_CLANG="${NDK_BIN}/x86_64-linux-android28-clang"
        if [ ! -x "${X64_CLANG}" ]; then
            echo "Missing NDK x86_64 clang compiler: ${X64_CLANG}" >&2
            exit 1
        fi
        if [ ! -f "${BIONIC_COMPAT_C}" ]; then
            echo "Missing Bionic compatibility shim: ${BIONIC_COMPAT_C}" >&2
            exit 1
        fi
        TMP_DIR="$(mktemp -d)"
        BIONIC_COMPAT_OBJ="${TMP_DIR}/bionic_compat.o"
        "${X64_CLANG}" -fPIC -O2 -std=c11 -Wall -Wextra -Werror -c "${BIONIC_COMPAT_C}" -o "${BIONIC_COMPAT_OBJ}"

        WRAPPER="${TMP_DIR}/x86_64-android-cc.sh"
        cat > "${WRAPPER}" <<EOF
#!/usr/bin/env bash
set -euo pipefail
filtered=()
is_shared=0
is_compile=0
has_ll=0
ver_idx=0
for arg in "\$@"; do
    case "\${arg}" in
        -lpthread|-lrt) continue ;;
        --target=*) continue ;;
        -c) is_compile=1 ;;
        -shared) is_shared=1 ;;
        *.ll) has_ll=1 ;;
        --version-script=*)
            src_ver="\${arg#--version-script=}"
            new_ver="${TMP_DIR}/android_\${ver_idx}.ver"
            ver_idx=\$((ver_idx + 1))
            awk '{
                print
                if (\$0 ~ /^[[:space:]]*global:[[:space:]]*\$/) {
                    print "    JNI_OnLoad;"
                    print "    JNI_OnUnload;"
                }
            }' "\${src_ver}" > "\${new_ver}"
            filtered+=("--version-script=\${new_ver}")
            continue
            ;;
    esac
    filtered+=("\${arg}")
done
if [ "\${is_shared}" -eq 1 ]; then
    exec "${X64_CLANG}" "\${filtered[@]}" "${BIONIC_COMPAT_OBJ}" -llog -landroid -lmediandk -Wl,-z,max-page-size=16384
elif [ "\${is_compile}" -eq 1 ] && [ "\${has_ll}" -eq 1 ]; then
    exec "${X64_CLANG}" -femulated-tls "\${filtered[@]}"
else
    exec "${X64_CLANG}" "\${filtered[@]}"
fi
EOF
        chmod +x "${WRAPPER}"

        echo "[build-android-server] Building x86_64 Blood cdylib via NDK x86_64-linux-android28-clang..."
        (
            cd "${ROOT}"
            BLOOD_CC="${WRAPPER}" blood build --release --target linux-x64 --emit cdylib android/server -o "${NATIVE_X64_SO}"
        )
        if [ ! -f "${NATIVE_X64_SO}" ]; then
            echo "Expected native library was not produced: ${NATIVE_X64_SO}" >&2
            exit 1
        fi
        verify_so "${NATIVE_X64_SO}" "x86_64" "${READELF_BIN}"
    fi
else
    echo "[build-android-server] Skipping native build (--skip-native)"
fi

rm -rf "${CLASSES_DIR}" "${STUBS_DIR}" "${DEX_DIR}"
mkdir -p "${CLASSES_DIR}" "${STUBS_DIR}" "${DEX_DIR}"

STUB_SOURCES=()
while IFS= read -r src; do
    [ -n "${src}" ] && STUB_SOURCES+=("${src}")
done < <(find "${JAVA_SHIM_DIR}/stubs" -name '*.java' | sort)
JAVA_SOURCES=()
while IFS= read -r src; do
    [ -n "${src}" ] && JAVA_SOURCES+=("${src}")
done < <(find "${JAVA_SHIM_DIR}/src" -name '*.java' | sort)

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

CLASS_FILES=()
while IFS= read -r cls; do
    [ -n "${cls}" ] && CLASS_FILES+=("${cls}")
done < <(find "${CLASSES_DIR}" -name '*.class' | sort)
if [ "${#CLASS_FILES[@]}" -eq 0 ]; then
    echo "No compiled class files found under ${CLASSES_DIR}" >&2
    exit 1
fi
echo "[build-android-server] Dexing ${#CLASS_FILES[@]} class file(s) with ${D8}..."
"${D8}" --min-api 26 --lib "${ANDROID_JAR}" --output "${DEX_DIR}" "${CLASS_FILES[@]}"

if [ ! -f "${DEX_DIR}/classes.dex" ]; then
    echo "Expected classes.dex was not produced by d8" >&2
    exit 1
fi

SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-$(git -C "${ROOT}" log -1 --format=%ct 2>/dev/null || echo 1704067200)}"
if ! printf '%s' "${SOURCE_DATE_EPOCH}" | grep -Eq '^[0-9]+$' || [ "${SOURCE_DATE_EPOCH}" -lt 315532800 ]; then
    SOURCE_DATE_EPOCH=1704067200
fi

normalize_mtime() {
    local target="$1"
    if command -v python3 >/dev/null 2>&1; then
        python3 -c 'import os, sys; ts = int(sys.argv[1]); os.utime(sys.argv[2], (ts, ts))' "${SOURCE_DATE_EPOCH}" "${target}"
    else
        local stamp
        stamp="$(TZ=UTC date -d "@${SOURCE_DATE_EPOCH}" '+%Y%m%d%H%M.%S' 2>/dev/null || TZ=UTC date -r "${SOURCE_DATE_EPOCH}" '+%Y%m%d%H%M.%S')"
        TZ=UTC touch -t "${stamp}" "${target}"
    fi
}

JAR_TMP="${OUT_DIR}/.hydraulics-server-unaligned.$$.jar"
ALIGNED_TMP="${OUT_DIR}/.hydraulics-server-aligned.$$.jar"
rm -f "${JAR_TMP}" "${ALIGNED_TMP}"
echo "[build-android-server] Packaging ${JAR_OUT}..."
normalize_mtime "${DEX_DIR}/classes.dex"
(
    cd "${DEX_DIR}"
    TZ=UTC "${ZIP}" -q -X -9 "${JAR_TMP}" classes.dex
)

MARKER_REL="META-INF/hydraulics-server-v2.marker"
STAGE_DIR="${OUT_DIR}/jar-stage"
rm -rf "${STAGE_DIR}"
mkdir -p "${STAGE_DIR}/META-INF"
printf 'hydraulics-server-v2\n' > "${STAGE_DIR}/${MARKER_REL}"
normalize_mtime "${STAGE_DIR}/${MARKER_REL}"
STORED_ENTRIES=("${MARKER_REL}")
SO_ENTRIES=()
if [ "${SKIP_NATIVE}" -eq 0 ]; then
    mkdir -p "${STAGE_DIR}/lib/arm64-v8a"
    cp "${NATIVE_ARM64_SO}" "${STAGE_DIR}/lib/arm64-v8a/libhydraulics_server.so"
    normalize_mtime "${STAGE_DIR}/lib/arm64-v8a/libhydraulics_server.so"
    SO_ENTRIES+=("lib/arm64-v8a/libhydraulics_server.so")
    if [ "${ARM64_ONLY}" -eq 0 ]; then
        mkdir -p "${STAGE_DIR}/lib/x86_64"
        cp "${NATIVE_X64_SO}" "${STAGE_DIR}/lib/x86_64/libhydraulics_server.so"
        normalize_mtime "${STAGE_DIR}/lib/x86_64/libhydraulics_server.so"
        SO_ENTRIES+=("lib/x86_64/libhydraulics_server.so")
    fi
    STORED_ENTRIES+=("${SO_ENTRIES[@]}")
fi
(
    cd "${STAGE_DIR}"
    TZ=UTC "${ZIP}" -q -X -0 "${JAR_TMP}" "${STORED_ENTRIES[@]}"
)
rm -rf "${STAGE_DIR}"
STAGE_DIR=""

"${ZIPALIGN}" -P 16 -f 4 "${JAR_TMP}" "${ALIGNED_TMP}"
rm -f "${JAR_TMP}"
if ! "${ZIPALIGN}" -c -P 16 4 "${ALIGNED_TMP}"; then
    rm -f "${ALIGNED_TMP}"
    echo "zipalign verification failed (-c -P 16 4); leaving ${JAR_OUT} untouched" >&2
    exit 1
fi
HAS_MARKER=0
if command -v unzip >/dev/null 2>&1; then
    if unzip -Z1 "${ALIGNED_TMP}" | grep -Fxq "${MARKER_REL}"; then
        HAS_MARKER=1
    fi
elif command -v python3 >/dev/null 2>&1; then
    if python3 -c 'import sys, zipfile; sys.exit(0 if sys.argv[2] in zipfile.ZipFile(sys.argv[1]).namelist() else 1)' "${ALIGNED_TMP}" "${MARKER_REL}"; then
        HAS_MARKER=1
    fi
else
    rm -f "${ALIGNED_TMP}"
    echo "Neither unzip nor python3 found to verify ${MARKER_REL}; leaving ${JAR_OUT} untouched" >&2
    exit 1
fi
if [ "${HAS_MARKER}" -ne 1 ]; then
    rm -f "${ALIGNED_TMP}"
    echo "JAR marker verification failed: missing ${MARKER_REL}; leaving ${JAR_OUT} untouched" >&2
    exit 1
fi
mv -f "${ALIGNED_TMP}" "${JAR_OUT}"
if command -v sha256sum >/dev/null 2>&1; then
    JAR_SHA256="$(sha256sum "${JAR_OUT}" | awk '{print $1}')"
elif command -v shasum >/dev/null 2>&1; then
    JAR_SHA256="$(shasum -a 256 "${JAR_OUT}" | awk '{print $1}')"
elif command -v python3 >/dev/null 2>&1; then
    JAR_SHA256="$(python3 -c 'import hashlib, sys; print(hashlib.sha256(open(sys.argv[1], "rb").read()).hexdigest())' "${JAR_OUT}")"
else
    echo "No SHA-256 tool found (sha256sum, shasum, or python3)" >&2
    exit 1
fi
if [ "${SKIP_NATIVE}" -eq 0 ]; then
    echo "[build-android-server] Packaged & 16 KB zipaligned classes.dex + ${MARKER_REL} + uncompressed ${SO_ENTRIES[*]} -> ${JAR_OUT} (SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH} sha256=${JAR_SHA256})"
else
    echo "[build-android-server] Packaged & 16 KB zipaligned classes.dex + ${MARKER_REL} (--skip-native; native .so omitted) -> ${JAR_OUT} (SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH} sha256=${JAR_SHA256})"
fi
