# Hydraulics v2 Plan — Post-`scrcpy` Architecture, Resident Daemon, Wire Protocol v1 & Agent-First Cradle Integration

## Why Break Drop-In `scrcpy` Compatibility Now

Hydraulics v1 (`989a62e`) achieved 74/74 feature parity with `scrcpy v5.2`, integrated cleanly into `fairly-certain/cradle` (`12c894c`), and beat `scrcpy v5.2` across Linux and macOS startup, CPU, RSS, focus, and session refresh. With `cradle` now owning user and agent workflows on both Linux and Apple Silicon, strict drop-in `scrcpy` compatibility has become the main ceiling on latency, simplicity, and capability:

1. **Cold `app_process` ART boot (`200 to 292 ms` per launch):** Roughly half of every mirror launch is booting a fresh JVM on Android, probing Binder services, and setting up and tearing down tunnels.
2. **Legacy 3-socket `scrcpy` wire protocol:** Separate `video`, `audio`, and `control` sockets, the 1-byte dummy-byte workaround, accept-order socket assignment, and the 47-int / 11-str positional JNI array introduce race surfaces, extra RTTs, and no path for dynamic bitrate adaptation, pause-on-minimise, structured wire errors, or RPCs.
3. **Shell-scripted SSH tunnelling and polling:** `cradle` still wraps peer mirrors in a 35-line `sh -c` SSH forward script, polls session files on a 1 s timer, and shells out to slow `adb exec-out screencap -p` (`400 to 900 ms`) and `adb shell am/input` (`200+ ms`) even when a live session is open.
4. **Slow agent primitives:** Coding agents using `cradle` need fast screenshots, UI accessibility hierarchy dumps, and input injection without `uiautomator dump` (`800 to 1,500 ms`) or cold `adb shell` spawns.
5. **Compatibility baggage:** Upstream `scrcpy-server` discovery/fallback, `send_dummy_byte`, `keep_jar=false` self-unlink, and 120+ legacy `scrcpy` flag aliases add maintenance drag with no benefit to Hydraulics + Cradle users.

## Hard Invariants (Carry Forward From v1)

- **Licence:** Apache-2.0 clean-room boundary across `hydraulics`, `cradle`, and `homebrew-tap`: `hydraulics` links/vendors zero GPL libraries (`ldd` on Linux resolves only `libm`, `libwayland-client`, `libxkbcommon`, `libpipewire-0.3`, `libc`, `libffi`). At runtime it dynamically loads (`dlopen`) the host's FFmpeg libraries (`libavcodec`, `libavformat`, `libavutil`) via standard public LGPL APIs; default distro/Homebrew FFmpeg builds often include `--enable-gpl`, so strict LGPL-only deployments should supply an LGPL-only FFmpeg build via `LD_LIBRARY_PATH` (Linux) or `DYLD_LIBRARY_PATH` (macOS) and check `ffmpeg_license` via `hydraulics doctor --json`.
- **Purity & hygiene:** Keep `pkg/proto`, `pkg/core` (in `hydraulics`), and `pkg/core` (`cradle_core` in `cradle`) 100% pure (`needs {}`). Maintain `0` `blood lint` findings and `-Wall -Wextra -Werror` across C shims on Linux and macOS arm64.
- **Security:** Authenticate the resident Android `localabstract` daemon with BOTH kernel peer-credential checks (`SO_PEERCRED` requiring UID `2000` `shell` or `0` `root`) AND a per-boot 128-bit random token stored in a `0600` UID-2000 state file. Never accept unauthenticated local app connections. Never commit device serials, private LAN/Tailscale IPs, or home-directory paths.
- **Safety on physical phones:** Always pass `--no-control` when benchmarking against the physical USB phone on `ssh mac`. Enforce `cradle` owner-guard checks across every new agent RPC (`tap`, `swipe`, `type`, `key`, `open`, `launch`).
- **Shift-left gates:** Extend `scripts/check-contracts.py`, pure C11 ASan/UBSan unit tests, production-linked JVM `ShimLogic` tests, `std.sim.NetEnv` deterministic fault/jitter tests, and `verify.breaks(...)` mutation checks alongside every wave.
- **Multi-agent discipline:** Coordinator (Gemini Neon XHigh) + parallel Helium implementation/experiment workers + independent cross-provider **Astra (`gpt-6.3-astra`) reviews** (`high` after every wave, `xhigh` for the final audit) with strict Neon triage (verify every finding against code or a reproducer before editing; fix all real defects; log concise 1-line rationales for dismissed pure style nits).

---

## Wave 0: Close All Remaining v1 Edge Cases & Freeze v1 Baseline

### Outcomes
1. **Native crash-resilient `display_ime_policy` restoration:**
   - Extend the native Android cleanup watchdog (`hyd_android_sys.c` + `Server.java`) to restore `display_ime_policy` on abnormal termination (via `wm set-display-ime-policy` / Binder fallback without spawning an extra JVM in the common case).
   - Remove the `display_ime_policy` exclusion from `options_supported_by_native_server` so `hydraulics-server.jar` covers 100% of options.
2. **IPC partial-read idle reset with bounded ceiling:**
   - Reset the 500 ms idle deadline on forward read progress in `apps/hydraulics/ipc.blood` while enforcing a strict 2 s total deadline from accept so slowloris clients still get evicted.
   - Add deterministic unit tests for both valid multi-chunk commands and slowloris eviction.
3. **`--direct-usb` interface contention ergonomics:**
   - Surface clear `adbd` interface-ownership diagnostics in `hydraulics --direct-usb` and `cradle doctor --json`, plus explicit fallback telemetry when `adbd` holds the bulk USB interface.
4. **Workspace routing hygiene:**
   - Land the pending `cradle` and `hydraulics` routing rows in `fairly-certain-internal/WORKSPACE_AGENTS.md` and confirm `check-workspace-agent-readiness.py` passes.
5. **Freeze v1 reference ledger:**
   - Record clean baseline comparison markers (`v1_final`) in `harness/benchmarks/` for Linux standalone, macOS standalone, Linux `cradle`, macOS `cradle`, and current `cradle shot` / `cradle open` / `uiautomator` latency so v2 gains are measured honestly against both `scrcpy v5.2` and `hydraulics v1`.

### Gate
- `make check` green on Linux and `ssh mac`, Astra review + Neon triage, atomic commits, green GitHub Actions CI.

---

## Wave 1: Resident Android Device Daemon & Hydraulics Wire Protocol v1 (`HYD1`)

### Outcomes
1. **Hydraulics Wire Protocol v1 (`pkg/proto`):**
   - Define a single versioned, multiplexed binary framing protocol (`HYD1`):
     - Fixed 8-byte frame header: `[type: u8, flags: u8, stream_id: u16, payload_len: u32]` (big-endian, zero-alloc codec, `@budget(max_heap_allocs: 0)` on hot paths).
     - **1-RTT handshake:** `ClientHello` (protocol version, auth token, client capabilities, requested streams, TLV stream config) -> `ServerHello` (status, server version, device model/ABI/SDK, display geometry, codec extradata, capabilities). Zero dummy byte, zero 3-socket accept-order races.
     - **Structured wire errors:** Typed `ErrorFrame` with numeric code + UTF-8 message so client failure handling never scrapes `adb shell` stderr.
     - **Per-frame telemetry timestamps:** Embed device `capture_us` / `encode_done_us` in video/audio frame headers for true glass-to-glass breakdown.
     - **Dynamic stream control:** Client-to-server `SetBitrate`, `SetMaxFps`, `RequestKeyframe`, `PauseStream`, `ResumeStream`, and `SwitchDisplay`.
     - **TLV binary config:** Replace the 47-int / 11-str positional JNI array with a versioned binary TLV packet decoded identically in Blood and Java (`check-contracts.py` validates every tag constant).
2. **Authenticated Resident Android Device Daemon (`hydraulics-daemon`):**
   - Run one persistent `app_process` listening on `localabstract:hydraulicsd` with mandatory `SO_PEERCRED` (`uid == 2000 || uid == 0`) AND per-launch 128-bit token authentication (`0600` state file in `/data/local/tmp/hydraulicsd.state` recording PID, JAR SHA-256, protocol version, and token).
   - **Zero idle overhead:** No wake lock, no encoder/virtual-display held, and `0%` CPU when zero sessions are active. Auto-exits cleanly after configurable idle timeout (default 5 minutes).
   - **Hot upgrade & self-heal:** Client checks running daemon JAR SHA-256 and protocol version in one bounded handshake; automatically restarts the daemon if stale, crashed, or incompatible.
   - **Multi-client multiplexing:** Supports concurrent mirror + RPC clients cleanly (e.g. a live mirror window while `cradle shot` or `cradle ui` runs simultaneously without restarting the stream).
3. **Adaptive bitrate/FPS & pause-on-minimise:**
   - Detect minimised/occluded Wayland (`xdg_toplevel` suspended/unmapped) and SDL3 (`SDL_EVENT_WINDOW_MINIMIZED`/`OCCLUDED`) windows -> send `PauseStream` (`0%` device GPU/encode/network), and `ResumeStream` + `RequestKeyframe` on restore.
   - Closed-loop congestion controller (`pkg/core/abr.blood`) adjusting device bitrate and FPS smoothly over Wi-Fi and SSH based on observed RTT and decode queue depth, verified under `std.sim.NetEnv` packet-loss/jitter simulations.

### Targets & Gate
- Warm mirror `first_texture_ms`: **`<= 120 ms` on Linux** (vs `400 ms` v1 / `801 ms` `scrcpy v5.2`) and **`<= 220 ms` on macOS** (vs `701 ms` v1 / `767 ms` `scrcpy v5.2`).
- `verify.breaks` mutation tests + `std.sim.NetEnv` fault/jitter tests + ASan/UBSan + JVM tests + Astra review + Neon triage + green CI.

---

## Wave 2: Rich Cradle <-> Hydraulics Control Plane & Native `--peer` SSH

### Outcomes
1. **Native `--peer <ssh-host>` transport inside `hydraulics`:**
   - Manage SSH ControlMaster socket forwarding directly inside `hydraulics` (`pkg/adb/ssh_peer.blood`) with structured cancellation, clean `ssh -O cancel` teardown on `SIGINT`/`SIGTERM`, and zero shell-script quoting hazards.
   - Delete the 35-line `sh -c` SSH tunnel wrapper from `cradle/pkg/providers/providers.blood`.
2. **JSON-lines Session IPC v2 (`pkg/client/ipc_v2.blood` + `cradle_core/hydraulics_ipc.blood`):**
   - Upgrade the local per-session Unix domain socket to bounded, line-delimited JSON commands (retaining peer isolation, `0600` permissions, and partial-read-aware idle + total timeouts):
     - `focus`, `ping`, `quit`
     - `stats` (live FPS, resolution, codec, bitrate, encode/wire/decode/present p50/p95 us, dropped frames, battery %, foreground app)
     - `snapshot` (encode latest decoded frame on host to PNG/JPEG in **`< 10 ms`** on both Vulkan/Wayland and SDL3/Metal — zero ADB round-trips!)
     - `open_url`, `input`, `rotate`, `set_bitrate`, `toggle_audio`, `record_start`, `record_stop`
     - `subscribe` (push event stream for session lifecycle and 1 Hz stats updates)
3. **Push-driven `cradle-gui` & instant `cradle` session actions:**
   - Replace `cradle-gui`'s 1 s filesystem/subprocess badge polling with event-driven IPC subscription (with graceful reconnect fallback), showing live FPS/codec/latency badges on mirrored device cards.
   - Route `cradle shot`, `cradle open`, and `cradle debug` through the active `hydraulics` session IPC first (`< 15 ms` snapshots, `< 20 ms` deep links), falling back to the resident daemon (Wave 3) and then `adb`.

### Targets & Gate
- Live mirrored `cradle shot`: **`< 15 ms`** (vs `400 to 900 ms` `adb screencap`).
- Live mirrored `cradle open`: **`< 20 ms`** (vs `~250 ms` `adb shell am start`).
- Zero shell-wrapper SSH forwarding in `cradle`.
- Full test suite on Linux and `ssh mac`, Astra review + Neon triage, green CI.

---

## Wave 3: Agent-First Fast Android RPCs via Resident Daemon

### Outcomes
1. **In-process Android Binder RPCs inside `hydraulics-daemon`:**
   - **`snapshot` (headless warm capture):** Capture a single hardware-backed frame via `SurfaceControl`/virtual display or active stream and return PNG/JPEG directly over `HYD1` in **`< 60 ms`** even when no mirror window is open.
   - **`ui_tree` (fast accessibility hierarchy):** Dump visible UI hierarchy (`AccessibilityNodeInfo` / `UiAutomation` bridge) as compact structured JSON (bounds, class, text, content-desc, resource-id, clickable/scrollable/enabled/focused/selected flags, display dimensions) in **`< 60 ms`** (vs `800 to 1,500 ms` for `adb shell uiautomator dump`).
   - **`input` (direct Binder injection):** `tap x y`, `swipe x1 y1 x2 y2 ms`, `text "..."`, `key <name|code>` injected directly through `InputManager` in **`< 10 ms`**.
   - **`open_url` / `launch_app` / `device_info`:** Direct `ActivityManager` / `BatteryManager` / `PackageManager` queries without spawning `am` / `dumpsys` subprocesses.
2. **`hydraulics` & `cradle` agent CLI commands:**
   - Expose `hydraulics shot`, `hydraulics ui`, `hydraulics input`, `hydraulics daemon {status,start,stop}` (with `--json`).
   - Wire `cradle shot`, `cradle ui`, `cradle tap`, `cradle swipe`, `cradle type`, `cradle key`, `cradle open`, and `cradle launch` to use active session IPC -> warm `hydraulics-daemon` -> `adb` fallback, preserving `cradle`'s owner-guard and `--force` / `--dry-run` safety rules on every mutating RPC.

### Targets & Gate
- Headless warm `cradle shot`: **`<= 60 ms`** (`7x to 15x` faster than `adb screencap`).
- `cradle ui` accessibility tree dump: **`<= 60 ms`** (`15x to 25x` faster than `uiautomator dump`).
- `cradle tap` / `cradle type`: **`<= 10 ms`** (`15x+` faster than `adb shell input`).
- Verified live on Linux emulator AND read-only queries (`shot`, `ui`, `device_info`) on `ssh mac` physical USB phone (`--no-control`). Astra review + Neon triage + green CI.

---

## Wave 4: Drop Legacy `scrcpy` Baggage & Clean Hydraulics v2 CLI / Packaging

### Outcomes
1. **Remove all `scrcpy` drop-in baggage:**
   - Delete upstream `scrcpy-server` discovery/fallback paths, `send_dummy_byte`, `keep_jar=false` self-unlink, `upstream/prebuilt` runtime paths, and legacy `scrcpy`-only CLI aliases/compat glue.
   - Keep `upstream/scrcpy` strictly as an optional gitignored benchmark reference for `harness/benchmarks/`.
2. **Clean Hydraulics v2 CLI:**
   - Subcommands: `hydraulics mirror` (default when target flags given or explicit), `hydraulics daemon`, `hydraulics shot`, `hydraulics ui`, `hydraulics input`, `hydraulics sessions`, `hydraulics focus`, `hydraulics doctor`, `hydraulics version`.
   - Clean, consistent flags (`-s/--serial`, `--peer`, `--max-size`, `--max-fps`, `--bitrate`, `--codec`, `--no-audio`, `--no-control`, `--new-display`, `--camera`, `--record`, `--direct-usb`, `--telemetry`, `--json`, `--window-title`, `--borderless`).
3. **Update suite packaging & docs:**
   - Update `cradle`, `homebrew-tap` formulas and tests, `.github/workflows/release.yml`, `README.md`, `AGENTS.md`, and `harness/parity-matrix.tsv` (transitioned to a v2 capability + verification matrix).

### Gate
- Clean net code deletion in legacy CLI/fallback modules, `0` lint findings, `0` C warnings, `check-contracts.py` green, Astra review + Neon triage, green CI across `hydraulics`, `cradle`, and `homebrew-tap`.

---

## Wave 5: Repeated Loop B Performance Hill-Climbing Marathon & Final `xhigh` Audit

### Outcomes
1. **At least 3 full Loop B hill-climbing rounds** across Linux (local emulator + SSH peer) and macOS Apple Silicon (physical USB phone `--no-control`), logging every candidate and paired comparison (`scrcpy v5.2` vs `hydraulics v1` vs `hydraulics v2 R1/R2/R3`) in `harness/benchmarks/`:
   - **Focus area 1:** macOS steady-state CPU parity or beat vs Homebrew `scrcpy v5.2` (closing the `+10 to 12%` macOS CPU gap observed in v1 by profiling SDL3 event polling, VideoToolbox texture lifecycle, and thread wakeups).
   - **Focus area 2:** Warm mirror startup (`< 100 ms` Linux / `< 180 ms` macOS) and cold daemon bootstrap (`< 300 ms` Linux / `< 500 ms` macOS).
   - **Focus area 3:** Zero-copy snapshot encode latency (`< 10 ms` mirrored, `< 50 ms` headless), `ui_tree` serialization (`< 50 ms`), and adaptive bitrate/FPS recovery under simulated SSH/Wi-Fi jitter.
2. **Final cross-provider Astra `xhigh` audit:**
   - Full architectural, security (daemon auth, peer isolation, IPC timeouts, owner guards), concurrency, memory/FD safety, and benchmark provenance audit across all changed repos.
   - Fix every real finding and obtain Astra **APPROVE**.
3. **Matching installs & green CI:**
   - Install matching `--opt 3 --lto thin` `hydraulics`, `hydraulics-server.jar`, `cradle`, and `cradle-gui` on both Linux and `ssh mac`.
   - Confirm `cradle doctor --json` healthy and GitHub Actions CI green across `hydraulics`, `cradle`, and `homebrew-tap`.

---

## What's Next
Launch the v2 `/goal` prompt to execute Waves 0 through 5 with Neon orchestration, parallel Helium workers, and independent `gpt-6.3-astra` reviews after every major wave.
