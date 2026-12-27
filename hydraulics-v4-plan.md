# Hydraulics v4 Plan — Zero-GPL Native Media, Blood 0.0.25 PGO Ratchets, Sub-55 ms Mirroring & Push-Native Agent Multiplexing

## Where Hydraulics Stands on Blood 0.0.25 (`7b3ddef`)

Hydraulics v3 (`dc1b010`) + the Blood `0.0.25` upgrade (`7b3ddef`) delivered a resident authenticated Android daemon (`hydraulicsd`), the `HYD1` wire protocol (`105` synced 3-way constants), the concurrent `hydraulics-mux` host multiplexer, on-device semantic actions / event-driven waits / atomic batches, a zero-allocation steady-state flight recorder (`0.29 ms` MP4 dump), and matching Linux + Apple Silicon Mac installs (`351/351` Blood tests, `1035` JVM checks, 3 C11 ASan/UBSan suites, `0` lint findings, green Linux + macOS CI).

Moving to Blood `0.0.25` (ThinLTO cold trap-section fix `#8352`, stricter ownership, `std.text.into_bytes`, `std.JsonSchema`, `linux-arm64` toolchain support) immediately improved existing `-O3` microbenchmarks:

| Microbenchmark (`blood bench`) | Blood `0.0.23` (`history.tsv`) | Blood `0.0.25` (`7b3ddef`) | Delta |
|---|---:|---:|---:|
| `bench_utf8_trunc` | `3.13 ns/iter` | **`2.01 ns/iter`** | **`-35.8%`** |
| `bench_packet_header_roundtrip` | `3.86 ns/iter` | **`3.21 ns/iter`** | **`-16.8%`** |
| `bench_audiobuf` | `15.77 ns/iter` | **`14.75 ns/iter`** | **`-6.5%`** |
| `bench_control_msg` | `48.92 ns/iter` | **`46.40 ns/iter`** | **`-5.2%`** |
| `bench_device_msg` | `18.27 ns/iter` | **`17.65 ns/iter`** | **`-3.4%`** |
| `bench_orientation` | `1.20 ns/iter` | `1.25 ns/iter` | `+4.2%` |
| `bench_adb_parse` | `587.3 ns/iter` | `648.2 ns/iter` | `+10.4%` (investigate in Phase 1) |

Live measurements on Blood `0.0.25` and Wave 3 (`harness/benchmarks/v3-history.tsv`) expose the next real performance, licence, and capability bottlenecks:

1. **Runtime GPL FFmpeg dependency (`libavcodec` / `libavformat`):** Both Linux (`GPL v2+`) and macOS Homebrew (`GPL v3+`) still `dlopen` host FFmpeg for software decode fallback, macOS VideoToolbox wrapping, and MP4/MKV muxing (`--record` and `dump_ring`).
2. **macOS mirroring overhead (`VideoToolbox` via FFmpeg + `SDL3`):** Warm physical USB 2.0 mirroring takes `247-325 ms` `first_texture_ms`, `~99-104 MiB` RSS, and `432-520 ms` 3s CPU (vs Linux native Vulkan Video + Wayland at `81.61 ms` `first_texture_ms` and `72.83 ms` 3s CPU).
3. **Remaining Linux warm mirror startup (`81.61 ms`) & 3s CPU (`72.83 ms` vs v1 `50.00 ms`):** `53.64 ms` is spent before `device_ready_ms` (ADB `localabstract` + `HYD1` setup + fresh Android `MediaCodec` + `VirtualDisplay` startup), and audio-enabled mirroring (`PipeWire` / `CoreAudio`) has not yet been benchmarked or hill-climbed.
4. **Physical USB 2.0 `shot` latency (`132 ms` JPEG / `173 ms` WebP) and cold `ui` cliff (`880.1 ms`):** `SurfaceControl.captureDisplay` performs a synchronous GPU-to-CPU readback + single-threaded `Bitmap.compress` on every shot, and `AgentRpcBridge.java` lazily connects `UiAutomation` on the first `ui` RPC (measured at `880.1 ms` cold vs `37.04 ms` warm on physical Android 14 USB).
5. **Single-viewer mirroring & pull-only agent visibility:** Windowed mirroring and headless agent calls open separate Android streams, `--direct-usb` bypasses `hydraulics-mux`, and agents must still call `app-state` or `logcat` on demand instead of receiving push events.
6. **Sparse `blood bench` / PGO coverage:** Only 7 Phase 1-2 microbenchmarks exist, and release binaries use `--opt 3 --lto thin` without Profile-Guided Optimisation (`--pgo`) or `blood profile` regression gates.

---

## Hard Invariants (Carry Forward From v3)

- **Clean-room Apache-2.0 licence:** Never link or vendor GPL libraries. Primary goal of v4 is eliminating even optional runtime `dlopen` of GPL `libavcodec`/`libavformat` on macOS mirroring, Linux Vulkan Video, and MP4 recording/ring dumps.
- **Purity & contract hygiene:** Keep `pkg/proto` and `pkg/core` `caps: []` pure Blood. Keep `0` `blood lint` findings, `-Wall -Wextra -Werror` C shims, C11 ASan/UBSan tests, JVM `ShimUnitTests` (`-Xlint:all -Werror`), and `scripts/check-contracts.py` passing on Linux and macOS arm64.
- **Security & fail-closed mutation discipline:** Preserve `SO_PEERCRED` + 128-bit per-boot token auth, `0600` private Unix sockets with `O_NOFOLLOW` + `fstat` EUID verification, unique top-level JSON key validation, bounded idle/total deadlines, and fail-closed `dispatched: true|false` reporting on every RPC.
- **Physical USB phone safety:** Always pass `--no-control` on mirroring benchmarks and restrict physical phone checks to read-only RPCs (`device-info`, `ui`, `shot`, `wait-idle`, `logcat`, `app-state`).
- **Benchmark provenance & privacy:** Never commit personal device serials, private LAN/Tailscale IPs, or home-directory paths. Record all committed-HEAD rows in `harness/benchmarks/v4-history.tsv`.

---

## Phase 1: Blood 0.0.25 Zero-Copy Ratchets, Expanded `blood bench` & `--pgo` Pipeline

### Scope
1. **Hot-path zero-copy `std.text.into_bytes` & borrow audit:**
   - Replace unnecessary `std.bytes.of_str(...)` string-copy sites on hot JSON/IPC/wire/mux paths with zero-copy `std.text.into_bytes(move s)` introduced in Blood `0.0.24`/`0.0.25`.
   - Profile the `+10.4%` regression in `hydraulics.adb.bench_adb_parse` (`587.3 ns` -> `648.2 ns`) with `blood profile --fn adb --asm --alloc` and reclaim it below `500 ns/iter`.
2. **Full v2/v3/v4 `blood bench` coverage + CI regression gate:**
   - Add deterministic pure `pub fn bench_*` benchmarks for:
     - `HYD1` frame encode/decode and TLV parsing (`pkg/proto`)
     - `ui_tree.blood` compact + structural diff on a realistic 200-node Android Settings fixture (`pkg/core`)
     - `som.blood` Set-of-Mark label placement (`pkg/core`)
     - `ring_recorder.blood` steady-state GOP push + eviction (`@budget(max_heap_allocs: 0)`) (`pkg/core`)
     - `flow.blood` JSON flow parse + validation (`pkg/core`)
3. **Profile-Guided Optimisation (`--pgo`) & native local installs:**
   - Add reproducible `make pgo-build` target (compile `--pgo generate`, exercise representative `HYD1` / `mux` / `ui` / `ring` / loopback mirror workload, merge `.profdata`, build `--release --opt 3 --lto thin --pgo use=...`).
   - Measure `BLOOD_CPU=native` vs portable `x86-64-v3` / `apple-m1` delta; keep portable defaults for release tarballs and optional `LOCAL_CPU=native` for `make install`.
   - Add `linux-arm64` build verification in CI/release tooling using Blood `0.0.25`'s official `linux-arm64` archive.

### Testable Outcomes
- `bench_adb_parse` improves below `500 ns/iter`, and all new v2/v3/v4 `blood bench` targets run under `blood bench --compare` with `0` steady-state heap allocations on hot paths.
- Measured `--pgo` vs non-PGO delta recorded in `harness/benchmarks/v4-history.tsv` (keep `--pgo` in default local installs only if it wins by `>= 3%` on real workloads without regressing startup/RSS).

---

## Phase 2: Pure Blood MP4/fMP4 Muxer & Zero-FFmpeg macOS `VideoToolbox` + `Metal`/`IOSurface` Backend

### Scope
1. **Pure Blood ISO BMFF / Fragmented MP4 Muxer (`pkg/core/mp4_mux.blood`):**
   - Implement a `caps: []` pure Blood ISO BMFF muxer supporting H.264 (`avcC`), H.265 (`hvcC`), VP9 (`vpcC`), AV1 (`av1C`), and AAC/Opus audio tracks.
   - Replace `libavformat` `dlopen` in `dump_ring` and `--record *.mp4` with `pkg/core/mp4_mux.blood`, verified against `ffprobe` / `ffmpeg -v error -i ... -f null -` across codec resets (`128x128 -> 256x256` H.264/H.265 and VP8/VP9/AV1) with `@budget(max_heap_allocs: 0)` during packet ingestion.
   - Preserve `dump_ring` latency **`<= 1.0 ms`**.
2. **Native macOS `VideoToolbox` + `CoreMedia` + `Cocoa`/`CAMetalLayer` Backend (`pkg/media_native/c/hydraulics_macos_metal.m`):**
   - Replace the `SDL3` + FFmpeg `libavcodec` path as the primary macOS mirroring backend:
     - Parse H.264/H.265 Annex-B SPS/PPS/VPS -> `CMVideoFormatDescriptionCreateFromH264ParameterSets` / `HEVCParameterSets` -> `VTDecompressionSessionCreate` (`kCVPixelBufferPixelFormatTypeKey = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange`, `IOSurface`-backed).
     - Bind decoded `CVPixelBuffer` planes directly via `CVMetalTextureCacheCreateTextureFromImage` (zero CPU copy!) into a tiny MSL YCbCr->RGB fragment shader on `CAMetalLayer` (`displaySyncEnabled = NO` for decoupled low-latency presentation, plus clean Retina resize, drag/drop, keyboard/mouse/scroll/clipboard, and single-instance focus IPC).
     - Keep SDL3 as an explicit fallback (`--backend=sdl3`) only for unsupported codecs or headless software fallback.
   - Expose actual runtime backend and loaded codec libraries transparently in `hydraulics doctor --json` (confirming `ffmpeg_loaded: false` on primary macOS mirroring and MP4 recording).

### Testable Outcomes
- `dump_ring` and `--record *.mp4` produce `ffprobe`-clean playable MP4s on Linux and macOS with **zero `libavformat` `dlopen`**.
- macOS Apple Silicon physical Android 14 USB 2.0 warm mirror (`--no-control --no-audio`):
  - `first_texture_ms`: **`<= 120 ms`** (down from `247-325 ms`, `>= 2x` faster)
  - Startup + 3s `cpu_ms`: **`-35%` to `-50%`** vs `VideoToolbox+SDL3`
  - `peak_rss_mib`: **`<= 60 MiB`** (down from `~100 MiB`)
  - Zero GPL runtime libraries loaded (`ffmpeg_loaded: false`), `0` dropped frames, `0` steady-state heap allocations.

---

## Phase 3: Linux Sub-55 ms Mirror Startup, Sub-50 ms 3s CPU, Direct Vulkan Video & Audio-On Hill-Climb

### Scope
1. **Direct Vulkan Video Bitstream Parsing on Linux (Drop `libavcodec` on Primary H.264/H.265 Path):**
   - Feed H.264/H.265 NAL/SPS/PPS/slice headers directly to `VK_KHR_video_decode_h264` / `VK_KHR_video_decode_h265` without `dlopen(libavcodec)` when hardware Vulkan Video is available (retaining FFmpeg only as explicit software/AV1 fallback when hardware decode is absent).
   - Eliminates `libavcodec` dynamic-load + symbol-resolution + codec-table init CPU on Linux mirror startup.
2. **Android Warm Encoder & Fast Keyframe Attach inside `hydraulicsd`:**
   - Profile every millisecond inside the current `53.64 ms` `device_ready_ms` + `27.97 ms` first-frame gap on Linux (`Pixel_5_API_35`) and physical USB.
   - Cache encoder capability probing (`MediaCodecList` scan) once per daemon boot instead of re-probing per mirror session.
   - Add opt-in idle-warmed surface/encoder reuse (`--warm-encoder`, bounded idle TTL e.g. `15 s`, automatically torn down on idle/screen-off/resolution change so zero battery is burned when idle) + immediate `PARAMETER_KEY_REQUEST_SYNC_FRAME` on attach.
3. **Linux Startup+3s CPU Reclaim (`72.83 ms` -> `<= 50 ms`):**
   - Profile `hydraulics` mirror with `perf` / `blood profile --lines` across Wayland/Vulkan init, poll wake cadence, and frame-pacing timers (`AdaptiveJitter`), eliminating unnecessary wakeups and per-frame syscalls.
4. **Audio-Enabled Mirroring Benchmarks & Tuning (Linux PipeWire + macOS CoreAudio):**
   - Add committed audio-on benchmark rows (`--audio-codec=opus`, `--audio-codec=raw`, `--audio-codec=flac` via `pkg/flac`) measuring `first_texture_ms`, audio startup latency, 3s CPU, underruns, and RSS on both Linux and macOS.
   - Replace FFmpeg AAC/FLAC decode on the audio path with pure Blood `pkg/flac` + Apache-2.0/BSD `libopus` / CoreAudio `AudioConverter` where available.

### Testable Outcomes
- Linux `Pixel_5_API_35` warm Vulkan Video + Wayland mirror (`--no-audio`):
  - `first_texture_ms`: **`<= 55 ms`** (down from `81.61 ms`, `> 14x` faster than `scrcpy v5.2` `801.46 ms`)
  - Startup + 3s `cpu_ms`: **`<= 50 ms`** (matching or beating v1 `50.00 ms` while presenting full frames after fast startup)
  - `ffmpeg_loaded: false` on primary H.264/H.265 Vulkan Video GPUs.
- Committed audio-on mirror rows added to `harness/benchmarks/v4-history.tsv` with `0` audio underruns and `0` steady-state allocations.

---

## Phase 4: Physical USB `< 45 ms` Snapshots, Zero-Cliff `UiAutomation`, Stream Fan-Out & Live Push Events

### Scope
1. **Eliminate the `880 ms` Cold `UiAutomation` Cliff (`AgentRpcBridge.java`):**
   - Connect `UiAutomation` asynchronously on a low-priority background thread immediately after `hydraulicsd` finishes binding `localabstract:hydraulicsd` (bounded retry, clean teardown on shutdown, never blocking daemon readiness or mirror sessions).
   - Cuts first `ui` / `wait` / `act` RPC after daemon boot on physical Android 14 USB from **`880.1 ms`** down to warm **`~35-40 ms`**.
2. **Fast Physical USB 2.0 Screenshots (`132 ms` JPEG / `173 ms` WebP -> `<= 45 ms`):**
   - Profile the exact split on physical Android 14 USB 2.0 between `SurfaceControl.captureDisplay` GPU->CPU readback, Java `Bitmap.compress`, and USB wire transfer.
   - Add an on-demand low-overhead `ImageReader` / `HardwareBuffer` + GLES PBO async readback capture pool (auto-released after short idle TTL) and benchmark native Android SIMD/libjpeg-turbo vs `Bitmap.compress` + Blood `pkg/image` `encode_420` on host when raw downscaled frames are cheaper.
   - When an active mirror stream is already running for that device, serve `shot` directly from the decoded host/mux framebuffer (`~7-17 ms`) transparently even via `hydraulics-mux`.
3. **Single-Stream Fan-Out & `--direct-usb` Pooling in `hydraulics-mux`:**
   - Extend `hydraulics-mux` so one live Android video/event session can feed: (a) a desktop mirror window, (b) the zero-alloc flight recorder ring buffer, and (c) instant `< 10 ms` host-side snapshots / Set-of-Mark annotations for concurrent agent clients.
   - Add `--direct-usb` connection pooling inside `hydraulics-mux` so direct-USB devices benefit from warm `HYD1` reuse across short-lived CLI/MCP calls.
4. **Live Android Push Event Stream (`HYD1_STREAM_EVENTS`, opcode `21`):**
   - Stream compact JSON events from `hydraulicsd` over `HYD1` (activity/window transitions, toast text, accessibility focus changes, crash/ANR alerts from logcat crash buffer, display rotation/wake state) into `hydraulics-mux` subscribers.
   - Gives `cradle mcp` and `cradle-gui` instant push updates with zero polling.

### Testable Outcomes
- Physical Android 14 USB 2.0 cold `ui --compact` after daemon boot: **`<= 50 ms`** once background pre-warm completes (down from `880.1 ms`, `> 17x` faster).
  - *Observed (`v4_p4_fix`, post-M2 `treeReady` separation):* `1.0 s` post-boot `49.42 ms` (`-94.4%` vs `880.10 ms`, target met); `0 ms` immediate post-boot joining in-flight pre-warm `251.45 ms` (`-71.4%`, separately tracked because `UiAutomation` connect + initial tree read takes ~250 ms); warm `19.61 ms` (`-47.1%` vs `37.04 ms`).
- Physical Android 14 USB 2.0 headless `shot --max-size 1024 --format jpeg`: **`<= 45 ms`** (down from `132.28 ms`, `~3x` faster); mirrored/mux-shared SoM shot **`<= 15 ms`**.
  - *Observed (`v4_p4_fix`, apples-to-apples comparable):* `1024px` JPEG `22.67 ms` (`-82.9%` vs v3 `132.28 ms`, target met), `1024px` PNG `36.31 ms` (no v3 1024px PNG row), `1024px` WebP `69.29 ms` (`-60.0%` vs v3 `173.19 ms`); full-resolution `1080x2400` PNG `50.70 ms` (`-70.5%` vs v3 `171.68 ms`), full-resolution `1080x2400` JPEG `47.15 ms`; mirrored `1024px` JPEG fan-out `5.86 ms` RPC / `10.25 ms` CLI (`target met`). Mirrored SoM `1024px` JPEG remains **`29.31 ms` CLI wall / `20.5 ms` inner** (`<= 15 ms` target **unmet**, tracked honestly in `v4-history.tsv`).
- `HYD1_STREAM_EVENTS` synced across Blood/C/Java in `scripts/check-contracts.py`, delivering activity change and crash alerts within **`<= 20 ms`** with bounded backpressure and clean disconnect teardown.
  - *Observed (`v4_p4_fix`):* live `Pixel_5_API_35` end-to-end Android-emit to host-mux `device_event` receipt `4.50 ms` p50 for `activity` transitions (`Settings <-> Launcher`, `n=5`, full trigger-to-recv `270.33 ms`), `4.50 ms` p50 for `display` rotation transitions (`n=5`, full trigger-to-recv `64.19 ms`), and `10.11 ms` p50 for `crash` alerts (`am crash com.android.settings`, `1w+5r`, full trigger-to-recv `166.60 ms`, `sub_ack=6.64 ms`), plus live `logcat -b crash` union-shrink teardown (`1 -> 0`) on last crash subscriber disconnect; read-only USB subscribe ACK `16.40 ms` (`sub2` fan-out `0.75 ms`).
- Final cross-provider **Astra (`gpt-6.3-astra`) `xhigh`** audit -> **`APPROVE`**, matching Linux + Apple Silicon Mac installs, committed-HEAD benchmarks in `harness/benchmarks/v4-history.tsv`, and green CI on Linux + macOS.

---

## What's Next

1. Commit `hydraulics-v4-plan.md` on `hydraulics` `main`.
2. Execute **Phase 1** (Blood `0.0.25` `std.text.into_bytes` + `bench_adb_parse` fix + expanded `blood bench` + `--pgo` experiment) and record the clean `0.0.23` vs `0.0.25` vs `0.0.25+PGO` delta in `harness/benchmarks/v4-history.tsv`.
3. Execute **Phase 2** (pure Blood MP4 muxer + native macOS `VideoToolbox`/`Metal` zero-copy backend) and benchmark directly against the connected physical Android 14 USB phone on Apple Silicon Mac.
4. Proceed through **Phase 3** (Linux direct Vulkan Video, sub-55 ms warm mirror, sub-50 ms CPU, audio-on benchmarks) and **Phase 4** (async `UiAutomation` pre-warm, `< 45 ms` USB snapshots, `hydraulics-mux` stream fan-out + `HYD1_STREAM_EVENTS`), with independent Astra reviews after each phase.
