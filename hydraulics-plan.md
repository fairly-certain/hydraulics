# Hydraulics Plan — Complete `scrcpy v5.2` Rewrite in Blood + Cradle Integration

## Locked Decisions & Scope

- **Repository:** `fairly-certain/hydraulics`. Keep Apache-2.0 clean-room licence compatibility (matching upstream `scrcpy` and `fairly-certain/cradle`; no GPL dependencies linked or vendored).
- **Primary Linux media & presentation backend:** **Vulkan Video (`VK_KHR_video_decode_*` + `DMA-BUF`) + Wayland + PipeWire** (native zero-copy decode-to-present, decoupled input, low-latency audio).
- **Cross-platform & headless fallback backend:** **SDL3 + FFmpeg / VA-API / VideoToolbox / D3D11VA / `dav1d` / `libopus`** behind the same `pkg/media` Blood service contracts so macOS, Windows, non-Vulkan-Video Linux GPUs, and VMs all work seamlessly.
- **Android server target:** Hybrid native Blood `android-arm64` `cdylib` (`libhydraulics_server.so`) sharing `pkg/proto` and `pkg/core`, paired with a minimal (~1–2k LOC) Java/DEX hidden-API shim inside `app_process`.
- **Agent orchestration & review model:**
  - **Neon coordinator (XHigh):** owns architecture, frozen oracle design, phase gating, benchmark ledger, and island selection.
  - **Helium workers (High/XHigh):** implement modules, port/extract tests, run Loop A correctness repairs, and execute Loop B performance experiments.
  - **Neon code reviewers (High/XHigh, fresh reviewer per review):** independently review every slice, oracle, and perf change for correctness, Blood idioms, hidden clones/allocs, protocol fidelity, safety, and anti-stubbing before anything is accepted. No worker self-approves its own work.
- **Measurement mandate:** Track every improvement quantitatively in `harness/benchmarks/` (CSV/TSV + markdown ledger) across **three comparisons**:
  1. `hydraulics` (previous commit/tag) vs `hydraulics` (new candidate) on every Loop B hill-climb step.
  2. Upstream `scrcpy` (`v3.3.4` host installed and `v5.2` prebuilt) vs `hydraulics` across versions.
  3. `fairly-certain/cradle` + `scrcpy` vs `cradle` + `hydraulics` (initial) vs `cradle` + `hydraulics` (hill-climbed).
- **End-state integration:** Once `hydraulics` beats upstream `scrcpy` cleanly on stability, feature parity, and measured performance, integrate `hydraulics` into `../cradle` (`fairly-certain/cradle`) in place of `scrcpy`, then repeat Neon code review, hill-climbing, and performance measurement inside `cradle`.

---

## Ground-Truth Architecture & Feasibility Summary

### Upstream `scrcpy v5.2` Scale
| Component | Files | LOC | Rewrite Target |
|---|---:|---:|---|
| `app/src/` Tier A (pure logic) | 61 | 11,787 (36.0%) | 100% pure Blood (`pkg/proto`, `pkg/core`, `apps/hydraulics`) |
| `app/src/` Tier B (OS/net/threads/UI logic) | 74 | 12,858 (39.2%) | Blood `std.sys.*` / `std.tasks` / `pkg/adb` / `pkg/client` |
| `app/src/` Tier C (FFmpeg/SDL3/GPU/USB/V4L2) | 49 | 8,125 (24.8%) | Pure algorithms lifted to `pkg/core`; primary Linux **Vulkan Video + Wayland + PipeWire** and fallback **SDL3 + FFmpeg/VA-API/VideoToolbox/D3D11VA** behind `pkg/media` C shims |
| `app/tests/` | 13 | 2,935 | Ported + expanded via `pkg/verify` differential, property, model & `NetEnv` suites |
| `server/src/main/` (91 `.java` + 2 `.aidl`) | 93 | 12,349 | Data plane in Blood `android-arm64` `cdylib` + minimal Java/DEX hidden-API shim |
| `server/src/test/` (JUnit) | 7 | 1,133 | Ported into shared `pkg/proto` & `pkg/core` Blood tests |

### Verified Blood v0.0.23 Platform Findings
- **Verified working today:** `blood 0.0.23`, `std.sys.{Net, Poll, Uring, Process, Fs, Stdio}`, `std.tasks`, `std.sync`, `std.sim.{NetEnv, SimNet, SimPoll}`, `pkg/verify`, `pkg/flac`, `pkg/audio`, `pkg/image`, `pkg/jni`, and live `--target android-arm64` cross-compilation with NDK r29 (`78 KB` PIE exe, `62 KB` `cdylib`).
- **Verified constraints designed around from Day 1:**
  1. **Big-endian wire format:** Use `std.bytes.{push,load}_u{16,24,32,64}_be` directly (`@derive(bind.Pack)` uses LEB128/zigzag).
  2. **Presentation & input:** Blood's `pkg/ui` on Linux currently lacks `UI_CAP_EXTERNAL_TEX`, allocates a fresh `WGPUTexture` per upload (`RGBA8` only), drops raw scancodes, and lacks relative mouse/multitouch/file-drop/gamepad. Primary Linux backend is **Vulkan Video + Wayland** (`zwp_relative_pointer_v1`, `zwp_pointer_constraints_v1`, `wl_touch`, `wl_data_device`, `xkbcommon`, `DMA-BUF` / `VK_KHR_wayland_surface`) behind `pkg/media`, with **SDL3** as cross-platform fallback.
  3. **Live audio output:** Primary Linux backend is **PipeWire** (`libpipewire-0.3`, `-dev` headers already installed on this host), fed by Blood's `pkg/audio` resampler and lock-free ring buffer, with SDL3/CoreAudio fallback.
  4. **Abstract Unix sockets:** `std.sys.Unix` rejects leading NUL bytes; desktop uses TCP (`std.sys.Net`, auto `TCP_NODELAY`), Android native server uses a tiny `extern service` wrapper for `\0scrcpy_<scid>`.
  5. **Android hidden APIs & ABIs:** `SurfaceControl`, `DisplayControl`, `DisplayManager`, `WindowManager`, `InputManager`, `ClipboardManager`, `REMOTE_SUBMIX`/`AudioPolicy`, and `MediaCodecList` stay in a thin Java/DEX shim inside `app_process`. Local Linux `x86_64` AVDs test the desktop client against upstream `scrcpy-server-v5.2`; physical ARM64 phones or Apple Silicon `arm64-v8a` AVDs test the native Blood server.
  6. **Host dev headers:** `libpipewire-0.3-dev` and `libspa-0.2-dev` are already installed. For Phase 3+ native shims, check/provision `libvulkan-dev`, `libwayland-dev`, `wayland-protocols`, `libxkbcommon-dev`, `libdrm-dev`, `libva-dev`, `libusb-1.0-0-dev`, `libopus-dev`, `libdav1d-dev`, `libsdl3-dev`, `libavcodec-dev`, `libavformat-dev`, `libavutil-dev`, `libswresample-dev`, `libavdevice-dev` (or build against pinned local SDK/prefix without polluting system packages). Note `cradle/scripts/blood-cc-linux.sh` if compiling `pkg/ui` on Linux (`anomalyco/blood#229`).

---

## Agentic Conversion, Neon Review & Hill-Climbing Workflow

### Multi-Agent Roles
1. **Coordinator (Neon XHigh):** decomposes vertical slices, curates frozen fixtures and benchmark harness, dispatches parallel Helium workers, schedules Neon reviews, enforces commit discipline, and selects structural evolutionary islands.
2. **Author & Experiment Workers (Helium High/XHigh):** implement Blood modules, port tests, write micro-benchmarks, run Loop A fixes and Loop B optimization candidates. Briefed with TRACTOR-style signature compaction (`blood map --sig` for >1 hop deps, full bodies for 1-hop deps).
3. **Independent Reviewers (Neon High/XHigh):** spawned fresh after every major slice and every Loop B hill-climb round. Read diffs, verify against upstream `upstream/scrcpy/` and `harness/parity-matrix.tsv`, hunt for hidden clones, silent catches, stubs, weak oracle checks, race conditions, unsafe FFI lifetime bugs, and benchmark methodology flaws. Findings must be resolved and re-verified before moving on.

### Two Strictly Separated Loops
- **Loop A (Correctness):**
  - Frozen `harness/` fixtures, differential oracles (`verify.compare` with shrinking), mutation-tested via `verify.breaks(...)`, `std.sim.NetEnv` + `Tasks.Deterministic` fault suites, `pkg/verify` `Model` / `liveness` / `linearizable` proofs, and live bidirectional loopback against real `scrcpy-server-v5.2`.
  - Two-pass lifting: (1) wire/behaviour equivalence, (2) idiomatic zero-copy Blood lift + Neon code review.
- **Loop B (Performance Hill-Climbing):**
  - Correctness harness is **frozen** and must pass 100% on every candidate (`blood test && blood check && blood lint`).
  - Every step logs structured before/after metrics in `harness/benchmarks/history.tsv` comparing:
    - `prev hydraulics` vs `new hydraulics` (`blood bench --save/--compare`, `blood profile --save/--compare`, `@budget(max_heap_allocs: 0)`),
    - `scrcpy v3.3.4` (installed) and `scrcpy v5.2` (prebuilt) vs `hydraulics` (`blood profile --against`, cold startup ms, connect-to-first-frame ms, glass-to-glass p50/p95/p99 ms, steady CPU %, RSS MiB, allocs/frame, jitter drop rate).
  - Keep candidates only when metrics strictly improve (or unlock a structural Pareto win) and pass Neon review; revert regressions immediately.
  - When greedy hill-climbing stalls, branch 2–3 Helium island workers in parallel (OpenEvolve/AlphaEvolve style) to test structural alternatives (`io_uring` vs `epoll`, async USB URB queue depth, Vulkan timeline semaphore sync, SIMD `u8x32` kernels, ring-pool layouts), benchmark head-to-head, Neon-review the winner, and merge.

---

## Phases & Testable Outcomes

### Phase 0 — Harness, Frozen Golden Oracles & Prebuilt Rivals
- **Scope:**
  - Download and SHA-256 verify `scrcpy-server-v5.2` and `scrcpy-linux-x86_64-v5.2.tar.gz` into `upstream/prebuilt/` (gitignored) so both `scrcpy v3.3.4` (system) and `scrcpy v5.2` (prebuilt) exist as live benchmarks and loopback peers.
  - Extract frozen wire-protocol golden fixtures from `upstream/scrcpy/app/tests/` into `harness/fixtures/` and create `harness/benchmarks/history.tsv` + benchmark runner scripts.
  - Record initial baseline measurements of upstream `scrcpy v3.3.4` and `scrcpy v5.2` on a local Android API 35/36.1 emulator.
- **Testable Outcomes:**
  - Frozen fixture corpus passes mutation checks (`verify.breaks(...)`).
  - Baseline benchmark table recorded in `harness/benchmarks/history.tsv`.
  - Neon review passes harness integrity audit.

### Phase 1 — Pure Blood Core & Wire Protocol (`pkg/proto` + `pkg/core`)
- **Scope:**
  - Complete `pkg/proto`: all 23 `ControlMessage` codecs (`0..22`), all 3 `DeviceMessage` codecs (`0..2`), 64-byte device metadata UTF-8 boundary truncation, session & media headers, Opus `AOPUSHDR`/FLAC `fLaC` config slicers, `u16fp`/`i16fp`, strict bounds checks.
  - Complete `pkg/core`: full v5.2 CLI parser & validator (`--list-*`, server arg serializer, `scrcpy` flag compatibility + `hydraulics` extensions like `--list-sessions --json` / `--focus-serial`), `Orientation` group algebra, `Coords`/`PositionMapper`, `AffineMatrix`, `Clock`, `PacketMerger` (zero-`memmove` dual-slice), `VideoRegulator` & `AudioRegulator` algorithms, `AudioBuf` SPSC ring, `HidKeyboard`/`HidMouse`/`HidGamepad`, `PointersState`, `KeyComposition`, `DisplayResizeDebouncer`, `InputManager` state machine.
- **Testable Outcomes:**
  - 100% match against all ported upstream C tests + `verify.compare` differential shrinkers + `pkg/verify` `Model` proofs (orientation/coordinate invariants, ring linearizability).
  - `@budget(max_heap_allocs: 0)` verified on every hot-path codec/encoder/ring op.
  - Neon code review passes with 0 unresolved findings; Loop B micro-benchmark hill-climb recorded against upstream C equivalents.

### Phase 2 — ADB Transport, Direct USB/ADB & Deterministic Client Core (`pkg/adb` + `pkg/client`)
- **Scope:**
  - `pkg/adb`: `devices -l` & `ip route` parsers, `std.sys.Process` (`spawn_io` + `IoChild.abort`) tunnel/server manager (killing the 100 ms forward polling sleep), `file_pusher`, **plus in-process direct USB/ADB transport** (`A_CNXN` 1 MiB `MAX_PAYLOAD`, RSA `A_AUTH`, `OPEN`/`WRTE`/`OKAY`/`CLSE`, asymmetric host-to-device ZLP framing over thin `libusb-1.0` FFI) with automatic fallback to `ADB_SERVER_SOCKET` / port `5037`.
  - `pkg/client`: batched `recv_upto` / `io_uring` demuxer, coalescing controller, zero-alloc receiver, `acksync`, `fps_counter`, `timeout`, single-instance session registry / local Unix IPC socket (so `cradle` never has to scrape `ps` or guess PIDs!), reconnect/teardown state machine.
- **Testable Outcomes:**
  - `std.sim.NetEnv` + `Tasks.Deterministic` fault suite passes (short reads, `EAGAIN`, resets, jitter, ZLP boundaries).
  - `pkg/verify` `Model` + `liveness` proves zero leaked processes/sockets and guaranteed screen-power restore.
  - Live loopback against real `scrcpy-server-v5.2` on local Android emulator streams real packets, injects control events, and beats upstream cold-connect latency.
  - Neon review + Loop B transport/demux hill-climb logged.

### Phase 3 — Live Video Mirror: Vulkan Video + Wayland Primary, SDL3 + FFmpeg Fallback (`pkg/media`)
- **Scope:**
  - **Primary Linux backend:**
    - **Vulkan Video** (`VK_KHR_video_decode_queue`, `VK_KHR_video_decode_h264`, `VK_KHR_video_decode_h265`, `VK_KHR_video_decode_av1`) decoding into pooled `VkImage`s / `DMA-BUF` with zero CPU readback and zero per-frame object churn, presented directly via **Wayland** (`VK_KHR_wayland_surface`, `xdg_shell`, `wp_fractional_scale`, `wp_viewporter`, `zwp_relative_pointer_v1`, `zwp_pointer_constraints_v1`, `wl_touch`, `wl_data_device`, `xkbcommon`), with input decoupled from VSync presentation.
  - **Cross-platform & fallback backend:**
    - **SDL3 + FFmpeg** (`VA-API`/EGL with pooled `EGLImage` cache, `VideoToolbox`/Metal with pooled textures, `D3D11VA`, plus `dav1d`/software decode fallback) behind the exact same `pkg/media` Blood services.
  - Pure-Blood `pkg/image` PNG icons (no FFmpeg icon dependency) and built-in per-stage microsecond telemetry HUD/JSON trace.
- **Testable Outcomes:**
  - Interactive live mirroring on local Android API 35/36.1 emulator across H.264, H.265, AV1, VP8, VP9, plus full keyboard/mouse/touch/UHID/clipboard/flex-display input.
  - Zero steady-state heap allocations in the Blood packet-to-frame handoff (`heap_allocs()` delta == 0 over 1,000 frames).
  - Neon code review + head-to-head glass-to-glass latency, CPU, and RSS benchmarks vs `scrcpy v3.3.4` and `scrcpy v5.2`.

### Phase 4 — PipeWire Audio, Recording, V4L2, OTG/AOAv2 & Full v5.2 Parity
- **Scope:**
  - **Primary Linux audio:** **PipeWire** (`libpipewire-0.3`) low-latency stream fed from Blood `AudioRegulator` + `pkg/audio` resampler + lock-free ring (1–2 copies vs upstream's 4), with pure-Blood `pkg/flac` + raw PCM, thin caller-allocated `libopus` FFI, and SDL3/FFmpeg/CoreAudio fallback (AAC).
  - Recording/muxing (`FLAC`/`WAV` pure Blood + thin `libavformat` shim for `MP4`/`MKV`/`OPUS`), Linux V4L2 sink (`/dev/video*`), USB OTG/AOAv2 HID direct mode, camera controls (torch/zoom), virtual displays (`--new-display`, `--vd-name`, `--vd-desktop-mode`, `--flex-display`), `--audio-dup`, multi-device fan-out.
- **Testable Outcomes:**
  - 100% of `harness/parity-matrix.tsv` client items green with linked automated tests.
  - Adaptive jitter buffer optimised in `std.sim.NetEnv` beating static buffers on latency-vs-drop Pareto frontier.
  - Neon code review + Loop B audio/mux/E2E hill-climb logged.

### Phase 5 — Hybrid Native Blood `android-arm64` Server (`android/server/` + `android/java-shim/`)
- **Scope:**
  - `android/server/` (`--target android-arm64 --emit cdylib` sharing `pkg/proto` and `pkg/core`): options parser, POSIX abstract Unix sockets + `writev()` single-syscall framing, bounds-checked wire control parser, direct `/dev/uhid` (zero-alloc 1000 Hz input), `AMediaCodec` (`libmediandk.so`) video/audio encoding loops, GLES 2.0/EGL 1.4 affine filter, POSIX cleanup watchdog (eliminating the second ART VM).
  - `android/java-shim/`: minimal ~1–2k LOC Java/DEX hidden-API shim in `app_process`.
- **Testable Outcomes:**
  - Clean `blood build --target android-arm64 --emit cdylib` + `d8` DEX build.
  - Bidirectional interop verified (`scrcpy v5.2` <-> `hydraulics` server, and `hydraulics` client <-> `scrcpy-server-v5.2`).
  - Verified on physical ARM64 Android phone or Apple Silicon Mac `arm64-v8a` emulator.
  - Neon code review + server latency/GC/CPU comparison vs Java `scrcpy-server-v5.2`.

### Phase 6 — Relentless Standalone `hydraulics` Hill-Climbing & Benchmarking
- **Scope:**
  - Multiple rounds of Loop B optimization (greedy ratchets + parallel Helium evolutionary islands + Neon reviews): `--opt 3 --lto thin --pgo`, `BLOOD_CPU=native`, Blood `u8x32` SIMD kernels, `io_uring` multishot recv, async USB URB depth, Vulkan queue sync, adaptive jitter tuning, startup time elimination.
  - Produce a complete, reproducible benchmark report comparing `scrcpy v3.3.4`, `scrcpy v5.2`, `hydraulics` initial, and `hydraulics` hill-climbed across every metric.
- **Testable Outcomes:**
  - `hydraulics` demonstrably beats `scrcpy v3.3.4` and `scrcpy v5.2` on startup time, glass-to-glass latency, hot-path allocs (`0`), CPU %, and RSS with zero correctness or lint regressions.
  - Neon final standalone gate sign-off.

### Phase 7 — Integrate `hydraulics` into `fairly-certain/cradle` + Cradle Hill-Climbing
- **Target repo:** `../cradle` (`fairly-certain/cradle`, Blood `v0.0.23`, Apache-2.0, live Linux + macOS GitHub CI).
- **Invariants to respect:**
  - Follow `fairly-certain/AGENTS.md` and `fairly-certain/cradle/AGENTS.md` strictly (check `git status -sb`, stage only explicit paths, never `git add -A`, keep `cradle_core` `needs {}` pure, route all host commands through `service Runner`, preserve Apache-2.0 clean-room boundary, pass `make check` with 0 lint findings).
  - Keep `cradle`'s GitHub Actions CI green while `hydraulics` remains local-only: integrate via the installed `hydraulics` CLI binary (`~/.local/bin/hydraulics`) and its fast JSON/control-socket contract (with clean `NotInstalled` / optional `scrcpy` fallback behaviour in CI/environments without `hydraulics`, rather than an unfetchable local `.Path` workspace dep).
- **Integration Scope:**
  - Install `hydraulics` (`~/.local/bin/hydraulics`) and wire `cradle` to use `hydraulics` as its primary Android mirroring engine:
    - `pkg/providers/providers.blood`: update `doctor` probe, `mirror_target()`, `active_mirror_serials()`, `find_running_mirror_pid()`, and single-instance window focus.
    - Replace `cradle`'s brittle `ps` scraping on every `cradle-gui` tick with `hydraulics`'s fast session registry / Unix control socket (`hydraulics --list-sessions --json` & `--focus-serial <serial>`).
    - Replace `cradle`'s hardcoded `sleep 0.6` + static port `15037` shell wrapper for SSH-peer Android mirroring (`providers.blood:776`) with dynamic port allocation + readiness probe or native `hydraulics` ADB socket forwarding.
    - `pkg/core/config.blood` & `parse.blood`: add `hydraulics_args` while keeping backward-compatible support for `scrcpy_args` in user configs; update `FakeRunner` tests, CLI help, GUI badges, and `README.md`.
- **Cradle Review, Hill-Climbing & Performance Measurements:**
  - Baseline `cradle + scrcpy` (`v3.3.4` and `v5.2`) BEFORE modifying `cradle`: measure `cradle mirror` launch-to-first-frame time, single-instance focus latency, SSH-peer tunnelled mirror startup time, `cradle-gui` active-session refresh latency/CPU, and multi-device memory/CPU.
  - Run Neon code review on the `cradle` integration diff + `make check` (`blood check --all-errors`, `blood lint`, `blood test --release`, `make build-all`).
  - Repeat Loop B hill-climbing inside `cradle` + `hydraulics` (with Helium experimenters + Neon reviewers) until `cradle + hydraulics` beats both `cradle + scrcpy` and initial `cradle + hydraulics` across every measured metric, logging all results in `harness/benchmarks/cradle-history.tsv`.

---

## What's Next
Run the full autonomous `/goal` workflow across Phases 0 through 7 using Neon (coordinator + independent code reviewer) and Helium (parallel implementation & hill-climbing workers).
