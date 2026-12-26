# Hydraulics v3 Plan — Agent-Native Mobile Runtime, Persistent Host Mux, On-Device Semantics, Flight Recorder & Performance Hill-Climbing

## Why Hydraulics v3

Hydraulics v2 (`1b1d6a4`) + Cradle (`b4ec96a`) broke strict `scrcpy` drop-in compatibility and delivered a resident authenticated Android daemon (`hydraulicsd`), the multiplexed `HYD1` wire protocol, native `--peer` SSH ControlMaster, JSON-lines IPC v2, and in-process Android Binder RPCs. Local device operations dropped below `10 ms` (`4.78 ms` `ui`, `3.40 ms` `key back`, `3.94 ms` `tap`, `6.87 ms` mirrored JPEG), and macOS 3s CPU beat Homebrew `scrcpy v5.2` by `14.5%` to `18.8%`.

That performance shift exposes the next true bottlenecks in real-world coding-agent and automated QA workflows:

1. **Per-command CLI and SSH tunnel overhead:** Every `cradle` or `hydraulics` CLI invocation spawns a process, discovers devices, opens and cancels an SSH ControlMaster forward (`178.27 ms` for `--peer mac device-info`, `340–424 ms` for `--peer mac shot`), and repeats a `HYD1` handshake.
2. **LLM turns and blind waits:** Agents still issue one tool call per tap/type and sleep blindly waiting for Android animations, layouts, or network loads, wasting seconds per step and causing mid-animation tap flakes.
3. **Full-resolution pixel readback on physical USB 2.0 phones:** Headless `SurfaceControl.captureDisplay` reads back full `1080x2400` RGBA (`10.4 MB`) to CPU before scaling or compressing (`185.96 ms` PNG / `188.01 ms` JPEG on USB 2.0).
4. **Mirrored `cradle open` regression (`45.68 ms` vs `15.70 ms` daemon):** Live mirror IPC `open_url` still runs `adb shell am start` instead of multiplexing `HYD1_RPC_OPEN_URL` over the already-open daemon connection.
5. **Observability, replay, and remaining mirror latency headroom:** Agents still shell out to `adb logcat` on crashes, have no always-on video ring buffer for instant failure repros, cannot replay learned flows deterministically without an LLM, and macOS warm `first_texture_ms` (`247–325 ms`) and Linux 3s CPU (`76.47 ms` vs `50.00 ms` v1) still have concrete profiling headroom.

---

## Hard Invariants (Carry Forward From v2)

- **Licence:** Apache-2.0 clean-room boundary across `hydraulics`, `cradle`, and `homebrew-tap`. Zero linked or vendored GPL libraries (`ldd` on Linux resolves only `libm`, `libwayland-client`, `libxkbcommon`, `libpipewire-0.3`, `libc`, `libffi`). Runtime `dlopen` of host FFmpeg remains transparent via `hydraulics doctor --json` (`ffmpeg_license`).
- **Purity & hygiene:** Keep `pkg/proto` and `pkg/core` (in `hydraulics`) and `pkg/core` (`cradle_core`, `needs {}` in `cradle`) 100% pure. Maintain `0` `blood lint` findings, `-Wall -Wextra -Werror` across C shims, C11 ASan/UBSan tests, JVM `ShimUnitTests`, and `scripts/check-contracts.py` (3-way Blood/C/Java `HYD1` constant sync) on Linux and macOS arm64.
- **Security & isolation:**
  - Resident Android `localabstract:hydraulicsd` enforces BOTH `SO_PEERCRED` (`uid == 2000 || uid == 0`) AND the per-boot 128-bit token from `0600` `/data/local/tmp/hydraulicsd.state`.
  - Desktop Unix sockets (`hydraulics-mux`, session IPC, MCP stdio) enforce `0600` private directories/sockets, `O_NOFOLLOW` + `fstat` EUID ownership checks, peer isolation, bounded frame/line sizes, partial-read-aware idle + total deadlines, and zero token/secret leaks in logs or JSON errors.
  - Strict fail-closed mutation dispatch across every RPC (`dispatched: true|false`, unique top-level JSON keys, never replaying ambiguous mutations) and `cradle` owner-guard enforcement (`--force`/`--dry-run`) on every mutating action (`tap`, `swipe`, `type`, `key`, `open`, `launch`, `semantic`, `batch`, `replay`, `fleet`).
- **Physical phone safety:** Always pass `--no-control` when benchmarking mirroring against the physical USB phone on `ssh mac`, and restrict physical phone tests to read-only RPCs (`device-info`, `ui`, `shot`, `wait-idle`, `logcat`, `app-state`).
- **Benchmark provenance & privacy:** Never commit personal device serials, private LAN/Tailscale IPs, or home-directory paths. Record all final benchmark rows in `harness/benchmarks/v3-history.tsv` strictly on committed HEADs matching installed `--opt 3 --lto thin` binaries.

---

## Multi-Agent Operating Model (Orchestrator -> Wave Neon Sub-Orchestrators -> Helium Workers -> Astra Review)

1. **Top-Level Orchestrator (`Gemini Neon XHigh`):** Owns v3 architecture, wave sequencing, cross-repo commits and pushes, independent Astra reviews, Neon finding triage, committed-HEAD Linux + `ssh mac` benchmarks, matching installs, and CI verification.
2. **Per-Wave Sub-Orchestrators (`Gemini Neon (High)` / `Gemini Neon (XHigh)`):** One dedicated Antigravity Neon sub-orchestrator per wave (Wave 1, Wave 2, Wave 3). Each sub-orchestrator decomposes its wave into non-overlapping vertical slices, fans out parallel **`Gemini Helium (High)` / `Gemini Helium (XHigh)`** workers to implement code, tests, and experiments, reviews every worker diff critically, runs the full local verification suites (`make check`, `make build`, C ASan/UBSan, JVM `ShimUnitTests`, `cradle` checks), and hands back a clean verified state to the Top-Level Orchestrator.
3. **Independent Cross-Provider Code Review (`codex` / `gpt-6.3-astra` via `delegate_task`):**
   - `reasoningEffort: "high"` after Waves 1 and 2; `reasoningEffort: "xhigh"` after Wave 3 (final audit).
   - **Mandatory Neon Triage:** Independently verify every Astra finding against code or a live reproducer before editing. Fix every real defect with a regression test and re-check with Astra until `APPROVE`. Log concise 1-line rationales if any pure style nit is dismissed.

---

## Wave 1: Persistent Host Mux, Native MCP Server, Mirrored `HYD1_RPC_OPEN_URL` & GPU `frameScale` Capture

### Goals & Deliverables
1. **Persistent Host Daemon Multiplexer (`hydraulics serve` / `hydraulics-mux`):**
   - Add a lightweight local host daemon (`apps/hydraulics/mux.blood` + `pkg/client/mux_ipc.blood`) listening on a private `0600` Unix socket (`<sessions_dir>/mux.sock`, verified with `O_NOFOLLOW` + `fstat` EUID ownership and bounded idle/total deadlines).
   - Maintains one warm, authenticated `HYD1` connection (plus one persistent SSH ControlMaster port forward per `--peer <host>`) keyed by `(peer, serial)`, automatically evicting idle device connections after a configurable TTL (default `120 s`), reconnecting transparently ONLY on explicit pre-dispatch stale/disconnect errors (strictly preserving B2/B3 fail-closed mutation semantics!).
   - Transparently accelerates `hydraulics` CLI RPC commands (`device-info`, `shot`, `ui`, `input`, `open`, `launch`) via `--mux` / auto-discovery when `mux.sock` is live (with `--no-mux` escape hatch and fail-closed dispatch propagation).
   - Expose `hydraulics mux {start,stop,status} [--json]` and integrate mux health/status into `hydraulics doctor --json` and `cradle doctor --json`.
2. **Native Cradle MCP Server (`cradle mcp`):**
   - Implement a zero-dependency JSON-RPC 2.0 / MCP stdio server in `cradle` (`pkg/mcp/` + `cmd/cradle/main.blood`: `cradle mcp [--peer HOST ...] [--allow-control]`) backed by `hydraulics-mux` (auto-starting or connecting to `mux.sock` cleanly and tearing down cleanly on stdin EOF / `SIGINT`).
   - Expose typed, owner-guard-enforced tools: `list_devices`, `device_info`, `ui_tree`, `screenshot`, `tap`, `swipe`, `type_text`, `press_key`, `open_url`, `launch_app` (and Wave 2/3 tools as they land). Enforce read-only safety by default unless `--allow-control` or per-call owner check passes, and support `dry_run` on every mutating tool.
   - Strict protocol hygiene: reject duplicate top-level JSON keys, enforce max message byte cap, handle `Content-Length` / newline-delimited JSON-RPC framing cleanly, never log to stdout (stderr only).
3. **Mirrored `HYD1_RPC_OPEN_URL` Fast Path (`45.68 ms` -> `<= 10 ms`):**
   - Route live mirror IPC `{"op":"open_url","url":"..."}` inside `run_mirror_hyd1` over the resident daemon's `HYD1_RPC_OPEN_URL` (`opcode=13`) instead of shelling out to `adb shell am start`.
   - Keep full synchronous Android error verification, URL redaction, and structured `{ok, code, dispatched, error}` replies intact.
4. **GPU Hardware-Scaled & Cropped On-Device Capture (`frameScale` + `sourceCrop` + WebP):**
   - Extend `HYD1_RPC_SNAPSHOT` JSON request schema (`max_size`, optional `crop: {x,y,w,h}`, optional `format: "png"|"jpeg"|"webp"` with new 3-way constant `HYD1_SNAP_FMT_WEBP = 4` synced in `check-contracts.py`).
   - In `AgentRpcBridge.java`, compute `frameScale = min(1.0f, max_size / max(w, h))` and pass `.setFrameScale(frameScale)` and `.setSourceCrop(rect)` directly to `ScreenCapture.DisplayCaptureArgs.Builder` (and `SurfaceControl.DisplayCaptureArgs.Builder`) so SurfaceFlinger downscales/crops on GPU **before** CPU readback. Gracefully fall back to CPU scale/crop when an older Android build lacks the builder method.
   - Add WebP (`Bitmap.CompressFormat.WEBP_LOSSY` on API 30+, `WEBP` on API 28–29) support on-device and `hydraulics shot --format webp --crop X,Y,W,H` + `cradle shot --max-size N --format png|jpeg|webp --crop X,Y,W,H`.

### Testable Outcomes & Targets (Wave 1 Gate)
- Warm `--peer mac` `device-info` via mux: **`<= 25 ms`** (down from `178.27 ms`, `>= 7x` faster).
- Warm local `device-info` / `ui` / `tap` via mux: **`<= 2.5 ms`** (down from `3.9–7.8 ms`).
- Mirrored `cradle open`: **`<= 12 ms`** (down from `45.68 ms`, beating v1 `20.84 ms`).
- Physical Mac USB phone `shot --max-size 1024 --format jpeg|webp` via GPU `frameScale`: **`<= 55 ms`** (down from `185–188 ms` full-res).
- Pure unit tests for `mux_ipc`, `mcp` JSON-RPC framing/duplicate-key rejection/owner-guard enforcement, loopback mux tests (pre-dispatch reconnect vs post-dispatch fail-closed), JVM `ShimUnitTests` for `frameScale`/`sourceCrop`/WebP, `make check` on Linux & `ssh mac`, Astra `high` review -> `APPROVE`, green CI.

---

## Wave 2: Agent Superpowers Inside `hydraulicsd` (Compact Ref UI, Semantic Actions, Event-Driven Waits, Atomic Batch & Set-of-Mark)

### Goals & Deliverables
1. **Compact Ref-Indexed UI Tree (`ui --compact`) & Structural Diffs (`ui --diff`):**
   - Add a pure Blood compaction & diff engine (`pkg/core/ui_tree.blood`) plus server-side ref assignment in `AgentRpcBridge.java`:
     - Assign deterministic short refs (`@e1`, `@e2`, ...) per snapshot generation (`snapshot_id`) to interactive/meaningful nodes, pruning empty container wrappers so typical Android screens shrink by `70%` to `90%` in JSON tokens.
     - Compute structured diffs (`added`, `removed`, `changed` nodes) against the previous snapshot (`ui --diff`), returning a minimal delta when the screen changed slightly or `{"changed":false}` when static.
2. **On-Device Semantic Actions (`HYD1_RPC_SEMANTIC_ACTION = 17`):**
   - Resolve targets **live on Android at execution time** inside `AgentRpcBridge.java` (zero stale-coordinate races):
     - Selectors: `ref` (`@e4` + `snapshot_id` staleness check), `text`, `text_contains`, `resource_id`, `content_desc`, `class_name`, `index`, `clickable`, `enabled`.
     - Actions: `tap`, `long_press`, `fill` (focus + clear/set text via `ACTION_SET_TEXT` or fallback key injection), `scroll_to` (bounded scroll-and-recheck loop up to `max_scrolls`).
     - Expose via `hydraulics act` (`tap-node`, `fill`, `scroll-to`), `cradle act` / `cradle tap --text/--id/--ref`, and `cradle mcp` tools with full owner-guard, `--dry-run`, and fail-closed `dispatched` semantics.
3. **On-Device Event-Driven Waits (`HYD1_RPC_WAIT = 16`):**
   - Implement push-driven wait primitives inside `AgentRpcBridge.java` using `UiAutomation.setOnAccessibilityEventListener` (zero polling sleep loops, bounded `timeout_ms` capped at `30,000 ms`, clean cancellation on disconnect/shutdown):
     - `wait_for`: block until a selector matches (`present`, `gone`, `enabled`, `focused`) or `activity` matches.
     - `wait_idle`: block until no accessibility window/content change events arrive for `quiet_ms` (e.g. `150 ms`).
     - `wait_change`: block until the UI tree hash or a lightweight downscaled visual frame hash changes from baseline.
   - Expose via `hydraulics wait`, `cradle wait`, and `cradle mcp` (`wait_for`, `wait_idle`, `wait_change`).
4. **Atomic Multi-Step On-Device Macros (`HYD1_RPC_BATCH = 18`):**
   - Execute an ordered sequence of steps (`tap`, `semantic`, `input`, `open`, `launch`, `wait`, `ui`, `shot`) in **one single `HYD1` round-trip** on Android (`max_steps = 32`, single monotonic deadline, structured per-step trace with `step_index`, `ok`, `elapsed_ms`, `dispatched`, stopping immediately on first failure with optional `capture_on_error: true` returning the failure UI tree + compact screenshot!).
   - Expose via `hydraulics batch`, `cradle batch`, and `cradle mcp` (`run_batch`), preserving strict fail-closed semantics (never replay a partially dispatched batch!) and owner-guard validation BEFORE dispatching step 0.
5. **Fast Native Set-of-Mark (SoM) Annotated Screenshots & Element Crops (`shot --annotate`, `shot --node @e4`):**
   - Implement a zero-dependency C/Blood RGBA box + crisp bitmap-font label renderer (`pkg/media_native/c/hydraulics_io.{h,c}` + pure layout planner in `pkg/core/som.blood`) drawing high-contrast bounding boxes and `@e1`, `@e2` labels directly onto the decoded framebuffer or hardware-scaled snapshot before PNG/JPEG encoding (`< 12 ms` total on mirrored frames!).
   - Add visual diff detection (`shot --diff-threshold`) returning changed bounding box + diff ratio (`0.0..1.0`) so agents skip redundant VLM image uploads when nothing visually changed.

### Testable Outcomes & Targets (Wave 2 Gate)
- `ui --compact` shrinks full emulator UI JSON by **`>= 65%`** while preserving 100% of interactive targets and ref coordinates.
- Event-driven `wait-for` returns within **`<= 25 ms`** of an accessibility state change (zero blind `sleep`).
- 5-step `batch` macro (`tap` -> `wait-for` -> `fill` -> `tap` -> `ui`) executes in **1 `HYD1` round-trip** (`< 150 ms` total on emulator excluding app render time).
- Set-of-Mark annotated 1080p JPEG snapshot on mirrored session: **`<= 15 ms`**; PNG **`<= 35 ms`**.
- C11 ASan/UBSan tests for SoM overlay bounds/clipping, pure Blood `ui_tree` + `som` + `batch` schema tests, JVM `ShimUnitTests` for selector matching/staleness/wait cancellation, `check-contracts.py` synced for opcodes `16..18`, `make check` on Linux & `ssh mac`, Astra `high` review -> `APPROVE`, green CI.

---

## Wave 3: Flight Recorder, In-Process Observability, Semantic Replay, Fleet Fan-Out & Final Loop B Performance Marathon

### Goals & Deliverables
1. **Zero-Copy Compressed Video Flight Recorder & Instant Bug Bundles (`record-ring` / `cradle bundle-failure`):**
   - Add an optional bounded in-memory compressed packet ring buffer (`pkg/core/ring_recorder.blood`, default `15–30 s` / `8 MiB` cap, `@budget(max_heap_allocs: 0)` steady-state overwrite, dropping oldest GOP cleanly at IDR keyframe boundaries) inside `hydraulics` mirror sessions + IPC command `{"op":"dump_ring","path":"..."}` muxing a valid MP4/MKV directly from the ring in `< 50 ms`!
   - Record synchronised action/event timeline entries alongside ring packets so every bug bundle includes: MP4 clip, action timeline JSON, before/after compact UI trees, and filtered `logcat`.
2. **In-Process Observability RPCs (`HYD1_RPC_LOGCAT = 19`, `HYD1_RPC_APP_STATE = 20`):**
   - `HYD1_RPC_LOGCAT`: bounded in-daemon `logcat -d` slice filtered by package/PID/level/since-timestamp + crash/ANR buffer (`-b crash`), capped in bytes with strict timeout and redaction.
   - `HYD1_RPC_APP_STATE`: single-RPC snapshot of foreground package/activity, `gfxinfo` frame jank percentiles (when available), screen lock/wake state, battery/thermal, and active notifications summary.
   - Wire `cradle bundle-failure <target> --out <dir>` and `cradle mcp` (`get_logs`, `app_state`, `bundle_failure`).
3. **Self-Healing Semantic Flow Recorder & Deterministic Replay (`hydraulics replay` / `cradle replay`):**
   - Define a clean, versioned pure-Blood JSON flow schema (`pkg/core/flow.blood`) storing multi-attribute selectors (`resource_id`, `text`, `content_desc`, `role`, fallback normalised `[x, y]` ratios), `wait_for`/`wait_idle` guards, and assertions.
   - Execute recorded flows deterministically via `hydraulics-mux` + `HYD1_RPC_BATCH` / `HYD1_RPC_SEMANTIC_ACTION` at full native speed with zero LLM calls, reporting exact failing step + diagnostic bundle on regression so an agent can heal only the broken step.
4. **Multi-Device Fleet Fan-Out (`cradle fleet`):**
   - Run a read-only inspection (`device-info`, `ui --compact`, `shot`) or gated semantic flow (`--force` required for mutations, `--dry-run` supported) concurrently across selected Android devices (local USB, emulators, and remote `--peer` devices via `hydraulics-mux`), aggregating structured per-device results, timing breakdowns, and cross-device UI/visual diffs.
5. **Final Loop B Performance Hill-Climbing Marathon (at least 3 measured rounds across Linux & Apple Silicon Mac):**
   - **Round 1 (macOS warm `first_texture_ms` -> target `< 180 ms`, stretch `< 150 ms`):** Cache last known display geometry per serial in private host state so SDL3/Metal window + pipeline pre-warms in parallel with `HYD1` handshake (resizing seamlessly on geometry mismatch) and profile `MediaCodec` startup / VideoToolbox first-frame submit path.
   - **Round 2 (Linux 3s `cpu_ms` -> target `<= 50 ms` matching v1):** Profile the `~26 ms` startup+3s CPU delta between v1 (`50.00 ms`) and v2 (`76.47 ms`) on Linux Vulkan+Wayland (JAR SHA-256 caching by `(mtime, size, inode)`, zero-copy Wayland/Vulkan init, poll wake frequency) and reclaim it without regressing `first_texture_ms` (`< 95 ms`).
   - **Round 3 (End-to-End Agent Loop & Mux/USB Tuning):** Tune `hydraulics-mux` buffer reuse, `SurfaceControl` `frameScale` + JPEG/WebP encode path, and `HYD1_RPC_BATCH` wire overhead across Linux emulator, `--peer mac` SSH ControlMaster, and physical Apple Silicon USB 2.0 phone (`--no-control`).
   - Record complete committed-HEAD ledger in `harness/benchmarks/v3-history.tsv` comparing `scrcpy v5.2` vs `hydraulics v1` vs `hydraulics v2` vs `hydraulics v3`.

### Testable Outcomes & Targets (Wave 3 Gate)
- Flight-recorder ring dump writes a valid playable MP4 in **`<= 50 ms`** with `0` steady-state heap allocations while recording.
- `cradle bundle-failure` produces complete diagnostic bundle (MP4/PNG, UI tree, `logcat`, `app_state`, action timeline) in **`<= 150 ms`**.
- Semantic replay runs a multi-step emulator flow deterministically in **`< 300 ms`** with zero LLM calls.
- Fleet fan-out runs read-only checks concurrently across `>= 2` targets (local + `--peer mac`) cleanly.
- Final **Astra `xhigh` Audit** across `hydraulics`, `cradle`, and `homebrew-tap` -> clean **`APPROVE`**.
- Matching `--opt 3 --lto thin` installs and deterministic dual-ABI `hydraulics-server.jar` verified on both Linux and Apple Silicon `ssh mac`, `cradle doctor --json` healthy on both, and GitHub Actions CI green across all repos.

---

## What's Next

1. Commit `hydraulics-v3-plan.md` on `hydraulics` `main`.
2. Launch the **Wave 1 Neon Sub-Orchestrator** (spawning parallel Helium workers for `hydraulics-mux`, `cradle mcp`, mirrored `HYD1_RPC_OPEN_URL`, and GPU `frameScale`/WebP capture), review and verify with Astra `high`, benchmark on Linux + `ssh mac`, commit, push, and check CI.
3. Proceed sequentially through **Wave 2** (Neon Sub-Orchestrator -> Helium workers -> Astra `high` review -> benchmarks -> push) and **Wave 3** (Neon Sub-Orchestrator -> Helium workers + 3-round Loop B marathon -> Final Astra `xhigh` audit -> matching Linux + Mac installs -> green CI).
