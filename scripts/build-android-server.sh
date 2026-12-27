#!/usr/bin/env bash
# Builds the hybrid Android server artifact:
#   release (default): build/android/hydraulics-server.jar
#   dev (--dev):       build/android/hydraulics-server-dev.jar
# containing classes.dex and (unless --skip-native) uncompressed native libraries:
#   lib/arm64-v8a/libhydraulics_server.so
#   lib/x86_64/libhydraulics_server.so
#
# Supports incremental content-hashed builds, parallel dual-ABI Blood cdylib
# compilation with isolated 0700 per-ABI BLOOD_DB directories outside the
# checkout, deterministic x86_64 BLOOD_CC wrapper caching, exclusive build
# locking, recursive process-tree signal cleanup, and isolated --dev mode.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SCRIPT_SELF="${ROOT}/scripts/build-android-server.sh"
OUT_DIR="${ROOT}/build/android"
STAMPS_DIR="${OUT_DIR}/stamps"
JAVA_SHIM_DIR="${ROOT}/android/java-shim"
NATIVE_PKG_DIR="${ROOT}/android/server"
BIONIC_COMPAT_C="${NATIVE_PKG_DIR}/c/bionic_compat.c"
MARKER_REL="META-INF/hydraulics-server-v2.marker"
MARKER_CONTENT="hydraulics-server-v2"
LOCK_FILE="${OUT_DIR}/.build.lock"
ORIG_ARGS=("$@")

usage() {
    echo "Usage: $0 [--force] [--dev] [--abi <arm64-v8a|x86_64|all>] [--arm64-only] [--skip-native]"
}

SKIP_NATIVE=0
FORCE_REBUILD=0
BUILD_MODE="release"
TARGET_ABI="all"
while [ "$#" -gt 0 ]; do
    case "$1" in
        --skip-native) SKIP_NATIVE=1 ;;
        --force) FORCE_REBUILD=1 ;;
        --dev) BUILD_MODE="dev" ;;
        --arm64-only) TARGET_ABI="arm64-v8a" ;;
        --abi)
            if [ "$#" -lt 2 ] || [ -z "$2" ]; then
                echo "Missing value for --abi" >&2
                usage >&2
                exit 2
            fi
            TARGET_ABI="$2"
            shift
            ;;
        --abi=*)
            TARGET_ABI="${1#--abi=}"
            if [ -z "${TARGET_ABI}" ]; then
                echo "Missing value for --abi" >&2
                usage >&2
                exit 2
            fi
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
    shift
done

case "${TARGET_ABI}" in
    arm64-v8a|x86_64|all) ;;
    *)
        echo "Invalid --abi value: ${TARGET_ABI} (expected arm64-v8a, x86_64, or all)" >&2
        usage >&2
        exit 2
        ;;
esac

if [ "${BUILD_MODE}" = "dev" ]; then
    WORK_DIR="${OUT_DIR}/dev"
    JAR_OUT="${OUT_DIR}/hydraulics-server-dev.jar"
    MODE_STAMPS_DIR="${STAMPS_DIR}/dev"
    BLOOD_MODE_FLAG="--dev"
else
    WORK_DIR="${OUT_DIR}"
    JAR_OUT="${OUT_DIR}/hydraulics-server.jar"
    MODE_STAMPS_DIR="${STAMPS_DIR}"
    BLOOD_MODE_FLAG="--release"
fi

CLASSES_DIR="${WORK_DIR}/classes"
STUBS_DIR="${WORK_DIR}/stubs-classes"
DEX_DIR="${WORK_DIR}/dex"
BIONIC_COMPAT_OBJ="${WORK_DIR}/bionic_compat.o"
X64_WRAPPER="${WORK_DIR}/x86_64-android-cc.sh"
X64_VER_DIR="${WORK_DIR}/x86_64-ver"
NATIVE_ARM64_SO="${WORK_DIR}/libhydraulics_server_arm64.so"
NATIVE_X64_SO="${WORK_DIR}/libhydraulics_server_x86_64.so"

WANT_ARM64=0
WANT_X64=0
if [ "${SKIP_NATIVE}" -eq 0 ]; then
    case "${TARGET_ABI}" in
        arm64-v8a) WANT_ARM64=1 ;;
        x86_64) WANT_X64=1 ;;
        all)
            WANT_ARM64=1
            WANT_X64=1
            ;;
    esac
fi

ARM64_STAMP="${MODE_STAMPS_DIR}/native-arm64-v8a.stamp"
X64_STAMP="${MODE_STAMPS_DIR}/native-x86_64.stamp"
BIONIC_STAMP="${MODE_STAMPS_DIR}/bionic-compat.stamp"
JAVA_STAMP="${MODE_STAMPS_DIR}/java-dex.stamp"
JAR_STAMP="${MODE_STAMPS_DIR}/jar.stamp"

STAGE_DIR=""
JAR_TMP=""
ALIGNED_TMP=""
WRAPPER_TMP=""
BIONIC_OBJ_TMP=""
ARM64_LOG=""
X64_LOG=""
ARM64_DONE_FILE=""
X64_DONE_FILE=""
ARM64_PID=""
X64_PID=""

collect_descendants() {
    local pid="$1"
    local children=""
    if command -v pgrep >/dev/null 2>&1; then
        children="$(pgrep -P "${pid}" 2>/dev/null || true)"
    elif command -v ps >/dev/null 2>&1; then
        children="$(ps -eo pid=,ppid= 2>/dev/null | awk -v p="${pid}" '$2 == p { print $1 }' || true)"
    fi
    local child
    for child in ${children}; do
        collect_descendants "${child}"
        printf '%s\n' "${child}"
    done
}

# Reap a worker process group AND any direct/indirect descendants, even if the
# worker subshell itself has already exited (orphans keep PGID == root_pid under set -m).
reap_tree() {
    local root_pid="$1"
    [ -n "${root_pid}" ] || return 0

    local pids=()
    local p
    if kill -0 "${root_pid}" 2>/dev/null; then
        while IFS= read -r p; do
            [ -n "${p}" ] && pids+=("${p}")
        done < <(collect_descendants "${root_pid}")
        pids+=("${root_pid}")

        kill -STOP -- "-${root_pid}" 2>/dev/null || true
        kill -STOP "${root_pid}" 2>/dev/null || true
        while IFS= read -r p; do
            [ -n "${p}" ] || continue
            local seen=0
            local existing
            for existing in "${pids[@]}"; do
                if [ "${existing}" = "${p}" ]; then
                    seen=1
                    break
                fi
            done
            if [ "${seen}" -eq 0 ]; then
                pids=("${p}" "${pids[@]}")
            fi
        done < <(collect_descendants "${root_pid}")
    fi

    # Terminate the entire process group (catches already-reparented orphans too).
    kill -TERM -- "-${root_pid}" 2>/dev/null || true
    for p in ${pids[@]+"${pids[@]}"}; do
        kill -TERM "${p}" 2>/dev/null || true
    done
    kill -CONT -- "-${root_pid}" 2>/dev/null || true
    kill -CONT "${root_pid}" 2>/dev/null || true

    local i=0
    while [ "${i}" -lt 20 ]; do
        local any_alive=0
        if kill -0 -- "-${root_pid}" 2>/dev/null; then
            any_alive=1
        else
            for p in ${pids[@]+"${pids[@]}"}; do
                if kill -0 "${p}" 2>/dev/null; then
                    any_alive=1
                    break
                fi
            done
        fi
        [ "${any_alive}" -eq 0 ] && break
        sleep 0.05
        i=$((i + 1))
    done

    kill -KILL -- "-${root_pid}" 2>/dev/null || true
    for p in ${pids[@]+"${pids[@]}"}; do
        if kill -0 "${p}" 2>/dev/null; then
            kill -KILL "${p}" 2>/dev/null || true
        fi
    done
    wait "${root_pid}" 2>/dev/null || true
}

acquire_build_lock() {
    mkdir -p "${OUT_DIR}"
    local timeout_s="${HYD_ANDROID_LOCK_TIMEOUT_S:-300}"
    if [ "${HYD_ANDROID_LOCK_PID:-}" = "$$" ]; then
        return 0
    fi
    if command -v flock >/dev/null 2>&1; then
        exec 9>"${LOCK_FILE}"
        if ! flock -n 9; then
            echo "[build-android-server] Waiting for active build lock ${LOCK_FILE}..." >&2
            if ! flock -w "${timeout_s}" 9; then
                echo "[build-android-server] Timed out after ${timeout_s}s waiting for ${LOCK_FILE}" >&2
                exit 1
            fi
        fi
        HYD_ANDROID_LOCK_PID="$$"
        export HYD_ANDROID_LOCK_PID
        return 0
    fi
    # Portable macOS/BSD kernel fcntl.flock fallback: keeps lock FD open across execve (same PID).
    exec "${PYTHON3}" - "${LOCK_FILE}" "${timeout_s}" "${SCRIPT_SELF}" ${ORIG_ARGS[@]+"${ORIG_ARGS[@]}"} <<'PY'
import fcntl
import os
import sys
import time

lock_path = sys.argv[1]
timeout_s = float(sys.argv[2])
script = sys.argv[3]
script_args = sys.argv[4:]

fd = os.open(lock_path, os.O_CREAT | os.O_RDWR, 0o600)
os.set_inheritable(fd, True)
deadline = time.monotonic() + timeout_s
notified = False
while True:
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        break
    except BlockingIOError:
        if not notified:
            sys.stderr.write(f"[build-android-server] Waiting for active build lock {lock_path}...\n")
            sys.stderr.flush()
            notified = True
        if time.monotonic() >= deadline:
            sys.stderr.write(f"[build-android-server] Timed out after {int(timeout_s)}s waiting for {lock_path}\n")
            sys.exit(1)
        time.sleep(0.1)

env = os.environ.copy()
env["HYD_ANDROID_LOCK_PID"] = str(os.getpid())
os.execvpe("/usr/bin/env", ["/usr/bin/env", "bash", script, *script_args], env)
PY
}

cleanup() {
    reap_tree "${ARM64_PID}"
    ARM64_PID=""
    reap_tree "${X64_PID}"
    X64_PID=""
    if [ -n "${JAR_TMP}" ] && [ -f "${JAR_TMP}" ]; then
        rm -f "${JAR_TMP}"
    fi
    if [ -n "${ALIGNED_TMP}" ] && [ -f "${ALIGNED_TMP}" ]; then
        rm -f "${ALIGNED_TMP}"
    fi
    if [ -n "${WRAPPER_TMP}" ] && [ -f "${WRAPPER_TMP}" ]; then
        rm -f "${WRAPPER_TMP}"
    fi
    if [ -n "${BIONIC_OBJ_TMP}" ] && [ -f "${BIONIC_OBJ_TMP}" ]; then
        rm -f "${BIONIC_OBJ_TMP}"
    fi
    if [ -n "${ARM64_LOG}" ] && [ -f "${ARM64_LOG}" ]; then
        rm -f "${ARM64_LOG}"
    fi
    if [ -n "${X64_LOG}" ] && [ -f "${X64_LOG}" ]; then
        rm -f "${X64_LOG}"
    fi
    if [ -n "${ARM64_DONE_FILE}" ]; then
        rm -f "${ARM64_DONE_FILE}" "${ARM64_DONE_FILE}.tmp"
    fi
    if [ -n "${X64_DONE_FILE}" ]; then
        rm -f "${X64_DONE_FILE}" "${X64_DONE_FILE}.tmp"
    fi
    if [ -n "${STAGE_DIR}" ] && [ -d "${STAGE_DIR}" ]; then
        rm -rf "${STAGE_DIR}"
    fi
}

run_clean_env() {
    local env_args=(
        "PATH=${PATH}"
        "HOME=${HOME}"
        "LC_ALL=C"
        "LANG=C"
        "TZ=UTC"
    )
    if [ -n "${USER:-}" ]; then env_args+=("USER=${USER}"); fi
    if [ -n "${TMPDIR:-}" ]; then env_args+=("TMPDIR=${TMPDIR}"); fi
    if [ -n "${ANDROID_NDK_HOME:-}" ]; then env_args+=("ANDROID_NDK_HOME=${ANDROID_NDK_HOME}"); fi
    if [ -n "${ANDROID_HOME:-}" ]; then env_args+=("ANDROID_HOME=${ANDROID_HOME}"); fi
    if [ -n "${ANDROID_SDK_ROOT:-}" ]; then env_args+=("ANDROID_SDK_ROOT=${ANDROID_SDK_ROOT}"); fi
    if [ -n "${JAVA_HOME:-}" ]; then env_args+=("JAVA_HOME=${JAVA_HOME}"); fi
    env -i "${env_args[@]}" "$@"
}

on_signal() {
    local sig_rc="$1"
    cleanup
    exit "${sig_rc}"
}

trap cleanup EXIT
trap 'on_signal 130' INT
trap 'on_signal 143' TERM

stamp_matches() {
    local stamp_file="$1"
    local expected="$2"
    [ -f "${stamp_file}" ] || return 1
    local actual
    actual="$(cat "${stamp_file}")"
    [ "${actual}" = "${expected}" ]
}

write_stamp() {
    local stamp_file="$1"
    local value="$2"
    mkdir -p "$(dirname "${stamp_file}")"
    local tmp="${stamp_file}.tmp.$$"
    printf '%s\n' "${value}" > "${tmp}"
    mv -f "${tmp}" "${stamp_file}"
}

PYTHON3="$(command -v python3 || true)"
[ -n "${PYTHON3}" ] || { echo "python3 not found in PATH" >&2; exit 1; }

# Compute a length-prefixed SHA-256 over metadata strings and sorted files/dirs.
# Usage: compute_hash <meta...> -- <path...>
compute_hash() {
    "${PYTHON3}" - "${ROOT}" "$@" <<'PY'
import hashlib
import os
import pathlib
import sys

root = pathlib.Path(sys.argv[1]).resolve()
args = sys.argv[2:]
if "--" not in args:
    sys.stderr.write("compute_hash: missing '--' separator\n")
    sys.exit(2)
sep = args.index("--")
metas = args[:sep]
targets = args[sep + 1:]

h = hashlib.sha256()

def feed(tag: bytes, payload: bytes) -> None:
    h.update(tag)
    h.update(str(len(payload)).encode("ascii"))
    h.update(b":")
    h.update(payload)
    h.update(b"\n")

def rel_label(path: pathlib.Path) -> str:
    try:
        return path.resolve().relative_to(root).as_posix()
    except ValueError:
        return path.as_posix()

def hash_file(path: pathlib.Path, label: str) -> None:
    data = path.read_bytes()
    feed(b"P", label.encode("utf-8"))
    feed(b"F", data)

for m in metas:
    feed(b"M", m.encode("utf-8"))

for raw in targets:
    p = pathlib.Path(raw)
    if not p.exists():
        feed(b"X", rel_label(p).encode("utf-8"))
    elif p.is_file():
        hash_file(p, rel_label(p))
    elif p.is_dir():
        files = []
        for dirpath, dirnames, filenames in os.walk(p):
            dirnames.sort()
            for fname in sorted(filenames):
                fp = pathlib.Path(dirpath) / fname
                if fp.is_file():
                    files.append((rel_label(fp), fp))
        files.sort(key=lambda item: item[0])
        for label, fp in files:
            hash_file(fp, label)
    else:
        feed(b"O", rel_label(p).encode("utf-8"))

print(h.hexdigest())
PY
}

file_fingerprint() {
    "${PYTHON3}" - "$1" <<'PY'
import os
import pathlib
import sys

p = pathlib.Path(sys.argv[1])
st = os.stat(p)
print(f"{p.resolve()}:{st.st_size}:{st.st_mtime_ns}")
PY
}

sha256_file() {
    local target="$1"
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "${target}" | awk '{print $1}'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "${target}" | awk '{print $1}'
    else
        "${PYTHON3}" -c 'import hashlib, sys; print(hashlib.sha256(open(sys.argv[1], "rb").read()).hexdigest())' "${target}"
    fi
}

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
        return 1
    fi
    if ! printf '%s\n' "${dyn_syms}" | awk '
        $4 == "FUNC" && $5 == "GLOBAL" && $6 == "DEFAULT" && $7 != "UND" && ($8 == "JNI_OnLoad" || $8 ~ /^JNI_OnLoad@/) { found = 1 }
        END { exit(found ? 0 : 1) }
    '; then
        echo "ELF verification failed for ${label}: defined global default JNI_OnLoad not exported in ${so_path}" >&2
        return 1
    fi
    local dynamic_sec
    if ! dynamic_sec="$("${readelf_bin}" -d "${so_path}")"; then
        echo "ELF verification failed for ${label}: readelf -d failed on ${so_path}" >&2
        return 1
    fi
    local bad_needed
    bad_needed="$(printf '%s\n' "${dynamic_sec}" | grep '(NEEDED)' | grep -E 'libc\.so\.6|ld-linux|libpthread\.so\.0|librt\.so\.1' || true)"
    if [ -n "${bad_needed}" ]; then
        echo "ELF verification failed for ${label}: unexpected glibc NEEDED entries:" >&2
        echo "${bad_needed}" >&2
        return 1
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

write_x64_wrapper() {
    local x64_clang="$1"
    mkdir -p "${WORK_DIR}" "${X64_VER_DIR}"
    WRAPPER_TMP="${WORK_DIR}/.x86_64-android-cc.$$.sh"
    cat > "${WRAPPER_TMP}" <<EOF
#!/usr/bin/env bash
set -euo pipefail
filtered=()
is_shared=0
is_compile=0
has_ll=0
ver_idx=0
mkdir -p "${X64_VER_DIR}"
for arg in "\$@"; do
    case "\${arg}" in
        -lpthread|-lrt) continue ;;
        --target=*) continue ;;
        -c) is_compile=1 ;;
        -shared) is_shared=1 ;;
        *.ll) has_ll=1 ;;
        --version-script=*)
            src_ver="\${arg#--version-script=}"
            new_ver="${X64_VER_DIR}/android_\${ver_idx}.ver"
            ver_idx=\$((ver_idx + 1))
            new_ver_tmp="\${new_ver}.tmp.\$\$"
            awk '{
                print
                if (\$0 ~ /^[[:space:]]*global:[[:space:]]*\$/) {
                    print "    JNI_OnLoad;"
                    print "    JNI_OnUnload;"
                }
            }' "\${src_ver}" > "\${new_ver_tmp}"
            if [ -f "\${new_ver}" ] && cmp -s "\${new_ver_tmp}" "\${new_ver}"; then
                rm -f "\${new_ver_tmp}"
            else
                mv -f "\${new_ver_tmp}" "\${new_ver}"
            fi
            filtered+=("--version-script=\${new_ver}")
            continue
            ;;
    esac
    filtered+=("\${arg}")
done
if [ "\${is_shared}" -eq 1 ]; then
    exec "${x64_clang}" "\${filtered[@]+"\${filtered[@]}"}" "${BIONIC_COMPAT_OBJ}" -llog -landroid -lmediandk -Wl,-z,max-page-size=16384
elif [ "\${is_compile}" -eq 1 ] && [ "\${has_ll}" -eq 1 ]; then
    exec "${x64_clang}" -femulated-tls "\${filtered[@]+"\${filtered[@]}"}"
else
    exec "${x64_clang}" "\${filtered[@]+"\${filtered[@]}"}"
fi
EOF
    if [ -f "${X64_WRAPPER}" ] && cmp -s "${WRAPPER_TMP}" "${X64_WRAPPER}"; then
        rm -f "${WRAPPER_TMP}"
        WRAPPER_TMP=""
        if [ ! -x "${X64_WRAPPER}" ]; then
            chmod 755 "${X64_WRAPPER}"
        fi
    else
        chmod 755 "${WRAPPER_TMP}"
        mv -f "${WRAPPER_TMP}" "${X64_WRAPPER}"
        WRAPPER_TMP=""
    fi
}

ensure_bionic_compat_obj() {
    local x64_clang="$1"
    local x64_clang_ver="$2"
    local x64_clang_sha256="$3"
    local ndk_clang_fp="$4"
    local bionic_inputs=("${BIONIC_COMPAT_C}" "${SCRIPT_SELF}")
    if [ -f "${NDK_SOURCE_PROPS}" ]; then
        bionic_inputs+=("${NDK_SOURCE_PROPS}")
    fi
    local bionic_hash
    bionic_hash="$(compute_hash \
        "kind=bionic-compat" \
        "clang=${x64_clang}" \
        "clang_ver=${x64_clang_ver}" \
        "clang_sha256=${x64_clang_sha256}" \
        "ndk_clang_fp=${ndk_clang_fp}" \
        "flags=-fPIC -O2 -std=c11 -Wall -Wextra -Werror" \
        -- "${bionic_inputs[@]}")"
    if [ "${FORCE_REBUILD}" -eq 0 ] && [ -f "${BIONIC_COMPAT_OBJ}" ] && stamp_matches "${BIONIC_STAMP}" "${bionic_hash}"; then
        echo "[build-android-server] bionic_compat.o up to date"
        return 0
    fi
    rm -f "${BIONIC_STAMP}"
    BIONIC_OBJ_TMP="${BIONIC_COMPAT_OBJ}.tmp.$$"
    run_clean_env "${x64_clang}" -fPIC -O2 -std=c11 -Wall -Wextra -Werror -c "${BIONIC_COMPAT_C}" -o "${BIONIC_OBJ_TMP}"
    mv -f "${BIONIC_OBJ_TMP}" "${BIONIC_COMPAT_OBJ}"
    BIONIC_OBJ_TMP=""
    write_stamp "${BIONIC_STAMP}" "${bionic_hash}"
}

build_arm64_so() {
    local arm64_db="$1"
    local arm64_hash="$2"
    local readelf_bin="$3"
    echo "[build-android-server] Building arm64-v8a (${BUILD_MODE}) Blood cdylib with NDK ${ANDROID_NDK_HOME}..."
    rm -f "${ARM64_STAMP}"
    (
        cd "${ROOT}"
        run_clean_env "BLOOD_DAEMON=0" "BLOOD_DB=${arm64_db}" \
            "${BLOOD_BIN}" build "${BLOOD_MODE_FLAG}" --target android-arm64 --emit cdylib android/server -o "${NATIVE_ARM64_SO}"
    )
    if [ ! -f "${NATIVE_ARM64_SO}" ]; then
        echo "Expected native library was not produced: ${NATIVE_ARM64_SO}" >&2
        exit 1
    fi
    verify_so "${NATIVE_ARM64_SO}" "arm64-v8a (${BUILD_MODE})" "${readelf_bin}"
    write_stamp "${ARM64_STAMP}" "${arm64_hash}"
}

build_x64_so() {
    local x64_db="$1"
    local x64_hash="$2"
    local readelf_bin="$3"
    local x64_clang="$4"
    local x64_clang_ver="$5"
    local x64_clang_sha256="$6"
    local ndk_clang_fp="$7"
    ensure_bionic_compat_obj "${x64_clang}" "${x64_clang_ver}" "${x64_clang_sha256}" "${ndk_clang_fp}"
    echo "[build-android-server] Building x86_64 (${BUILD_MODE}) Blood cdylib via NDK x86_64-linux-android28-clang..."
    rm -f "${X64_STAMP}"
    (
        cd "${ROOT}"
        run_clean_env "BLOOD_DAEMON=0" "BLOOD_DB=${x64_db}" "BLOOD_CC=${X64_WRAPPER}" \
            "${BLOOD_BIN}" build "${BLOOD_MODE_FLAG}" --target linux-x64 --emit cdylib android/server -o "${NATIVE_X64_SO}"
    )
    if [ ! -f "${NATIVE_X64_SO}" ]; then
        echo "Expected native library was not produced: ${NATIVE_X64_SO}" >&2
        exit 1
    fi
    verify_so "${NATIVE_X64_SO}" "x86_64 (${BUILD_MODE})" "${readelf_bin}"
    write_stamp "${X64_STAMP}" "${x64_hash}"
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

acquire_build_lock
mkdir -p "${OUT_DIR}" "${WORK_DIR}" "${STAMPS_DIR}" "${MODE_STAMPS_DIR}"

NATIVE_REBUILT=0
if [ "${SKIP_NATIVE}" -eq 0 ]; then
    ANDROID_NDK_HOME="$(find_ndk)"
    export ANDROID_NDK_HOME
    if [ ! -d "${NATIVE_PKG_DIR}" ]; then
        echo "Native server directory missing: ${NATIVE_PKG_DIR} (use --skip-native for Java-only builds)" >&2
        exit 1
    fi
    BLOOD_BIN="$(command -v blood || true)"
    [ -n "${BLOOD_BIN}" ] || { echo "blood not found in PATH" >&2; exit 1; }
    BLOOD_VERSION="$(run_clean_env "${BLOOD_BIN}" --version 2>&1)"
    BLOOD_BIN_FP="$(file_fingerprint "${BLOOD_BIN}")"
    HOST_TAG="$(find_ndk_host_tag "${ANDROID_NDK_HOME}")"
    NDK_BIN="${ANDROID_NDK_HOME}/toolchains/llvm/prebuilt/${HOST_TAG}/bin"
    NDK_SOURCE_PROPS="${ANDROID_NDK_HOME}/source.properties"
    NDK_CLANG_FP="missing"
    if [ -e "${NDK_BIN}/clang" ]; then
        NDK_CLANG_FP="$(file_fingerprint "${NDK_BIN}/clang")"
    fi
    READELF_BIN=""
    if [ -x "${NDK_BIN}/llvm-readelf" ]; then
        READELF_BIN="${NDK_BIN}/llvm-readelf"
    elif command -v readelf >/dev/null 2>&1; then
        READELF_BIN="$(command -v readelf)"
    fi

    NATIVE_INPUT_PATHS=(
        "${NATIVE_PKG_DIR}"
        "${ROOT}/pkg/proto"
        "${ROOT}/pkg/core"
        "${ROOT}/workspace.blood"
        "${ROOT}/package.lock"
        "${SCRIPT_SELF}"
    )
    if [ -f "${NDK_SOURCE_PROPS}" ]; then
        NATIVE_INPUT_PATHS+=("${NDK_SOURCE_PROPS}")
    fi

    NEED_ARM64=0
    ARM64_HASH=""
    if [ "${WANT_ARM64}" -eq 1 ]; then
        ARM64_CLANG="${NDK_BIN}/aarch64-linux-android28-clang"
        if [ ! -x "${ARM64_CLANG}" ]; then
            ARM64_CLANG="${NDK_BIN}/clang"
        fi
        if [ ! -x "${ARM64_CLANG}" ]; then
            echo "Missing NDK arm64 clang compiler under ${NDK_BIN}" >&2
            exit 1
        fi
        ARM64_CLANG_VER="$(run_clean_env "${ARM64_CLANG}" --version 2>&1 | head -n 1)"
        ARM64_CLANG_SHA256="$(sha256_file "${ARM64_CLANG}")"
        ARM64_HASH="$(compute_hash \
            "kind=native" \
            "abi=arm64-v8a" \
            "mode=${BUILD_MODE}" \
            "blood_mode_flag=${BLOOD_MODE_FLAG}" \
            "target=android-arm64" \
            "blood_version=${BLOOD_VERSION}" \
            "blood_bin_fp=${BLOOD_BIN_FP}" \
            "ndk=${ANDROID_NDK_HOME}" \
            "host_tag=${HOST_TAG}" \
            "arm64_clang=${ARM64_CLANG}" \
            "arm64_clang_ver=${ARM64_CLANG_VER}" \
            "arm64_clang_sha256=${ARM64_CLANG_SHA256}" \
            "ndk_clang_fp=${NDK_CLANG_FP}" \
            -- "${NATIVE_INPUT_PATHS[@]}")"
        if [ "${FORCE_REBUILD}" -eq 0 ] && [ -f "${NATIVE_ARM64_SO}" ] && stamp_matches "${ARM64_STAMP}" "${ARM64_HASH}"; then
            echo "[build-android-server] Native arm64-v8a (${BUILD_MODE}) up to date"
        else
            NEED_ARM64=1
        fi
    fi

    NEED_X64=0
    X64_HASH=""
    X64_CLANG=""
    X64_CLANG_VER=""
    X64_CLANG_SHA256=""
    if [ "${WANT_X64}" -eq 1 ]; then
        X64_CLANG="${NDK_BIN}/x86_64-linux-android28-clang"
        if [ ! -x "${X64_CLANG}" ]; then
            echo "Missing NDK x86_64 clang compiler: ${X64_CLANG}" >&2
            exit 1
        fi
        if [ ! -f "${BIONIC_COMPAT_C}" ]; then
            echo "Missing Bionic compatibility shim: ${BIONIC_COMPAT_C}" >&2
            exit 1
        fi
        write_x64_wrapper "${X64_CLANG}"
        X64_WRAPPER_HASH="$(sha256_file "${X64_WRAPPER}")"
        X64_CLANG_VER="$(run_clean_env "${X64_CLANG}" --version 2>&1 | head -n 1)"
        X64_CLANG_SHA256="$(sha256_file "${X64_CLANG}")"
        X64_HASH="$(compute_hash \
            "kind=native" \
            "abi=x86_64" \
            "mode=${BUILD_MODE}" \
            "blood_mode_flag=${BLOOD_MODE_FLAG}" \
            "target=linux-x64" \
            "blood_version=${BLOOD_VERSION}" \
            "blood_bin_fp=${BLOOD_BIN_FP}" \
            "ndk=${ANDROID_NDK_HOME}" \
            "host_tag=${HOST_TAG}" \
            "x64_clang=${X64_CLANG}" \
            "x64_clang_ver=${X64_CLANG_VER}" \
            "x64_clang_sha256=${X64_CLANG_SHA256}" \
            "ndk_clang_fp=${NDK_CLANG_FP}" \
            "x64_wrapper_hash=${X64_WRAPPER_HASH}" \
            -- "${NATIVE_INPUT_PATHS[@]}")"
        if [ "${FORCE_REBUILD}" -eq 0 ] && [ -f "${NATIVE_X64_SO}" ] && stamp_matches "${X64_STAMP}" "${X64_HASH}"; then
            echo "[build-android-server] Native x86_64 (${BUILD_MODE}) up to date"
        else
            NEED_X64=1
        fi
    fi

    if [ "${NEED_ARM64}" -eq 1 ] || [ "${NEED_X64}" -eq 1 ]; then
        BLOOD_DB_ROOT="${XDG_CACHE_HOME:-${HOME}/.cache}/hydraulics-android-db"
        mkdir -p "${BLOOD_DB_ROOT}"
        chmod 0700 "${BLOOD_DB_ROOT}"
        BLOOD_DB_ROOT_REAL="$(cd "${BLOOD_DB_ROOT}" && pwd -P)"
        ROOT_REAL="$(cd "${ROOT}" && pwd -P)"
        case "${BLOOD_DB_ROOT_REAL}/" in
            "${ROOT_REAL}/"*)
                echo "BLOOD_DB root (${BLOOD_DB_ROOT_REAL}) must be outside Git checkout (${ROOT_REAL})" >&2
                exit 1
                ;;
        esac
        ARM64_DB="${BLOOD_DB_ROOT_REAL}/arm64-v8a"
        X64_DB="${BLOOD_DB_ROOT_REAL}/x86_64"
        mkdir -p "${ARM64_DB}" "${X64_DB}"
        chmod 0700 "${ARM64_DB}" "${X64_DB}"

        NATIVE_REBUILT=1
        if [ "${NEED_ARM64}" -eq 1 ] && [ "${NEED_X64}" -eq 1 ]; then
            echo "[build-android-server] Building arm64-v8a and x86_64 (${BUILD_MODE}) in parallel..."
            ARM64_LOG="${WORK_DIR}/.build-arm64-v8a.$$.log"
            X64_LOG="${WORK_DIR}/.build-x86_64.$$.log"
            ARM64_DONE_FILE="${WORK_DIR}/.done-arm64-v8a.$$"
            X64_DONE_FILE="${WORK_DIR}/.done-x86_64.$$"
            rm -f "${ARM64_DONE_FILE}" "${ARM64_DONE_FILE}.tmp" "${X64_DONE_FILE}" "${X64_DONE_FILE}.tmp"
            set -m
            (
                set -euo pipefail
                trap 'printf "%s\n" "$?" > "${ARM64_DONE_FILE}.tmp" && mv -f "${ARM64_DONE_FILE}.tmp" "${ARM64_DONE_FILE}"' EXIT
                build_arm64_so "${ARM64_DB}" "${ARM64_HASH}" "${READELF_BIN}"
            ) </dev/null >"${ARM64_LOG}" 2>&1 &
            ARM64_PID=$!
            (
                set -euo pipefail
                trap 'printf "%s\n" "$?" > "${X64_DONE_FILE}.tmp" && mv -f "${X64_DONE_FILE}.tmp" "${X64_DONE_FILE}"' EXIT
                build_x64_so "${X64_DB}" "${X64_HASH}" "${READELF_BIN}" "${X64_CLANG}" "${X64_CLANG_VER}" "${X64_CLANG_SHA256}" "${NDK_CLANG_FP}"
            ) </dev/null >"${X64_LOG}" 2>&1 &
            X64_PID=$!
            set +m

            worker_exited() {
                local pid="$1"
                local done_file="$2"
                if [ -f "${done_file}" ]; then
                    return 0
                fi
                if ! kill -0 "${pid}" 2>/dev/null; then
                    return 0
                fi
                local stat_char=""
                stat_char="$(ps -o stat= -p "${pid}" 2>/dev/null | tr -d ' \t\n' | cut -c1 || true)"
                [ -z "${stat_char}" ] || [ "${stat_char}" = "Z" ]
            }

            ARM64_DONE=0
            X64_DONE=0
            ARM64_RC=0
            X64_RC=0
            while [ "${ARM64_DONE}" -eq 0 ] || [ "${X64_DONE}" -eq 0 ]; do
                if [ "${ARM64_DONE}" -eq 0 ] && worker_exited "${ARM64_PID}" "${ARM64_DONE_FILE}"; then
                    wait "${ARM64_PID}" || ARM64_RC=$?
                    reap_tree "${ARM64_PID}"
                    ARM64_PID=""
                    ARM64_DONE=1
                    if [ "${ARM64_RC}" -ne 0 ]; then
                        if [ "${X64_DONE}" -eq 0 ] && [ -n "${X64_PID}" ]; then
                            reap_tree "${X64_PID}"
                            X64_PID=""
                            X64_DONE=1
                            X64_RC=1
                        fi
                        break
                    fi
                fi
                if [ "${X64_DONE}" -eq 0 ] && worker_exited "${X64_PID}" "${X64_DONE_FILE}"; then
                    wait "${X64_PID}" || X64_RC=$?
                    reap_tree "${X64_PID}"
                    X64_PID=""
                    X64_DONE=1
                    if [ "${X64_RC}" -ne 0 ]; then
                        if [ "${ARM64_DONE}" -eq 0 ] && [ -n "${ARM64_PID}" ]; then
                            reap_tree "${ARM64_PID}"
                            ARM64_PID=""
                            ARM64_DONE=1
                            ARM64_RC=1
                        fi
                        break
                    fi
                fi
                if [ "${ARM64_DONE}" -eq 0 ] || [ "${X64_DONE}" -eq 0 ]; then
                    sleep 0.05
                fi
            done

            if [ "${ARM64_RC}" -eq 0 ]; then
                cat "${ARM64_LOG}"
            else
                echo "[build-android-server] arm64-v8a build FAILED (exit ${ARM64_RC}):" >&2
                cat "${ARM64_LOG}" >&2
            fi
            if [ "${X64_RC}" -eq 0 ]; then
                cat "${X64_LOG}"
            else
                echo "[build-android-server] x86_64 build FAILED (exit ${X64_RC}):" >&2
                cat "${X64_LOG}" >&2
            fi
            rm -f "${ARM64_LOG}" "${X64_LOG}" "${ARM64_DONE_FILE}" "${ARM64_DONE_FILE}.tmp" "${X64_DONE_FILE}" "${X64_DONE_FILE}.tmp"
            ARM64_LOG=""
            X64_LOG=""
            ARM64_DONE_FILE=""
            X64_DONE_FILE=""
            if [ "${ARM64_RC}" -ne 0 ] || [ "${X64_RC}" -ne 0 ]; then
                exit 1
            fi
        elif [ "${NEED_ARM64}" -eq 1 ]; then
            build_arm64_so "${ARM64_DB}" "${ARM64_HASH}" "${READELF_BIN}"
        else
            build_x64_so "${X64_DB}" "${X64_HASH}" "${READELF_BIN}" "${X64_CLANG}" "${X64_CLANG_VER}" "${X64_CLANG_SHA256}" "${NDK_CLANG_FP}"
        fi
    fi
else
    echo "[build-android-server] Skipping native build (--skip-native)"
fi

ANDROID_JAR_FP="$(file_fingerprint "${ANDROID_JAR}")"
JAVAC_VER="$(run_clean_env "${JAVAC}" -version 2>&1 | head -n 1)"
D8_FP="$(file_fingerprint "${D8}")"
D8_VER="$(run_clean_env "${D8}" --version 2>&1 | head -n 1 || true)"
D8_JAR="$(dirname "${D8}")/lib/d8.jar"
D8_JAR_FP="none"
if [ -f "${D8_JAR}" ]; then
    D8_JAR_FP="$(file_fingerprint "${D8_JAR}")"
fi

STUB_SOURCES=()
if [ -d "${JAVA_SHIM_DIR}/stubs" ]; then
    while IFS= read -r src; do
        [ -n "${src}" ] && STUB_SOURCES+=("${src}")
    done < <(find "${JAVA_SHIM_DIR}/stubs" -name '*.java' | sort)
fi
JAVA_SOURCES=()
while IFS= read -r src; do
    [ -n "${src}" ] && JAVA_SOURCES+=("${src}")
done < <(find "${JAVA_SHIM_DIR}/src" -name '*.java' | sort)

if [ "${#JAVA_SOURCES[@]}" -eq 0 ]; then
    echo "No Java sources found under ${JAVA_SHIM_DIR}/src" >&2
    exit 1
fi

JAVA_HASH_INPUTS=("${JAVA_SOURCES[@]}" "${SCRIPT_SELF}")
if [ "${#STUB_SOURCES[@]}" -gt 0 ]; then
    JAVA_HASH_INPUTS+=("${STUB_SOURCES[@]}")
fi
JAVA_HASH="$(compute_hash \
    "kind=java-dex" \
    "android_jar=${ANDROID_JAR_FP}" \
    "javac=${JAVAC}" \
    "javac_ver=${JAVAC_VER}" \
    "d8=${D8_FP}" \
    "d8_ver=${D8_VER}" \
    "d8_jar=${D8_JAR_FP}" \
    "release=11" \
    "min_api=26" \
    -- "${JAVA_HASH_INPUTS[@]}")"

JAVA_REBUILT=0
if [ "${FORCE_REBUILD}" -eq 0 ] && [ -f "${DEX_DIR}/classes.dex" ] && stamp_matches "${JAVA_STAMP}" "${JAVA_HASH}"; then
    echo "[build-android-server] Java/DEX up to date"
else
    JAVA_REBUILT=1
    rm -f "${JAVA_STAMP}"
    rm -rf "${CLASSES_DIR}" "${STUBS_DIR}" "${DEX_DIR}"
    mkdir -p "${CLASSES_DIR}" "${STUBS_DIR}" "${DEX_DIR}"

    echo "[build-android-server] Compiling ${#STUB_SOURCES[@]} compile-only stub(s) and ${#JAVA_SOURCES[@]} shim source(s) against ${ANDROID_JAR}..."
    if [ "${#STUB_SOURCES[@]}" -gt 0 ]; then
        run_clean_env "${JAVAC}" -encoding UTF-8 --release 11 -Xlint:all -Werror -cp "${ANDROID_JAR}" -d "${STUBS_DIR}" "${STUB_SOURCES[@]}"
        run_clean_env "${JAVAC}" -encoding UTF-8 --release 11 -Xlint:all,-classfile -Werror -cp "${ANDROID_JAR}:${STUBS_DIR}" -d "${CLASSES_DIR}" "${JAVA_SOURCES[@]}"
    else
        run_clean_env "${JAVAC}" -encoding UTF-8 --release 11 -Xlint:all,-classfile -Werror -cp "${ANDROID_JAR}" -d "${CLASSES_DIR}" "${JAVA_SOURCES[@]}"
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
    run_clean_env "${D8}" --min-api 26 --lib "${ANDROID_JAR}" --output "${DEX_DIR}" "${CLASS_FILES[@]}"

    if [ ! -f "${DEX_DIR}/classes.dex" ]; then
        echo "Expected classes.dex was not produced by d8" >&2
        exit 1
    fi
    write_stamp "${JAVA_STAMP}" "${JAVA_HASH}"
fi

SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-$(git -C "${ROOT}" log -1 --format=%ct 2>/dev/null || echo 1704067200)}"
if ! printf '%s' "${SOURCE_DATE_EPOCH}" | grep -Eq '^[0-9]+$' || [ "${SOURCE_DATE_EPOCH}" -lt 315532800 ]; then
    SOURCE_DATE_EPOCH=1704067200
fi

normalize_mtime() {
    local target="$1"
    "${PYTHON3}" -c 'import os, sys; ts = int(sys.argv[1]); os.utime(sys.argv[2], (ts, ts))' "${SOURCE_DATE_EPOCH}" "${target}"
}

DEX_SHA256="$(sha256_file "${DEX_DIR}/classes.dex")"
ARM64_SO_SHA256="omitted"
X64_SO_SHA256="omitted"
if [ "${WANT_ARM64}" -eq 1 ]; then
    ARM64_SO_SHA256="$(sha256_file "${NATIVE_ARM64_SO}")"
fi
if [ "${WANT_X64}" -eq 1 ]; then
    X64_SO_SHA256="$(sha256_file "${NATIVE_X64_SO}")"
fi

ZIPALIGN_FP="$(file_fingerprint "${ZIPALIGN}")"
ZIP_VER="$(run_clean_env "${ZIP}" -v 2>&1 | head -n 2 | tr '\n' ' ' || true)"
JAR_HASH="$(compute_hash \
    "kind=jar" \
    "skip_native=${SKIP_NATIVE}" \
    "target_abi=${TARGET_ABI}" \
    "build_mode=${BUILD_MODE}" \
    "source_date_epoch=${SOURCE_DATE_EPOCH}" \
    "zipalign=${ZIPALIGN_FP}" \
    "zip=${ZIP}" \
    "zip_ver=${ZIP_VER}" \
    "marker_rel=${MARKER_REL}" \
    "marker_content=${MARKER_CONTENT}" \
    "classes_dex_sha256=${DEX_SHA256}" \
    "arm64_so_sha256=${ARM64_SO_SHA256}" \
    "x64_so_sha256=${X64_SO_SHA256}" \
    -- "${SCRIPT_SELF}")"

if [ "${FORCE_REBUILD}" -eq 0 ] && [ -f "${JAR_OUT}" ] && [ "${NATIVE_REBUILT}" -eq 0 ] && [ "${JAVA_REBUILT}" -eq 0 ] && stamp_matches "${JAR_STAMP}" "${JAR_HASH}"; then
    JAR_SHA256="$(sha256_file "${JAR_OUT}")"
    echo "[build-android-server] ${JAR_OUT} up to date (${BUILD_MODE}, abi=${TARGET_ABI}, SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH} sha256=${JAR_SHA256})"
    exit 0
fi

JAR_TMP="${WORK_DIR}/.hydraulics-server-unaligned.$$.jar"
ALIGNED_TMP="${WORK_DIR}/.hydraulics-server-aligned.$$.jar"
rm -f "${JAR_TMP}" "${ALIGNED_TMP}"
echo "[build-android-server] Packaging ${JAR_OUT} (${BUILD_MODE}, abi=${TARGET_ABI})..."
chmod 644 "${DEX_DIR}/classes.dex"
normalize_mtime "${DEX_DIR}/classes.dex"
(
    cd "${DEX_DIR}"
    run_clean_env "${ZIP}" -q -X -9 "${JAR_TMP}" classes.dex
)

STAGE_DIR="${WORK_DIR}/.jar-stage.$$"
rm -rf "${STAGE_DIR}"
mkdir -p "${STAGE_DIR}/META-INF"
printf '%s\n' "${MARKER_CONTENT}" > "${STAGE_DIR}/${MARKER_REL}"
chmod 644 "${STAGE_DIR}/${MARKER_REL}"
normalize_mtime "${STAGE_DIR}/${MARKER_REL}"
STORED_ENTRIES=("${MARKER_REL}")
SO_ENTRIES=()
if [ "${WANT_ARM64}" -eq 1 ]; then
    mkdir -p "${STAGE_DIR}/lib/arm64-v8a"
    cp "${NATIVE_ARM64_SO}" "${STAGE_DIR}/lib/arm64-v8a/libhydraulics_server.so"
    chmod 644 "${STAGE_DIR}/lib/arm64-v8a/libhydraulics_server.so"
    normalize_mtime "${STAGE_DIR}/lib/arm64-v8a/libhydraulics_server.so"
    SO_ENTRIES+=("lib/arm64-v8a/libhydraulics_server.so")
fi
if [ "${WANT_X64}" -eq 1 ]; then
    mkdir -p "${STAGE_DIR}/lib/x86_64"
    cp "${NATIVE_X64_SO}" "${STAGE_DIR}/lib/x86_64/libhydraulics_server.so"
    chmod 644 "${STAGE_DIR}/lib/x86_64/libhydraulics_server.so"
    normalize_mtime "${STAGE_DIR}/lib/x86_64/libhydraulics_server.so"
    SO_ENTRIES+=("lib/x86_64/libhydraulics_server.so")
fi
if [ "${#SO_ENTRIES[@]}" -gt 0 ]; then
    STORED_ENTRIES+=("${SO_ENTRIES[@]}")
fi
(
    cd "${STAGE_DIR}"
    run_clean_env "${ZIP}" -q -X -0 "${JAR_TMP}" "${STORED_ENTRIES[@]}"
)
rm -rf "${STAGE_DIR}"
STAGE_DIR=""

run_clean_env "${ZIPALIGN}" -P 16 -f 4 "${JAR_TMP}" "${ALIGNED_TMP}"
rm -f "${JAR_TMP}"
JAR_TMP=""
if ! run_clean_env "${ZIPALIGN}" -c -P 16 4 "${ALIGNED_TMP}"; then
    rm -f "${ALIGNED_TMP}"
    ALIGNED_TMP=""
    echo "zipalign verification failed (-c -P 16 4); leaving ${JAR_OUT} untouched" >&2
    exit 1
fi
HAS_MARKER=0
if command -v unzip >/dev/null 2>&1; then
    if unzip -Z1 "${ALIGNED_TMP}" | grep -Fxq "${MARKER_REL}"; then
        HAS_MARKER=1
    fi
elif "${PYTHON3}" -c 'import sys, zipfile; sys.exit(0 if sys.argv[2] in zipfile.ZipFile(sys.argv[1]).namelist() else 1)' "${ALIGNED_TMP}" "${MARKER_REL}"; then
    HAS_MARKER=1
fi
if [ "${HAS_MARKER}" -ne 1 ]; then
    rm -f "${ALIGNED_TMP}"
    ALIGNED_TMP=""
    echo "JAR marker verification failed: missing ${MARKER_REL}; leaving ${JAR_OUT} untouched" >&2
    exit 1
fi
rm -f "${JAR_STAMP}"
mv -f "${ALIGNED_TMP}" "${JAR_OUT}"
ALIGNED_TMP=""
write_stamp "${JAR_STAMP}" "${JAR_HASH}"
JAR_SHA256="$(sha256_file "${JAR_OUT}")"
if [ "${#SO_ENTRIES[@]}" -gt 0 ]; then
    echo "[build-android-server] Packaged & 16 KB zipaligned classes.dex + ${MARKER_REL} + uncompressed ${SO_ENTRIES[*]} -> ${JAR_OUT} (${BUILD_MODE}, SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH} sha256=${JAR_SHA256})"
else
    echo "[build-android-server] Packaged & 16 KB zipaligned classes.dex + ${MARKER_REL} (--skip-native; native .so omitted) -> ${JAR_OUT} (${BUILD_MODE}, SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH} sha256=${JAR_SHA256})"
fi
