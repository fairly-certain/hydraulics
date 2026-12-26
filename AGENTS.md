# Hydraulics Agent Guide

`hydraulics` is a maximal rewrite of `genymobile/scrcpy` (v5.2, tag `v5.2`, commit `ac19d5fc`) in **Blood** (`v0.0.23`), targeting **Vulkan Video + Wayland + PipeWire** as the primary Linux backend, **SDL3 + FFmpeg** as the cross-platform fallback, a hybrid `android-arm64` native Blood server, and integration with [`fairly-certain/cradle`](https://github.com/fairly-certain/cradle) (`../cradle`).

## Locked Repo & Licence Rules
- Public repository: `fairly-certain/hydraulics` (Apache-2.0).
- Apache-2.0 clean-room boundary (matching `scrcpy` and `cradle`). Never link or vendor GPL libraries.
- Upstream reference checkouts (`upstream/scrcpy/`, `upstream/blood/`, `upstream/prebuilt/`) are gitignored and read-only.

## Mandatory References
- Blood skill: `~/.blood/default/share/skill/SKILL.md` (plus `references/{language,errors,traps}.md` and `blood guide <topic>`).
- Master plan: `hydraulics-plan.md`.
- Feature parity tracker: `harness/parity-matrix.tsv`.
- Benchmark ledger: `harness/benchmarks/`.
- When working on Phase 7 (`cradle`), also read `../AGENTS.md` and `../cradle/AGENTS.md`.

## Workspace Boundaries & Capability Hygiene
- `pkg/proto` (`caps: []`) and `pkg/core` (`caps: []`) are **100% pure Blood** and shared by both the desktop client and the `android-arm64` native server. Never add OS/FFI/host capabilities to them.
- `pkg/media` holds typed Blood service contracts. Primary Linux backend is **Vulkan Video + Wayland + PipeWire**; fallback backend is **SDL3 + FFmpeg / VA-API / VideoToolbox / D3D11VA**. Keep C shims minimal and behind `extern service`.
- `pkg/adb` and `pkg/client` take narrow `std.sys.*` services so all state machines and framing run deterministically under `std.sim.NetEnv` and `std.tasks.Tasks.Deterministic`.
- `android/server/` (`--target android-arm64 --emit cdylib`) shares `pkg/proto` and `pkg/core` and pairs with a minimal hidden-API Java/DEX shim in `android/java-shim/`.

## Multi-Agent Roles (Neon + Helium)
- **Coordinator (Neon XHigh):** plans slices, freezes oracles, fans out Helium workers, dispatches independent Neon reviewers, tracks benchmarks, and makes structural island decisions.
- **Workers (Helium High/XHigh):** implement modules, extract golden fixtures, write tests/benchmarks, run Loop A repairs and Loop B optimization experiments. Brief with `blood map --sig` for >1-hop dependencies (TRACTOR signature compaction).
- **Reviewers (Neon High/XHigh):** always a fresh reviewer, never self-approving. Reviews every phase, oracle, and perf hill-climb diff for correctness, Blood idioms, hidden clones/allocs, protocol fidelity, FFI safety, anti-stubbing, and measurement integrity.

## Verification & Hill-Climbing Discipline
1. **Loop A (Correctness):** binary pass/fail gate (`blood test`, `blood check`, `blood lint`, `pkg/verify` differential shrinkers, `verify.breaks` mutation-tested oracles, `std.sim.NetEnv` fault suites, `pkg/verify` `Model` proofs, live loopback vs real `scrcpy-server-v5.2`). No speculative perf hacks in correctness commits.
2. **Loop B (Performance):** correctness harness frozen and passing 100%. Measure and log every step in `harness/benchmarks/history.tsv` (and `cradle-history.tsv` in Phase 7):
   - Old `hydraulics` vs new `hydraulics` (`blood bench --save/--compare`, `blood profile --save/--compare`, `@budget(max_heap_allocs: 0)`).
   - Upstream `scrcpy` (`v3.3.4` installed and `v5.2` prebuilt) vs `hydraulics` (`blood profile --against`, startup ms, glass-to-glass latency p50/p95/p99, CPU %, RSS MiB, drops).
   - Keep only verified wins that pass Neon code review; revert regressions immediately.
3. **Oracle integrity:** `harness/` fixtures and `parity-matrix.tsv` are read-only to authoring workers. Never silence failures or stub features.
4. **Commits:** small atomic conventional commits (`feat:`, `fix:`, `refactor:`, `perf:`, `test:`, `docs:`) referencing the plan phase. In `fairly-certain/cradle`, stage only explicit paths (never `git add -A`) and run `make check` before every commit.
