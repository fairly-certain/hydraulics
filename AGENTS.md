# Hydraulics Agent Guide

`hydraulics` (v3, `HYD1` protocol v1) is a native **Blood** (`v0.0.25`) Android screen mirroring, resident daemon, and agent RPC runtime with zero `scrcpy-server` dependency, targeting **Vulkan Video + Wayland + PipeWire** as the primary Linux backend, **SDL3 + FFmpeg** as the cross-platform fallback, a hybrid `android-arm64` / `x86_64` native Blood server (`hydraulics-server.jar`), and integration with [`fairly-certain/cradle`](https://github.com/fairly-certain/cradle) (`../cradle`).

## Locked Repo & Licence Rules
- Public repository: `fairly-certain/hydraulics` (Apache-2.0).
- Apache-2.0 clean-room boundary (matching `scrcpy` and `cradle`). Never link or vendor GPL libraries.
- Upstream reference checkouts (`upstream/scrcpy/`, `upstream/blood/`, `upstream/prebuilt/`) are gitignored and read-only.

## Mandatory References
- Blood skill: `~/.blood/default/share/skill/SKILL.md` (plus `references/{language,errors,traps}.md` and `blood guide <topic>`).
- Master plan: `hydraulics-plan.md`.
- Feature & capability verification matrix: `harness/parity-matrix.tsv`.
- Benchmark ledger: `harness/benchmarks/`.
- When working on Phase 7 (`cradle`), also read `../AGENTS.md` and `../cradle/AGENTS.md`.

## Workspace Boundaries & Capability Hygiene
- `pkg/proto` (`caps: []`) and `pkg/core` (`caps: []`) are **100% pure Blood** and shared by both the desktop client and the `android-arm64` native server. Never add OS/FFI/host capabilities to them.
- `pkg/media` holds typed Blood service contracts. Primary Linux backend is **Vulkan Video + Wayland + PipeWire**; fallback backend is **SDL3 + FFmpeg / VA-API / VideoToolbox / D3D11VA**. Keep C shims minimal and behind `extern service`.
- `pkg/adb` and `pkg/client` take narrow `std.sys.*` services so all state machines and framing run deterministically under `std.sim.NetEnv` and `std.tasks.Tasks.Deterministic`. `pkg/adb/ssh_peer.blood` manages native OpenSSH ControlMaster `--peer` forwarding.
- `pkg/host` (`hydraulics.host`) holds FFI-free host utilities, protocol helpers, and policy logic so Blood test verdict caching stays enabled (zero native link inputs).
- `apps/hydraulics/` implements the clean v2 subcommand CLI (`mirror`, `sessions`, `focus`, `doctor`, `version`, `daemon`, `shot`, `ui`, `input`, `open`, `launch`, `device-info`), JSON-lines IPC v2, host `<10 ms` framebuffer snapshots, and the authenticated `HYD1` daemon client.
- `android/server/` (`--target android-arm64` / `x86_64 --emit cdylib`) shares `pkg/proto` and `pkg/core` and pairs with the minimal hidden-API Java/DEX shim (`com.hydraulics.server.DaemonMain`, `com.hydraulics.server.Server`, Binder RPC bridges) in `android/java-shim/`. No `scrcpy-server` fallback exists.

## Dev Loop & Verification Tiers
- `make fast`: runs `scripts/check-dev-hygiene.py`, then diff-scoped `blood check --all-errors` and `blood test --dev --skip-tag fuzz,uncached,slow` on changed packages only (via `scripts/check-tier.sh`, supports `PLAN=1` and `BASE=<ref>`).
- `make smoke`: runs `scripts/check-dev-hygiene.py`, then diff-scoped `blood check --all-errors`, `blood lint`, and `blood test --dev --skip-tag slow` on changed packages plus dependants.
- `make check`: runs `make hygiene`, workspace `typecheck`, `lint`, `make test-scripts`, incremental `make check-non-blood`, and full `blood test --dev`.
- `make pre-push`: runs `make hygiene`, `typecheck`, `lint`, `make test-scripts`, `make check-non-blood`, `make test-release`, and `make build-dist`.
- `make hygiene`: runs `python3 scripts/check-dev-hygiene.py` (8 static rules; `--self-test` verifies all rules and parser edge cases).
- `make test-scripts`: runs `bash scripts/test-check-tier.sh` and `python3 scripts/check-dev-hygiene.py --self-test`.
- Builds: `make build-dev` (`--dev`), `make build` (`--release --opt 2 --lto off`, configurable via `BLOOD_OPT`/`BLOOD_LTO`), `make build-dist` (`--release --opt 3 --lto thin`, used by `make install`), `make test-release` (`blood test --release --skip-tag sim` + `blood test --dev --tag sim`).
- Daemon: `make daemon-start`, `make daemon-stop`, `make daemon-status`. Use `BLOOD_DAEMON=1` for local serial work.
- Test cohort tags: `@tag("fuzz")` on `(seed: u64)` property tests, `@tag("uncached")` on tests using `extern service`, `std.perf.now_ns`, or `fork {`, `@tag("slow")` on long simulations/oracles, and `@tag("sim")` on deterministic VM-fiber (`Tasks.Deterministic`/`SimClock`) simulations.

## Multi-Agent Roles (Neon + Helium)
- **Coordinator (Neon XHigh):** plans slices, freezes oracles, fans out Helium workers, dispatches independent Neon reviewers, tracks benchmarks, and makes structural island decisions.
- **Workers (Helium High/XHigh):** implement modules, extract golden fixtures, write tests/benchmarks, run Loop A repairs and Loop B optimization experiments. Brief with `blood map --sig` for >1-hop dependencies (TRACTOR signature compaction).
- **Reviewers (Neon High/XHigh):** always a fresh reviewer, never self-approving. Reviews every phase, oracle, and perf hill-climb diff for correctness, Blood idioms, hidden clones/allocs, protocol fidelity, FFI safety, anti-stubbing, and measurement integrity.

## Verification & Hill-Climbing Discipline
1. **Loop A (Correctness):** binary pass/fail gate (`blood test`, `blood check`, `blood lint`, `pkg/verify` differential shrinkers, `verify.breaks` mutation-tested oracles, `std.sim.NetEnv` fault suites, `pkg/verify` `Model` proofs, live device/emulator tests against `hydraulics-server.jar` and `hydraulics doctor --json`). No speculative perf hacks in correctness commits.
2. **Loop B (Performance):** correctness harness frozen and passing 100%. Measure and log every step in `harness/benchmarks/history.tsv` (and `cradle-history.tsv` in Phase 7):
   - Old `hydraulics` vs new `hydraulics` (`blood bench --save/--compare`, `blood profile --save/--compare`, `@budget(max_heap_allocs: 0)`).
   - Upstream `scrcpy` (`v3.3.4` installed and `v5.2` prebuilt) vs `hydraulics` (`blood profile --against`, startup ms, glass-to-glass latency p50/p95/p99, CPU %, RSS MiB, drops).
   - Keep only verified wins that pass Neon code review; revert regressions immediately.
3. **Oracle integrity:** `harness/` fixtures and `parity-matrix.tsv` are read-only to authoring workers. Never silence failures or stub features.
4. **Commits:** small atomic conventional commits (`feat:`, `fix:`, `refactor:`, `perf:`, `test:`, `docs:`) referencing the plan phase. In `fairly-certain/cradle`, stage only explicit paths (never `git add -A`) and run `make check` before every commit.
