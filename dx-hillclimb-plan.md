# Hydraulics & Cradle Dev-Experience (DX) Hill-Climb Plan

- **Date:** 2026-12-27
- **Baseline commits:** `hydraulics@0cf786a` (measured on `106f4a7`), `cradle@5d1ce8a` (measured on `6ba9419`), Blood `0.0.25 (store vintage #e480e909)`
- **Benchmark host:** Clean 8-core AMD EPYC / 15 GiB RAM Boat VM (`--memory-mib 16384`), `clang 18.1.3`, `ld.lld 18.1.3`

---

## Ground-Truth Baseline (Measured Before DX Waves)

| Repo / Stage | Measured Baseline (8c / 15 GiB) | Root Cause Proven by `--self-profile` / `BLOOD_TEST_PROFILE=1` |
| --- | ---: | --- |
| Hydraulics `blood check --all-errors` (warm / 1-line body edit) | `0.02 s` / `0.06 s` (`0.03 s` daemon) | Frontend incremental checking is already fast |
| Hydraulics `blood build --dev` (1-line body edit) | `1.86 s` (`1.63 s` daemon), `298 MiB` RSS | Fast, 1 object compiled, `emit scan = 29.7 ms` |
| Hydraulics `blood build --release --opt 1/2/3 --lto off` (cold / 1-line edit) | `34.3–37.0 s` / **`15.6–16.3 s`**, **`7.0–7.8 GiB` RSS** | `apps/hydraulics/mirror.blood` (`run_mirror_on` 1,936 LOC + `run_mirror_hyd1` 1,672 LOC) triggers **`12.3 s` `emit scan` + `11.7 s` `emit ir` + `37–50 GB` allocated** (`7.63 GiB` RSS, OOMing 8 GiB Boat VMs!). Stubbing `run_mirror` dropped `scan` to `149 ms` (`83x` faster), `ir` to `391 ms` (`30x` faster), and peak RSS to `705 MiB` (`10.8x` less RAM) |
| Hydraulics `blood build --release --opt 3 --lto thin` (cold / warm no-op / 1-line edit) | `53.08 s` / `18.7–20.5 s` / `21.94 s`, `6.9–7.6 GiB` RSS (`129 s` / OOM on 8 GiB Boat) | Same `run_mirror` release scan cliff + ThinLTO on every dev build |
| Hydraulics `blood test --dev` (cold / **warm no-op** / 1-line leaf edit) | `35.04 s` / **`21.42 s`** / `19.78 s` (`3.72 s` file-scoped) | Verdict cache disabled for `apps/hydraulics`, `pkg/media_native`, `android/server` (`native link inputs could not be proved` because `pkg/media_native` declares system `libs: [...]`). `237/404` tests re-run on every warm no-op. Also `8.20 s` in `AdaptiveJitter` sims + `2.80 s` in `adb_parse` oracle + `1.2 s` real-time TTL sleep |
| Hydraulics non-Blood `make check` (C + Java + contracts + bench) | **`8.41 s`** every run | All 8 targets are `.PHONY` with zero file dependencies and run serially (`test-java` `2.83 s`, `test-vk-video-parse` `1.96 s`, `test-png-encode` `1.23 s`) |
| Hydraulics `./scripts/build-android-server.sh` | **`24–40 s`** (up to `2m20s` under load) | Unconditionally wipes `classes/` + `dex/`, runs `arm64-v8a` and `x86_64` NDK cdylibs sequentially, and uses a random `mktemp -d` `BLOOD_CC` wrapper path on every `x86_64` run |
| Cradle `blood test --dev` vs `--release` (1-line edit `cmd/main`, non-GUI) | `3.43 s` (`75` cached) vs **`11.03 s` (`0` cached)** (`23.84 s` cold, `2–5 min` on 4c Boat w/ GUI) | `cradle/Makefile` `make check` runs `blood test --release`, which disables cached verdicts (`cached=0`) and runs `-O3` LLVM on every edit |
| Cradle `blood build --dev` vs `--opt 2 --lto off` vs `--opt 3 --lto thin` | `1.25 s` incr / `8.13 s` cold / `21.44 s` cold (x2 binaries) | No dev/gate build separation; `make test` also runs `test-vm` (`14.69 s` on `cradle_core` alone) + `test-release` |
| `sw dev` (`somewhere`) | 4c / 8 GiB default, re-uploads all dirty files every `run` | `sw dev up` lacks `--memory-mib`/`--resource-profile`; `sw dev run` re-extracts every file dirty vs `st.BaseSHA` |
| CI (`fairly-certain/.github/reusable-check-blood.yml`) | `33–53 s` macOS Groundbox setup + `72–91 s` run | Zero caching for Blood toolchain, `~/.cache/blood`, or Homebrew/apt dependencies |

---

## Phases & Testable Outcomes

### Phase DX-1: Eliminate the Hydraulics `7.63 GiB` / `12.3 s` Release `emit scan` Cliff (`hydraulics`)
- **Goal:** Decompose `run_mirror_on` (1,936 LOC) and `run_mirror_hyd1` (1,672 LOC) in `apps/hydraulics/mirror.blood` into clean, cohesive stage helpers (setup, transport/stream pump, input/IPC dispatch, frame decode/present, teardown/recording) without changing any runtime behaviour, telemetry, or CLI contract.
- **Testable outcomes:**
  - `blood build --release --opt 1 --lto off --self-profile hydraulics.main`: `emit scan < 500 ms` (down from `12,345 ms`), `emit ir < 1,500 ms` (down from `11,720 ms`), `peak RSS < 1,200 MiB` (down from `7,629 MiB`).
  - Warm 1-line incremental `blood build --release --opt 3 --lto thin`: `< 6 s` and `< 1,200 MiB` RSS (down from `21.94 s` / `7,091 MiB`).
  - `blood check --all-errors`, `blood lint` (0 findings), `431/431` Blood tests, `make test-c test-hyd1 test-java test-vk-live`, and `check-contracts.py` all PASS on Linux Boat, AMD RADV, and Apple Silicon Mac.
  - Independent Astra `xhigh` review `APPROVE`.

### Phase DX-2 (Cradle) + DX-3 (Cradle): Fast Tiered Dev Loop & Cached Dev Tests (`cradle`)
- **Goal:** Adopt Somewhere's tiered verification model and Fairly Certain's `dev`/`gates` vs `dist` build split in `cradle`.
- **Changes:**
  - Add `scripts/check-tier.sh` (POSIX-portable, supports `PLAN=1`, `BASE=origin/main` or `BASE=HEAD`) powering `make fast` (changed files `blood test` + `--dev`), `make smoke` (diff-scoped `blood check` + `blood lint` + changed packages `blood test --dev`), `make check` (`blood check --all-errors` + `blood lint` + `blood test` in `--dev` mode with verdict caching!), `make pre-push` (`check` + `test-release` + `build-dist`), `make build-dev` (`--dev`), `make build` (`--release --opt 2 --lto off`), `make build-dist` / `make install` (`--release --opt 3 --lto thin`), and `make daemon-start|stop|status`.
  - Update `cradle/.github/workflows/ci.yml` so PRs run fast gate checks/builds while `main` keeps full release verification (preserving `wgpu-native` macOS coverage).
- **Testable outcomes:**
  - Warm 1-line edit `make fast`: `< 3 s` (down from `11 s`–`4m55s`).
  - Warm `make check`: `< 5 s` on 8c Boat with `75+` cached `cradle_core` verdicts (vs `0` cached in `--release`).
  - All `267/267` release tests still pass under `make test-release` / `make pre-push`; `make install` still ships `--opt 3 --lto thin`.
  - Independent Astra `xhigh` review `APPROVE`.

### Phase DX-2 (Hydraulics) + DX-3 (Hydraulics): Restore Verdict Caching, Fast Tests, Tiered Makefile & Incremental Android JAR (`hydraulics`)
- **Goal:** Restore Blood test verdict caching for pure-Blood host tests, eliminate redundant C/Java/Android rebuilds, and bring inner-loop feedback under `4 s`.
- **Changes:**
  - **Package boundary split (restore verdict caching):** Extract FFI-free host daemon/mux/IPC/replay/batch/event modules (or pure-Blood subsystems that do not require `hydraulics.media.native` system `libs`) into a clean FFI-free workspace member (e.g. `pkg/daemon` or `pkg/mux`) while keeping `apps/hydraulics` as a thin CLI + `mirror` + `direct_usb` shell. Pure packages retain 100% Blood test verdict caching (zero `native link inputs could not be proved`!).
  - **Slow test hygiene:** Tag long simulation/oracle tests (`@tag("slow")` on the 8 `AdaptiveJitter` sims and `adb_parse` oracle) so `make fast`/`make smoke` can pass `--skip-tag slow` while `make check`/`make pre-push`/CI run every test. Replace the `1,200 ms` real-time TTL sleep in `mux_tests.blood` (and any other `>= 500 ms` test sleeps) with short bounded TTLs (`40–60 ms`) without weakening assertions.
  - **File-tracked C & Java tests + `timeout 60`:** Convert `test-wl-csd`, `test-png-encode`, `test-vk-video-parse`, `test-hyd1`, `test-macos-metal`, `test-macos-audio`, and `test-java` into real prerequisite-tracked stamp/binary rules under `build/` (plus explicit `*-force` or `make clean`), wrapping `java` in a bounded timeout (`60 s`) so Java tests can never hang silently.
  - **Tiered Makefile (`scripts/check-tier.sh`):** Add `make fast`, `make smoke` (`PLAN=1`), `make check` (full tests + incremental C/Java/contracts), `make pre-push` (full + `--opt 3 --lto thin`), `make build-dev` (`--dev`), `make build` (default `--opt 2 --lto off` or configurable `BLOOD_OPT`/`BLOOD_LTO`), `make build-dist` / `make install` (`--opt 3 --lto thin`).
  - **Incremental, parallel, cache-safe `scripts/build-android-server.sh`:**
    - Use a fixed wrapper path `build/android/x86_64-android-cc.sh` (eliminating random `mktemp -d` `BLOOD_CC` cache poisoning).
    - Compute deterministic input hashes for native (`android/server/`, `pkg/proto/`, `pkg/core/`, `workspace.blood`, `package.lock`, NDK version, mode) and Java (`android/java-shim/src`, `stubs`, `android.jar`) to skip unchanged native `.so` or Java/DEX steps (`--force` bypasses stamps).
    - Build `arm64-v8a` and `x86_64` Blood `cdylib`s in parallel when both need rebuilding.
    - Support `--dev` for fast local iteration; default release mode remains 100% byte-identical deterministic (`SOURCE_DATE_EPOCH`, 16 KB `zipalign`, matching SHA-256 across clean and incremental builds!).
- **Testable outcomes:**
  - Hydraulics warm no-op `blood test`: `< 3 s` (down from `21.42 s`), with `>= 320/431` cached verdicts (up from `167`).
  - Hydraulics warm no-op non-Blood `make check-contracts test-c test-hyd1 test-java test-bench`: `< 0.5 s` (down from `8.41 s`).
  - Hydraulics Java-only `./scripts/build-android-server.sh` rebuild: `< 5 s` (down from `24–40 s`), and release JAR SHA-256 is byte-identical between clean (`--force`) and incremental builds!
  - Independent Astra `xhigh` review `APPROVE`.

### Phase DX-4: `sw dev` Sizing/Delta-Hash Sync (`somewhere`) & CI Caching (`fairly-certain/.github`)
- **Goal:** Eliminate remote sandbox OOMs, redundant dirty-file syncs, and cold CI setup overhead.
- **Changes:**
  - **`somewhere` (in an isolated clean git worktree off `origin/main`):**
    - Add `--memory-mib` and `--resource-profile` flags to `sw dev up` (`clients/cli/pkg/cli/dev.go`), forwarded into `machine.create.v1` with validation and tests in `dev_test.go`.
    - Add per-file SHA-256 delta tracking in `sw dev sync`/`run` (`dev_state.go`) so unchanged uncommitted files are skipped instead of re-uploaded and mtime-clobbered on every run (handling deletions and `--full` / base-SHA fallback safely!).
  - **`fairly-certain/.github` (`reusable-check-blood.yml`):**
    - Cache Blood toolchain (`~/.blood/toolchains/${BLOOD_VERSION}`), `~/.cache/blood/pkg` (locked packages), and `~/.cache/blood` (workspace/object cache with restore keys), plus optional macOS Homebrew cache, while keeping cache keys isolated by OS, Blood version, and `package.lock` hash.
- **Testable outcomes:**
  - `sw dev up --memory-mib 16384` and content-hash `sw dev sync` unit tests pass in `somewhere` (`make smoke` + Astra `xhigh` `APPROVE`).
  - CI runs on `hydraulics` and `cradle` pass green with Blood cache hit on second run, cutting macOS Groundbox setup from `33–53 s` to `~10 s`.

---

## What's Next
1. Provision 8-core / 16 GiB Boat VMs (`boat/hyd-dx-8c`, `boat/cradle-dx-8c`).
2. Launch **DX-1 (Hydraulics `mirror.blood` decomposition)** and **DX-2/3 (Cradle tiered Makefile & cached dev tests)** in parallel via Neon sub-orchestrators with Helium workers, followed by Astra `xhigh` reviews.
3. Follow immediately with **DX-2/3 (Hydraulics verdict cache split, slow-test hygiene, file-tracked C/Java, incremental `build-android-server.sh`)**, then **DX-4 (`somewhere` `sw dev` + `.github` Blood CI caching)**.
4. Record final before/after DX benchmark ledger on 8-core Boat & Apple Silicon Mac, verify 100% green CI, and destroy `boat/hyd-dx-8c` and `boat/cradle-dx-8c`.
