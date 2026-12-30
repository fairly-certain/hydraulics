#!/usr/bin/env bash
set -euo pipefail

unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE GIT_CONFIG_PARAMETERS GIT_CONFIG_COUNT
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1

SCRIPT_DIR="$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)"
CHECK_TIER="${SCRIPT_DIR}/check-tier.sh"
TEST_SCRIPT="${SCRIPT_DIR}/test-check-tier.sh"
FAKE_BLOOD="/fake/bin/blood"

TMP_ROOT="$(mktemp -d "${TMPDIR:-/tmp}/hydraulics-check-tier.XXXXXX")"
cleanup() {
    rm -rf "$TMP_ROOT"
}
trap cleanup EXIT INT TERM

passed=0
total=0
failed=0

record_pass() {
    total=$((total + 1))
    passed=$((passed + 1))
    printf 'PASS: %s\n' "$1"
}

record_fail() {
    total=$((total + 1))
    failed=$((failed + 1))
    printf 'FAIL: %s\n' "$1" >&2
    shift
    for line in "$@"; do
        printf '  %s\n' "$line" >&2
    done
}

REPO=""
make_repo() {
    local slug="$1"
    REPO="${TMP_ROOT}/repo-${slug}"
    mkdir -p \
        "$REPO/pkg/proto" \
        "$REPO/pkg/core" \
        "$REPO/pkg/adb" \
        "$REPO/pkg/media" \
        "$REPO/pkg/media_native/c/tests" \
        "$REPO/pkg/client" \
        "$REPO/pkg/host" \
        "$REPO/apps/hydraulics" \
        "$REPO/android/server/c" \
        "$REPO/android/java-shim/src/com/hydraulics/server" \
        "$REPO/harness/benchmarks" \
        "$REPO/docs" \
        "$REPO/scripts" \
        "$REPO/native" \
        "$REPO/include"
    git -C "$REPO" init -q
    git -C "$REPO" symbolic-ref HEAD refs/heads/main
    git -C "$REPO" config user.name "Test User"
    git -C "$REPO" config user.email "test@example.test"
    git -C "$REPO" config commit.gpgsign false
    git -C "$REPO" config tag.gpgSign false

    printf 'Workspace {}\n' > "$REPO/workspace.blood"
    printf 'lock\n' > "$REPO/package.lock"
    printf '{"lexicon": true, "cache_keys": true}\n' > "$REPO/blood-lint.json"
    printf 'all:\n' > "$REPO/Makefile"
    printf '#!/usr/bin/env bash\n' > "$REPO/scripts/check-tier.sh"
    printf '# Hydraulics\n' > "$REPO/README.md"
    printf '# Notes\n' > "$REPO/docs/notes.md"
    printf 'fn proto() {}\n' > "$REPO/pkg/proto/proto.blood"
    printf 'pub const HYD1_MAGIC: u32 = 1u32\n' > "$REPO/pkg/proto/hyd1.blood"
    printf 'fn core() {}\n' > "$REPO/pkg/core/core.blood"
    printf 'fn adb() {}\n' > "$REPO/pkg/adb/adb.blood"
    printf 'fn media() {}\n' > "$REPO/pkg/media/media.blood"
    printf 'fn native() {}\n' > "$REPO/pkg/media_native/media_native.blood"
    printf 'int c_shim(void);\n' > "$REPO/pkg/media_native/c/hydraulics_wl_csd.c"
    printf 'fn client() {}\n' > "$REPO/pkg/client/client.blood"
    printf 'fn host() {}\n' > "$REPO/pkg/host/host.blood"
    printf 'fn main() {}\n' > "$REPO/apps/hydraulics/main.blood"
    printf 'fn srv() {}\n' > "$REPO/android/server/exports.blood"
    printf 'int hyd1(void);\n' > "$REPO/android/server/c/hyd_hyd1.c"
    printf 'class ShimLogic {}\n' > "$REPO/android/java-shim/src/com/hydraulics/server/ShimLogic.java"
    printf 'print("bench")\n' > "$REPO/harness/benchmarks/bench_v2_rpc.py"
    printf 'assert True\n' > "$REPO/harness/benchmarks/test_bench_v2_rpc.py"
    printf 'fn other() {}\n' > "$REPO/native/other.blood"
    printf 'int ext(void);\n' > "$REPO/include/ext.h"

    git -C "$REPO" add -A
    git -C "$REPO" -c commit.gpgsign=false -c tag.gpgSign=false commit -q -m "initial"
    git -C "$REPO" update-ref refs/remotes/origin/main HEAD
}

OUT_FILE="${TMP_ROOT}/stdout"
ERR_FILE="${TMP_ROOT}/stderr"
LAST_RC=0

run_check_tier() {
    local repo="$1"
    shift
    set +e
    (
        cd "$repo"
        env -u BASE -u PLAN BLOOD="$FAKE_BLOOD" "$CHECK_TIER" "$@"
    ) >"$OUT_FILE" 2>"$ERR_FILE"
    LAST_RC=$?
    set -e
}

run_check_tier_env() {
    local repo="$1"
    local base_val="$2"
    local plan_val="$3"
    shift 3
    set +e
    (
        cd "$repo"
        BLOOD="$FAKE_BLOOD" BASE="$base_val" PLAN="$plan_val" "$CHECK_TIER" "$@"
    ) >"$OUT_FILE" 2>"$ERR_FILE"
    LAST_RC=$?
    set -e
}

assert_case() {
    local name="$1"
    local expected_rc="$2"
    local expected_out="$3"
    local expected_err="$4"
    local actual_out
    local actual_err
    actual_out="$(cat "$OUT_FILE")"
    actual_err="$(cat "$ERR_FILE")"

    if [ "$LAST_RC" -ne "$expected_rc" ]; then
        record_fail "$name" \
            "expected exit: ${expected_rc}, got: ${LAST_RC}" \
            "stdout: ${actual_out}" \
            "stderr: ${actual_err}"
        return 0
    fi
    if [ "$actual_out" != "$expected_out" ]; then
        record_fail "$name" \
            "stdout mismatch" \
            "expected: [${expected_out}]" \
            "actual:   [${actual_out}]"
        return 0
    fi
    if [ "$actual_err" != "$expected_err" ]; then
        record_fail "$name" \
            "stderr mismatch" \
            "expected: [${expected_err}]" \
            "actual:   [${actual_err}]"
        return 0
    fi
    record_pass "$name"
}

assert_exit_2_usage() {
    local name="$1"
    local expected_err_line="$2"
    local actual_out
    local actual_err
    local first_err_line
    actual_out="$(cat "$OUT_FILE")"
    actual_err="$(cat "$ERR_FILE")"
    if [ "$LAST_RC" -ne 2 ]; then
        record_fail "$name" "expected exit: 2, got: ${LAST_RC}" "stderr: ${actual_err}"
        return 0
    fi
    if [ -n "$actual_out" ]; then
        record_fail "$name" "expected empty stdout, got: [${actual_out}]"
        return 0
    fi
    first_err_line="$(sed -n '1p' "$ERR_FILE")"
    if [ "$first_err_line" != "$expected_err_line" ]; then
        record_fail "$name" \
            "error line mismatch" \
            "expected: [${expected_err_line}]" \
            "actual:   [${first_err_line}]"
        return 0
    fi
    if ! grep -Fx -- 'Usage: check-tier.sh <fast|smoke> [--plan] [--base <ref>]' "$ERR_FILE" >/dev/null; then
        record_fail "$name" "expected exact usage header line on stderr, got: [${actual_err}]"
        return 0
    fi
    record_pass "$name"
}

HYGIENE_PLAN="plan: python3 scripts/check-dev-hygiene.py"
ALL_PKGS="pkg/proto pkg/core pkg/adb pkg/media pkg/media_native pkg/client pkg/host apps/hydraulics android/server"

# 0. Syntax checks
if bash -n "$CHECK_TIER" && bash -n "$TEST_SCRIPT"; then
    record_pass "bash -n syntax check"
else
    record_fail "bash -n syntax check" "syntax check failed"
fi

# 1. pkg/proto (non-hyd1) and pkg/proto/hyd1.blood
make_repo proto; repo="$REPO"
git -C "$repo" checkout -q -b feat-proto
printf 'fn proto() { /* edit */ }\n' > "$repo/pkg/proto/proto.blood"
git -C "$repo" add pkg/proto/proto.blood
git -C "$repo" -c commit.gpgsign=false -c tag.gpgSign=false commit -q -m "edit proto"

run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "pkg/proto fast" 0 \
"check-tier [fast]: base=origin/main scope=pkg/proto
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors pkg/proto
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow pkg/proto" ""

run_check_tier_env "$repo" "origin/main" "1" smoke
assert_case "pkg/proto smoke" 0 \
"check-tier [smoke]: base=origin/main scope=${ALL_PKGS}
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors ${ALL_PKGS}
plan: ${FAKE_BLOOD} lint ${ALL_PKGS}
plan: ${FAKE_BLOOD} test --dev --skip-tag slow ${ALL_PKGS}" ""

make_repo proto-hyd1; repo="$REPO"
printf 'pub const HYD1_MAGIC: u32 = 2u32\n' > "$repo/pkg/proto/hyd1.blood"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "pkg/proto/hyd1.blood fast triggers contracts" 0 \
"check-tier [fast]: base=origin/main scope=pkg/proto contracts
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors pkg/proto
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow pkg/proto
plan: make check-contracts" ""

run_check_tier_env "$repo" "origin/main" "1" smoke
assert_case "pkg/proto/hyd1.blood smoke triggers all + contracts" 0 \
"check-tier [smoke]: base=origin/main scope=${ALL_PKGS} contracts
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors ${ALL_PKGS}
plan: ${FAKE_BLOOD} lint ${ALL_PKGS}
plan: ${FAKE_BLOOD} test --dev --skip-tag slow ${ALL_PKGS}
plan: make check-contracts" ""

# 2. pkg/core
make_repo core; repo="$REPO"
printf 'fn core() { /* edit */ }\n' > "$repo/pkg/core/core.blood"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "pkg/core fast" 0 \
"check-tier [fast]: base=origin/main scope=pkg/core
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors pkg/core
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow pkg/core" ""

CORE_DEPS="pkg/core pkg/adb pkg/media pkg/media_native pkg/client pkg/host apps/hydraulics android/server"
run_check_tier_env "$repo" "origin/main" "1" smoke
assert_case "pkg/core smoke" 0 \
"check-tier [smoke]: base=origin/main scope=${CORE_DEPS}
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors ${CORE_DEPS}
plan: ${FAKE_BLOOD} lint ${CORE_DEPS}
plan: ${FAKE_BLOOD} test --dev --skip-tag slow ${CORE_DEPS}" ""

# 3. pkg/adb
make_repo adb; repo="$REPO"
printf 'fn adb() { /* edit */ }\n' > "$repo/pkg/adb/adb.blood"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "pkg/adb fast" 0 \
"check-tier [fast]: base=origin/main scope=pkg/adb
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors pkg/adb
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow pkg/adb" ""

run_check_tier_env "$repo" "origin/main" "1" smoke
assert_case "pkg/adb smoke" 0 \
"check-tier [smoke]: base=origin/main scope=pkg/adb pkg/client pkg/host apps/hydraulics
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors pkg/adb pkg/client pkg/host apps/hydraulics
plan: ${FAKE_BLOOD} lint pkg/adb pkg/client pkg/host apps/hydraulics
plan: ${FAKE_BLOOD} test --dev --skip-tag slow pkg/adb pkg/client pkg/host apps/hydraulics" ""

# 4. pkg/media
make_repo media; repo="$REPO"
printf 'fn media() { /* edit */ }\n' > "$repo/pkg/media/media.blood"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "pkg/media fast" 0 \
"check-tier [fast]: base=origin/main scope=pkg/media
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors pkg/media
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow pkg/media" ""

run_check_tier_env "$repo" "origin/main" "1" smoke
assert_case "pkg/media smoke" 0 \
"check-tier [smoke]: base=origin/main scope=pkg/media pkg/media_native pkg/client pkg/host apps/hydraulics
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors pkg/media pkg/media_native pkg/client pkg/host apps/hydraulics
plan: ${FAKE_BLOOD} lint pkg/media pkg/media_native pkg/client pkg/host apps/hydraulics
plan: ${FAKE_BLOOD} test --dev --skip-tag slow pkg/media pkg/media_native pkg/client pkg/host apps/hydraulics" ""

# 5. pkg/media_native (.blood and c/*)
make_repo media-native; repo="$REPO"
printf 'fn native() { /* edit */ }\n' > "$repo/pkg/media_native/media_native.blood"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "pkg/media_native blood fast" 0 \
"check-tier [fast]: base=origin/main scope=pkg/media_native
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors pkg/media_native
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow pkg/media_native" ""

run_check_tier_env "$repo" "origin/main" "1" smoke
assert_case "pkg/media_native blood smoke" 0 \
"check-tier [smoke]: base=origin/main scope=pkg/media_native apps/hydraulics
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors pkg/media_native apps/hydraulics
plan: ${FAKE_BLOOD} lint pkg/media_native apps/hydraulics
plan: ${FAKE_BLOOD} test --dev --skip-tag slow pkg/media_native apps/hydraulics" ""

make_repo media-native-c; repo="$REPO"
printf 'int c_shim(void) { return 1; }\n' > "$repo/pkg/media_native/c/hydraulics_wl_csd.c"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "pkg/media_native/c fast" 0 \
"check-tier [fast]: base=origin/main scope=pkg/media_native contracts c
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors pkg/media_native
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow pkg/media_native
plan: make check-contracts
plan: make test-c" ""

run_check_tier_env "$repo" "origin/main" "1" smoke
assert_case "pkg/media_native/c smoke" 0 \
"check-tier [smoke]: base=origin/main scope=pkg/media_native apps/hydraulics contracts c
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors pkg/media_native apps/hydraulics
plan: ${FAKE_BLOOD} lint pkg/media_native apps/hydraulics
plan: ${FAKE_BLOOD} test --dev --skip-tag slow pkg/media_native apps/hydraulics
plan: make check-contracts
plan: make test-c" ""

# 6. pkg/client
make_repo client; repo="$REPO"
printf 'fn client() { /* edit */ }\n' > "$repo/pkg/client/client.blood"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "pkg/client fast" 0 \
"check-tier [fast]: base=origin/main scope=pkg/client
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors pkg/client
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow pkg/client" ""

run_check_tier_env "$repo" "origin/main" "1" smoke
assert_case "pkg/client smoke" 0 \
"check-tier [smoke]: base=origin/main scope=pkg/client pkg/host apps/hydraulics
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors pkg/client pkg/host apps/hydraulics
plan: ${FAKE_BLOOD} lint pkg/client pkg/host apps/hydraulics
plan: ${FAKE_BLOOD} test --dev --skip-tag slow pkg/client pkg/host apps/hydraulics" ""

# 7. pkg/host
make_repo host; repo="$REPO"
printf 'fn host() { /* edit */ }\n' > "$repo/pkg/host/host.blood"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "pkg/host fast" 0 \
"check-tier [fast]: base=origin/main scope=pkg/host
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors pkg/host
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow pkg/host" ""

run_check_tier_env "$repo" "origin/main" "1" smoke
assert_case "pkg/host smoke" 0 \
"check-tier [smoke]: base=origin/main scope=pkg/host apps/hydraulics
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors pkg/host apps/hydraulics
plan: ${FAKE_BLOOD} lint pkg/host apps/hydraulics
plan: ${FAKE_BLOOD} test --dev --skip-tag slow pkg/host apps/hydraulics" ""

# 8. apps/hydraulics (also triggers check-contracts for legacy runtime-reference guard)
make_repo app; repo="$REPO"
printf 'fn main() { /* edit */ }\n' > "$repo/apps/hydraulics/main.blood"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "apps/hydraulics fast" 0 \
"check-tier [fast]: base=origin/main scope=apps/hydraulics contracts
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors apps/hydraulics
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow apps/hydraulics
plan: make check-contracts" ""

run_check_tier_env "$repo" "origin/main" "1" smoke
assert_case "apps/hydraulics smoke" 0 \
"check-tier [smoke]: base=origin/main scope=apps/hydraulics contracts
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors apps/hydraulics
plan: ${FAKE_BLOOD} lint apps/hydraulics
plan: ${FAKE_BLOOD} test --dev --skip-tag slow apps/hydraulics
plan: make check-contracts" ""

# 9. android/server (.blood and c/*) and android/java-shim/*
make_repo server-blood; repo="$REPO"
printf 'fn srv() { /* edit */ }\n' > "$repo/android/server/exports.blood"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "android/server blood fast" 0 \
"check-tier [fast]: base=origin/main scope=android/server contracts
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors android/server
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow android/server
plan: make check-contracts" ""

make_repo server-c; repo="$REPO"
printf 'int hyd1(void) { return 1; }\n' > "$repo/android/server/c/hyd_hyd1.c"
run_check_tier_env "$repo" "origin/main" "1" smoke
assert_case "android/server/c smoke" 0 \
"check-tier [smoke]: base=origin/main scope=android/server contracts hyd1
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors android/server
plan: ${FAKE_BLOOD} lint android/server
plan: ${FAKE_BLOOD} test --dev --skip-tag slow android/server
plan: make check-contracts
plan: make test-hyd1" ""

make_repo java-shim; repo="$REPO"
printf 'class ShimLogic { int x = 1; }\n' > "$repo/android/java-shim/src/com/hydraulics/server/ShimLogic.java"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "android/java-shim fast" 0 \
"check-tier [fast]: base=origin/main scope=contracts java
${HYGIENE_PLAN}
plan: make check-contracts
plan: make test-java" ""

# 10. harness/benchmarks/bench_v2_rpc.py
make_repo bench-py; repo="$REPO"
printf 'print("bench2")\n' > "$repo/harness/benchmarks/bench_v2_rpc.py"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "bench_v2_rpc.py fast" 0 \
"check-tier [fast]: base=origin/main scope=bench
${HYGIENE_PLAN}
plan: make test-bench" ""

# 11. Docs-only edit
make_repo docs; repo="$REPO"
printf '# Hydraulics updated\n' > "$repo/README.md"
printf '# Notes updated\n' > "$repo/docs/notes.md"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "docs-only fast" 0 \
"check-tier [fast]: base=origin/main scope=hygiene
${HYGIENE_PLAN}
check-tier [fast]: no code files changed (base=origin/main)" ""

run_check_tier_env "$repo" "origin/main" "1" smoke
assert_case "docs-only smoke" 0 \
"check-tier [smoke]: base=origin/main scope=hygiene
${HYGIENE_PLAN}
check-tier [smoke]: no code files changed (base=origin/main)" ""

# 12. Workspace triggers: workspace.blood, package.lock, blood-lint.json, outside *.blood/*.h
make_repo ws; repo="$REPO"
printf 'Workspace { toolchain: "0.0.28" }\n' > "$repo/workspace.blood"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "workspace.blood fast" 0 \
"check-tier [fast]: base=origin/main scope=workspace
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow" ""

run_check_tier_env "$repo" "origin/main" "1" smoke
assert_case "workspace.blood smoke" 0 \
"check-tier [smoke]: base=origin/main scope=workspace
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors
plan: ${FAKE_BLOOD} lint
plan: ${FAKE_BLOOD} test --dev --skip-tag slow" ""

make_repo lock; repo="$REPO"
printf 'lock-v2\n' > "$repo/package.lock"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "package.lock fast" 0 \
"check-tier [fast]: base=origin/main scope=workspace
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow" ""

make_repo lint-cfg; repo="$REPO"
printf '{"lexicon": true, "cache_keys": true, "allow": []}\n' > "$repo/blood-lint.json"
run_check_tier_env "$repo" "origin/main" "1" smoke
assert_case "blood-lint.json smoke" 0 \
"check-tier [smoke]: base=origin/main scope=workspace
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors
plan: ${FAKE_BLOOD} lint
plan: ${FAKE_BLOOD} test --dev --skip-tag slow" ""

make_repo outside-blood; repo="$REPO"
printf 'fn other() { /* edit */ }\n' > "$repo/native/other.blood"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "outside-package blood file fast" 0 \
"check-tier [fast]: base=origin/main scope=workspace
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow" ""

make_repo outside-h; repo="$REPO"
printf 'int ext(void) { return 1; }\n' > "$repo/include/ext.h"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "outside-package .h file fast" 0 \
"check-tier [fast]: base=origin/main scope=workspace
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow" ""

# 13. Untracked, deleted, cross-package rename (--no-renames)
make_repo untracked; repo="$REPO"
printf 'fn new_host() {}\n' > "$repo/pkg/host/new_host.blood"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "untracked pkg/host fast" 0 \
"check-tier [fast]: base=origin/main scope=pkg/host
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors pkg/host
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow pkg/host" ""

make_repo deleted; repo="$REPO"
rm "$repo/pkg/client/client.blood"
run_check_tier_env "$repo" "origin/main" "1" smoke
assert_case "deleted pkg/client smoke" 0 \
"check-tier [smoke]: base=origin/main scope=pkg/client pkg/host apps/hydraulics
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors pkg/client pkg/host apps/hydraulics
plan: ${FAKE_BLOOD} lint pkg/client pkg/host apps/hydraulics
plan: ${FAKE_BLOOD} test --dev --skip-tag slow pkg/client pkg/host apps/hydraulics" ""

make_repo renamed; repo="$REPO"
git -C "$repo" mv pkg/core/core.blood pkg/client/moved.blood
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "cross-package rename fast" 0 \
"check-tier [fast]: base=origin/main scope=pkg/core pkg/client
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors pkg/core pkg/client
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow pkg/core pkg/client" ""

# 14. BASE=HEAD and missing base fallback
make_repo head; repo="$REPO"
git -C "$repo" checkout -q -b feat-head
printf 'fn core() { /* committed */ }\n' > "$repo/pkg/core/core.blood"
git -C "$repo" add pkg/core/core.blood
git -C "$repo" -c commit.gpgsign=false -c tag.gpgSign=false commit -q -m "committed core"
run_check_tier "$repo" fast --plan --base HEAD
assert_case "BASE=HEAD clean tree ignores commit" 0 \
"check-tier [fast]: base=HEAD scope=hygiene
${HYGIENE_PLAN}
check-tier [fast]: no code files changed (base=HEAD)" ""

printf 'fn main() { /* uncommitted */ }\n' > "$repo/apps/hydraulics/main.blood"
run_check_tier_env "$repo" "HEAD" "1" fast
assert_case "BASE=HEAD sees uncommitted only" 0 \
"check-tier [fast]: base=HEAD scope=apps/hydraulics contracts
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors apps/hydraulics
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow apps/hydraulics
plan: make check-contracts" ""

make_repo fallback; repo="$REPO"
printf 'fn main() { /* uncommitted */ }\n' > "$repo/apps/hydraulics/main.blood"
run_check_tier_env "$repo" "nonexistent-ref" "1" fast
assert_case "nonexistent base fallback" 0 \
"check-tier [fast]: base=HEAD scope=apps/hydraulics contracts
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors apps/hydraulics
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow apps/hydraulics
plan: make check-contracts" \
"check-tier: base ref 'nonexistent-ref' not found; falling back to HEAD"

git -C "$repo" update-ref -d refs/remotes/origin/main
run_check_tier "$repo" fast --plan
assert_case "missing origin/main fallback" 0 \
"check-tier [fast]: base=HEAD scope=apps/hydraulics contracts
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors apps/hydraulics
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow apps/hydraulics
plan: make check-contracts" \
"check-tier: base ref 'origin/main' not found; falling back to HEAD"

# 15. Invalid args and option-shaped/empty base exit 2
make_repo bad-args; repo="$REPO"
run_check_tier "$repo" bogus
assert_exit_2_usage "unknown mode exits 2" "check-tier: unknown mode or argument: bogus"

run_check_tier "$repo" --unknown-flag fast
assert_exit_2_usage "unknown flag exits 2" "check-tier: unknown flag: --unknown-flag"

run_check_tier "$repo"
assert_exit_2_usage "missing mode exits 2" "check-tier: missing mode (expected fast or smoke)"

run_check_tier "$repo" fast --base
assert_exit_2_usage "missing --base arg exits 2" "check-tier: --base requires a ref argument"

run_check_tier "$repo" fast --base --plan
assert_exit_2_usage "option-shaped --base arg exits 2" 'check-tier: --base ref cannot start with "-": --plan'

run_check_tier "$repo" fast --base=--plan
assert_exit_2_usage "option-shaped --base= arg exits 2" 'check-tier: --base ref cannot start with "-": --plan'

run_check_tier_env "$repo" "--plan" "1" fast
assert_exit_2_usage "option-shaped BASE env exits 2" 'check-tier: --base ref cannot start with "-": --plan'

run_check_tier_env "$repo" "" "1" fast
assert_exit_2_usage "empty BASE env exits 2" "check-tier: --base requires a non-empty ref argument"

# 16. Special NUL-delimited filenames: non-ASCII, space, double quote
make_repo special-utf8; repo="$REPO"
printf 'fn accent() {}\n' > "$repo/pkg/core/é.blood"
git -C "$repo" add -- "pkg/core/é.blood"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "non-ASCII staged path fast" 0 \
"check-tier [fast]: base=origin/main scope=pkg/core
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors pkg/core
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow pkg/core" ""

make_repo special-space; repo="$REPO"
printf 'fn spaced() {}\n' > "$repo/pkg/host/with space.blood"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "filename with spaces fast" 0 \
"check-tier [fast]: base=origin/main scope=pkg/host
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors pkg/host
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow pkg/host" ""

make_repo special-quote; repo="$REPO"
printf 'fn quoted() {}\n' > "$repo/apps/hydraulics/quoted\"name.blood"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "filename with double quotes fast" 0 \
"check-tier [fast]: base=origin/main scope=apps/hydraulics contracts
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors apps/hydraulics
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow apps/hydraulics
plan: make check-contracts" ""

# 17. Cumulative triggers: scripts/*, Makefile, scripts/*.c, combined edits
make_repo scripts-only; repo="$REPO"
printf '# comment\n' >> "$repo/scripts/check-tier.sh"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "scripts-only fast" 0 \
"check-tier [fast]: base=origin/main scope=scripts
${HYGIENE_PLAN}
plan: bash scripts/test-check-tier.sh
plan: python3 scripts/check-dev-hygiene.py --self-test" ""

make_repo makefile; repo="$REPO"
printf '# updated\n' >> "$repo/Makefile"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "Makefile fast" 0 \
"check-tier [fast]: base=origin/main scope=workspace non-blood scripts
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow
plan: make check-non-blood
plan: bash scripts/test-check-tier.sh
plan: python3 scripts/check-dev-hygiene.py --self-test" ""

run_check_tier_env "$repo" "origin/main" "1" smoke
assert_case "Makefile smoke" 0 \
"check-tier [smoke]: base=origin/main scope=workspace non-blood scripts
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors
plan: ${FAKE_BLOOD} lint
plan: ${FAKE_BLOOD} test --dev --skip-tag slow
plan: make check-non-blood
plan: bash scripts/test-check-tier.sh
plan: python3 scripts/check-dev-hygiene.py --self-test" ""

make_repo makefile-plus-java; repo="$REPO"
printf '# updated\n' >> "$repo/Makefile"
printf 'class ShimLogic { int z = 3; }\n' > "$repo/android/java-shim/src/com/hydraulics/server/ShimLogic.java"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "Makefile + java-shim deduplicates into check-non-blood" 0 \
"check-tier [fast]: base=origin/main scope=workspace non-blood scripts
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors
plan: ${FAKE_BLOOD} test --dev --skip-tag fuzz,uncached,slow
plan: make check-non-blood
plan: bash scripts/test-check-tier.sh
plan: python3 scripts/check-dev-hygiene.py --self-test" ""

make_repo apps-misc; repo="$REPO"
printf 'note\n' > "$repo/apps/hydraulics/README.txt"
run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "apps/* non-blood file triggers check-contracts" 0 \
"check-tier [fast]: base=origin/main scope=contracts
${HYGIENE_PLAN}
plan: make check-contracts" ""

make_repo scripts-c; repo="$REPO"
printf 'int shim(void) { return 0; }\n' > "$repo/scripts/shim.c"
run_check_tier_env "$repo" "origin/main" "1" smoke
assert_case "scripts/*.c cumulative smoke" 0 \
"check-tier [smoke]: base=origin/main scope=workspace scripts
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors
plan: ${FAKE_BLOOD} lint
plan: ${FAKE_BLOOD} test --dev --skip-tag slow
plan: bash scripts/test-check-tier.sh
plan: python3 scripts/check-dev-hygiene.py --self-test" ""

make_repo combined; repo="$REPO"
printf '# comment\n' >> "$repo/scripts/check-tier.sh"
printf 'class ShimLogic { int y = 2; }\n' > "$repo/android/java-shim/src/com/hydraulics/server/ShimLogic.java"
printf 'fn host() { /* edit */ }\n' > "$repo/pkg/host/host.blood"
printf 'assert True\n' >> "$repo/harness/benchmarks/test_bench_v2_rpc.py"
run_check_tier_env "$repo" "origin/main" "1" smoke
assert_case "combined edits smoke" 0 \
"check-tier [smoke]: base=origin/main scope=pkg/host apps/hydraulics contracts java bench scripts
${HYGIENE_PLAN}
plan: ${FAKE_BLOOD} check --all-errors pkg/host apps/hydraulics
plan: ${FAKE_BLOOD} lint pkg/host apps/hydraulics
plan: ${FAKE_BLOOD} test --dev --skip-tag slow pkg/host apps/hydraulics
plan: make check-contracts
plan: make test-java
plan: make test-bench
plan: bash scripts/test-check-tier.sh
plan: python3 scripts/check-dev-hygiene.py --self-test" ""

make_repo scripts-contracts; repo="$REPO"
printf '# comment\n' >> "$repo/scripts/check-contracts.py"

run_check_tier_env "$repo" "origin/main" "1" fast
assert_case "scripts/check-contracts.py cumulative fast" 0 \
"check-tier [fast]: base=origin/main scope=contracts scripts
plan: python3 scripts/check-dev-hygiene.py
plan: make check-contracts
plan: bash scripts/test-check-tier.sh
plan: python3 scripts/check-dev-hygiene.py --self-test" ""

printf 'PASS: %d/%d tests\n' "$passed" "$total"
if [ "$failed" -ne 0 ]; then
    exit 1
fi
