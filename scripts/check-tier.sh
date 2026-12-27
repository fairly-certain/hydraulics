#!/usr/bin/env bash
set -euo pipefail

usage() {
    cat <<'EOF'
Usage: check-tier.sh <fast|smoke> [--plan] [--base <ref>]

Selects the Hydraulics packages and non-Blood checks affected by git changes
relative to BASE (default: origin/main), always including staged, unstaged,
deleted, and untracked files.

Modes:
  fast   Run hygiene gate, then check and test changed packages only
         (skipping fuzz, uncached, and slow tags; no lint, no dependants).
  smoke  Run hygiene gate, then check, lint, and test changed packages plus
         dependants (skipping slow tag).

Options:
  --plan        Print planned commands without executing them.
  --base <ref>  Diff against <ref> (use HEAD for working tree alone).
  -h, --help    Show this help message and exit.

Environment variables:
  BASE   Same as --base (default: origin/main).
  PLAN   Set to 1 to print commands without executing.
  BLOOD  Path to blood binary (default: ~/.blood/bin/blood,
         falling back to PATH if unavailable).
EOF
}

validate_base() {
    case "$1" in
        "")
            printf 'check-tier: --base requires a non-empty ref argument\n' >&2
            usage >&2
            exit 2
            ;;
        -*)
            printf 'check-tier: --base ref cannot start with "-": %s\n' "$1" >&2
            usage >&2
            exit 2
            ;;
    esac
}

mode=""
if [ -z "${BASE+x}" ]; then
    BASE="origin/main"
fi
PLAN="${PLAN:-0}"

if [ -z "${BLOOD+x}" ] || [ -z "${BLOOD}" ]; then
    default_blood="${HOME}/.blood/bin/blood"
    if [ -x "$default_blood" ]; then
        BLOOD="$default_blood"
    elif command -v blood >/dev/null 2>&1; then
        BLOOD="$(command -v blood)"
    else
        BLOOD="$default_blood"
    fi
fi

while [ "$#" -gt 0 ]; do
    case "$1" in
        -h|--help)
            usage
            exit 0
            ;;
        --plan)
            PLAN=1
            ;;
        --base)
            if [ "$#" -lt 2 ]; then
                printf 'check-tier: --base requires a ref argument\n' >&2
                usage >&2
                exit 2
            fi
            validate_base "$2"
            BASE="$2"
            shift
            ;;
        --base=*)
            base_arg="${1#--base=}"
            validate_base "$base_arg"
            BASE="$base_arg"
            ;;
        -*)
            printf 'check-tier: unknown flag: %s\n' "$1" >&2
            usage >&2
            exit 2
            ;;
        fast|smoke)
            if [ -n "$mode" ]; then
                printf 'check-tier: unexpected extra argument: %s\n' "$1" >&2
                usage >&2
                exit 2
            fi
            mode="$1"
            ;;
        *)
            printf 'check-tier: unknown mode or argument: %s\n' "$1" >&2
            usage >&2
            exit 2
            ;;
    esac
    shift
done

if [ -z "$mode" ]; then
    printf 'check-tier: missing mode (expected fast or smoke)\n' >&2
    usage >&2
    exit 2
fi

validate_base "$BASE"

paths_tmp=""
cleanup() {
    if [ -n "$paths_tmp" ]; then
        rm -f "$paths_tmp"
    fi
}
trap cleanup EXIT INT TERM

repo_root="$(git rev-parse --show-toplevel 2>/dev/null || true)"
if [ -z "$repo_root" ]; then
    script_dir="$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)"
    repo_root="$(CDPATH='' cd -- "${script_dir}/.." && pwd)"
fi
cd "$repo_root"

has_head=0
if git rev-parse --verify --quiet "HEAD^{commit}" >/dev/null 2>&1; then
    has_head=1
fi

effective_base=""
diff_target=""
use_ls_cached=0

if [ "$BASE" = "HEAD" ]; then
    if [ "$has_head" -eq 1 ]; then
        effective_base="HEAD"
        diff_target="HEAD"
    else
        effective_base="HEAD (unborn)"
        use_ls_cached=1
    fi
elif git rev-parse --verify --quiet "${BASE}^{commit}" >/dev/null 2>&1; then
    effective_base="$BASE"
    merge_base=""
    if [ "$has_head" -eq 1 ]; then
        merge_base="$(git merge-base "$BASE" HEAD 2>/dev/null || true)"
    fi
    if [ -n "$merge_base" ]; then
        diff_target="$merge_base"
    else
        diff_target="$BASE"
    fi
else
    printf "check-tier: base ref '%s' not found; falling back to HEAD\n" "$BASE" >&2
    if [ "$has_head" -eq 1 ]; then
        effective_base="HEAD"
        diff_target="HEAD"
    else
        effective_base="HEAD (unborn)"
        use_ls_cached=1
    fi
fi

paths_tmp="$(mktemp "${TMPDIR:-/tmp}/hydraulics-check-tier.XXXXXX")"
if [ "$use_ls_cached" -eq 1 ]; then
    git ls-files --cached --others --exclude-standard -z >"$paths_tmp"
else
    git diff --name-only --no-renames -z "$diff_target" >"$paths_tmp"
    git ls-files --others --exclude-standard -z >>"$paths_tmp"
fi

full_workspace=0
run_script_tests=0
run_non_blood=0
run_contracts=0
run_c=0
run_hyd1=0
run_java=0
run_bench=0

chg_proto=0
chg_core=0
chg_adb=0
chg_media=0
chg_media_native=0
chg_client=0
chg_host=0
chg_app=0
chg_server=0

while IFS= read -r -d '' path; do
    [ -z "$path" ] && continue
    case "$path" in
        Makefile)
            run_script_tests=1
            run_non_blood=1
            ;;
        scripts/*)
            run_script_tests=1
            ;;
    esac
    case "$path" in
        pkg/proto/hyd1.blood|scripts/check-contracts.py)
            run_contracts=1
            ;;
        apps/*)
            run_contracts=1
            ;;
        android/java-shim/*)
            run_java=1
            run_contracts=1
            ;;
        android/server/c/*)
            run_hyd1=1
            run_contracts=1
            ;;
        android/server/*.blood)
            run_contracts=1
            ;;
        pkg/media_native/c/*)
            run_c=1
            run_contracts=1
            ;;
        harness/benchmarks/bench_v2_rpc.py|harness/benchmarks/test_bench_v2_rpc.py)
            run_bench=1
            ;;
    esac
    case "$path" in
        workspace.blood|package.lock|blood-lint.json|Makefile)
            full_workspace=1
            ;;
        android/server/c/*|android/server/*.blood)
            chg_server=1
            ;;
        pkg/media_native/c/*|pkg/media_native/*.blood)
            chg_media_native=1
            ;;
        pkg/proto/*.blood)
            chg_proto=1
            ;;
        pkg/core/*.blood)
            chg_core=1
            ;;
        pkg/adb/*.blood)
            chg_adb=1
            ;;
        pkg/media/*.blood)
            chg_media=1
            ;;
        pkg/client/*.blood)
            chg_client=1
            ;;
        pkg/host/*.blood)
            chg_host=1
            ;;
        apps/hydraulics/*.blood)
            chg_app=1
            ;;
        *.blood|*.c|*.h|*.m)
            full_workspace=1
            ;;
    esac
done < "$paths_tmp"

format_arg() {
    case "$1" in
        ""|*[!A-Za-z0-9_./:=+,-]*)
            printf "'%s'" "$(printf '%s' "$1" | sed "s/'/'\\\\''/g")"
            ;;
        *)
            printf '%s' "$1"
            ;;
    esac
}

run_cmd() {
    local rendered=""
    local first=1
    local arg
    for arg in "$@"; do
        if [ "$first" -eq 1 ]; then
            rendered="$(format_arg "$arg")"
            first=0
        else
            rendered="${rendered} $(format_arg "$arg")"
        fi
    done
    if [ "$PLAN" = "1" ]; then
        printf 'plan: %s\n' "$rendered"
        return 0
    fi
    printf '+ %s\n' "$rendered"
    "$@"
}

append_scope() {
    if [ -z "$scope_label" ]; then
        scope_label="$1"
    else
        scope_label="${scope_label} $1"
    fi
}

has_code_changes=0
if [ "$full_workspace" -eq 1 ] \
    || [ "$run_script_tests" -eq 1 ] \
    || [ "$run_non_blood" -eq 1 ] \
    || [ "$run_contracts" -eq 1 ] \
    || [ "$run_c" -eq 1 ] \
    || [ "$run_hyd1" -eq 1 ] \
    || [ "$run_java" -eq 1 ] \
    || [ "$run_bench" -eq 1 ] \
    || [ "$chg_proto" -eq 1 ] \
    || [ "$chg_core" -eq 1 ] \
    || [ "$chg_adb" -eq 1 ] \
    || [ "$chg_media" -eq 1 ] \
    || [ "$chg_media_native" -eq 1 ] \
    || [ "$chg_client" -eq 1 ] \
    || [ "$chg_host" -eq 1 ] \
    || [ "$chg_app" -eq 1 ] \
    || [ "$chg_server" -eq 1 ]; then
    has_code_changes=1
fi

if [ "$has_code_changes" -eq 0 ]; then
    printf 'check-tier [%s]: base=%s scope=hygiene\n' "$mode" "$effective_base"
    run_cmd python3 scripts/check-dev-hygiene.py
    printf 'check-tier [%s]: no code files changed (base=%s)\n' "$mode" "$effective_base"
    exit 0
fi

sel_proto="$chg_proto"
sel_core="$chg_core"
sel_adb="$chg_adb"
sel_media="$chg_media"
sel_media_native="$chg_media_native"
sel_client="$chg_client"
sel_host="$chg_host"
sel_app="$chg_app"
sel_server="$chg_server"

if [ "$mode" = "smoke" ] && [ "$full_workspace" -eq 0 ]; then
    if [ "$chg_proto" -eq 1 ]; then
        sel_core=1
        sel_adb=1
        sel_media=1
        sel_media_native=1
        sel_client=1
        sel_host=1
        sel_app=1
        sel_server=1
    fi
    if [ "$chg_core" -eq 1 ]; then
        sel_adb=1
        sel_media=1
        sel_media_native=1
        sel_client=1
        sel_host=1
        sel_app=1
        sel_server=1
    fi
    if [ "$chg_adb" -eq 1 ]; then
        sel_client=1
        sel_host=1
        sel_app=1
    fi
    if [ "$chg_media" -eq 1 ]; then
        sel_media_native=1
        sel_client=1
        sel_host=1
        sel_app=1
    fi
    if [ "$chg_media_native" -eq 1 ]; then
        sel_app=1
    fi
    if [ "$chg_client" -eq 1 ]; then
        sel_host=1
        sel_app=1
    fi
    if [ "$chg_host" -eq 1 ]; then
        sel_app=1
    fi
fi

selected_pkgs=()
scope_label=""

if [ "$full_workspace" -eq 1 ]; then
    append_scope "workspace"
else
    for entry in \
        "pkg/proto:${sel_proto}" \
        "pkg/core:${sel_core}" \
        "pkg/adb:${sel_adb}" \
        "pkg/media:${sel_media}" \
        "pkg/media_native:${sel_media_native}" \
        "pkg/client:${sel_client}" \
        "pkg/host:${sel_host}" \
        "apps/hydraulics:${sel_app}" \
        "android/server:${sel_server}"; do
        pkg="${entry%%:*}"
        flag="${entry#*:}"
        if [ "$flag" -eq 1 ]; then
            selected_pkgs+=("$pkg")
            append_scope "$pkg"
        fi
    done
fi

if [ "$run_non_blood" -eq 1 ]; then
    append_scope "non-blood"
else
    if [ "$run_contracts" -eq 1 ]; then
        append_scope "contracts"
    fi
    if [ "$run_c" -eq 1 ]; then
        append_scope "c"
    fi
    if [ "$run_hyd1" -eq 1 ]; then
        append_scope "hyd1"
    fi
    if [ "$run_java" -eq 1 ]; then
        append_scope "java"
    fi
    if [ "$run_bench" -eq 1 ]; then
        append_scope "bench"
    fi
fi
if [ "$run_script_tests" -eq 1 ]; then
    append_scope "scripts"
fi

printf 'check-tier [%s]: base=%s scope=%s\n' "$mode" "$effective_base" "$scope_label"
run_cmd python3 scripts/check-dev-hygiene.py

if [ "$full_workspace" -eq 1 ]; then
    run_cmd "$BLOOD" check --all-errors
    if [ "$mode" = "smoke" ]; then
        run_cmd "$BLOOD" lint
        run_cmd "$BLOOD" test --dev --skip-tag slow
    else
        run_cmd "$BLOOD" test --dev --skip-tag fuzz,uncached,slow
    fi
elif [ "${#selected_pkgs[@]}" -gt 0 ]; then
    run_cmd "$BLOOD" check --all-errors ${selected_pkgs[@]+"${selected_pkgs[@]}"}
    if [ "$mode" = "smoke" ]; then
        run_cmd "$BLOOD" lint ${selected_pkgs[@]+"${selected_pkgs[@]}"}
        run_cmd "$BLOOD" test --dev --skip-tag slow ${selected_pkgs[@]+"${selected_pkgs[@]}"}
    else
        run_cmd "$BLOOD" test --dev --skip-tag fuzz,uncached,slow ${selected_pkgs[@]+"${selected_pkgs[@]}"}
    fi
fi

if [ "$run_non_blood" -eq 1 ]; then
    run_cmd make check-non-blood
else
    if [ "$run_contracts" -eq 1 ]; then
        run_cmd make check-contracts
    fi
    if [ "$run_c" -eq 1 ]; then
        run_cmd make test-c
    fi
    if [ "$run_hyd1" -eq 1 ]; then
        run_cmd make test-hyd1
    fi
    if [ "$run_java" -eq 1 ]; then
        run_cmd make test-java
    fi
    if [ "$run_bench" -eq 1 ]; then
        run_cmd make test-bench
    fi
fi
if [ "$run_script_tests" -eq 1 ]; then
    run_cmd bash scripts/test-check-tier.sh
    run_cmd python3 scripts/check-dev-hygiene.py --self-test
fi
