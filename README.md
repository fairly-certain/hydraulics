<p align="center">
  <img src="docs/assets/icon.svg" alt="Hydraulics icon" width="84" height="84">
</p>

<h1 align="center">Hydraulics</h1>

<p align="center">
  <strong>Low-latency Android screen mirroring, resident daemon, and agent RPC runtime.</strong><br>
  Written in <a href="https://github.com/anomalyco/blood">Blood</a> · Part of the <a href="https://fairlycertain.dev">Fairly Certain</a> suite · Standalone or as the backend for <a href="https://github.com/fairly-certain/cradle">Cradle</a>.
</p>

<p align="center">
  <a href="https://github.com/fairly-certain/hydraulics/actions/workflows/ci.yml"><img src="https://github.com/fairly-certain/hydraulics/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-Apache--2.0-2B2E33.svg" alt="License: Apache-2.0"></a>
  <img src="https://img.shields.io/badge/platform-Linux%20%7C%20macOS-2B2E33.svg" alt="Platform: Linux | macOS">
  <img src="https://img.shields.io/badge/blood-0.0.28-2B2E33.svg" alt="Blood 0.0.28">
</p>

> [!NOTE]
> **Early alpha software.** Hydraulics is in active development under Apache-2.0 and is currently tailored to the author's own workflows while being made more general. Expect rough edges and breaking changes. Feedback and issues are welcome.

Hydraulics mirrors Android devices and executes fast, scriptable device operations over a single multiplexed binary protocol (`HYD1`) with zero `scrcpy-server` dependency. On Linux it decodes video through Vulkan Video and presents zero-copy directly on Wayland with PipeWire audio; on macOS and fallback Linux setups it runs through SDL3, VideoToolbox or VA-API, `libopus`, and `libusb`. A resident authenticated Android daemon (`hydraulicsd`) paired with a persistent host multiplexer (`hydraulics-mux`) keeps warm device links and SSH peer tunnels alive so screenshots, UI tree dumps, input events, and app launches finish in milliseconds.

## Highlights

- **Resident authenticated Android daemon (`HYD1`).** One resident process (`hydraulics-server.jar`, SHA-256 verified) listens on an authenticated Unix abstract socket (`SO_PEERCRED` plus a per-launch 128-bit token) and multiplexes video, audio, control, Binder RPC, and ABR feedback over `HYD1` frames. Pass `--no-daemon` for direct one-shot launches.
- **Persistent host multiplexer (`hydraulics-mux`).** `hydraulics serve` and `hydraulics mux start` pool warm `HYD1` connections and OpenSSH ControlMaster `--peer` forwards across CLI calls and [Cradle](https://github.com/fairly-certain/cradle) MCP sessions, cutting SSH peer `device-info` latency by 79% (`194.4 ms` -> `41.1 ms`) and local RPCs to `3.1–4.3 ms`.
- **Zero-copy Linux GPU pipeline and macOS native fallback.** Vulkan Video (`VK_KHR_video_decode_*` on a shared `VkDevice` with a GPU NV12-to-RGB shader) on Wayland (`xdg_shell`, `wp_viewporter`, fractional scaling, pointer constraints) with PipeWire audio, plus SDL3 + FFmpeg (`VideoToolbox` on macOS, `VA-API` or software decode on Linux) + `libopus` + `libusb` (direct USB ADB and OTG/AOA2 HID).
- **Fast agent and automation primitives.** JSON-first subcommands for screenshots (`png`, `jpeg`, `webp`, GPU `frameScale` resizing, and `--crop`), UI accessibility hierarchies, touch/text/key injection, URL opening, app launching, and device metadata, plus host `<10 ms` framebuffer snapshots over live mirror session IPC v2.
- **Adaptive streaming and remote peers.** Closed-loop adaptive bitrate control, pause-on-minimise, `AdaptiveJitter` playout buffering, and native `--peer <ssh-host>` OpenSSH ControlMaster forwarding without manual `adb` tunnel scripts.
- **Clean-room Apache-2.0 core.** Pure-Blood (`caps: []`) wire codecs and state machines shared between the desktop client and the hybrid `android-arm64` / `x86_64` native Android server (`libhydraulics_server.so`), with zero linked or vendored GPL libraries.

## Quick start

### Requirements

- [Blood](https://github.com/anomalyco/blood) `0.0.28` (`~/.blood/bin/blood`)
- `adb` (Android Platform Tools) on `PATH`
- **Android server build (`build/android/hydraulics-server.jar`):** JDK 17+ (`javac`), Android SDK (`platforms;android-35` and `build-tools;35.0.0`), Android NDK `29` (`29.0.14206865`), and `zip` (plus `unzip` or `python3` to verify the JAR marker). Not required if installing with a prebuilt `SERVER_JAR=/path/to/hydraulics-server.jar`.
- **Linux dev headers:** `libwayland-dev`, `libxkbcommon-dev`, `libpipewire-0.3-dev`, `libvulkan-dev`, `libavcodec-dev`, `libavformat-dev`, `libavutil-dev`, `libopus-dev`, `libusb-1.0-0-dev`, and SDL3 headers (for Debian/Ubuntu releases without `libsdl3-dev`, use `scripts/fetch-linux-headers.sh` on 25.04+ or stage `SDL3-3.4.2/include/SDL3` into `/usr/local/include/SDL3`).
- **macOS dependencies:** `brew install sdl3 ffmpeg opus libusb`

### Build and install

```sh
git clone https://github.com/fairly-certain/hydraulics.git
cd hydraulics
blood pkg fetch
make check                        # blood check --all-errors, blood lint, blood test
./scripts/build-android-server.sh # builds build/android/hydraulics-server.jar (optional before make install)
make install                      # builds the server JAR if needed and installs binary, JAR, and icons
```

On machines without the Android NDK, pass a prebuilt server JAR:

```sh
make install SERVER_JAR=/path/to/hydraulics-server.jar
```

Verify the installation:

```sh
hydraulics version
hydraulics doctor --json
```

Hydraulics locates `hydraulics-server.jar` automatically from `$HYDRAULICS_SERVER_JAR`, `$HYDRAULICS_SHARE_DIR`, executable-relative `share/hydraulics/` or `android/` paths, `~/.local/share/hydraulics/`, Homebrew `share/hydraulics/`, `/usr/local/share/hydraulics/`, `/usr/share/hydraulics/`, or `build/android/hydraulics-server.jar`. Pass `--server-jar=<path>` or set `HYDRAULICS_SERVER_JAR` to override.

## Usage

```sh
# Mirror the connected Android device (Vulkan Video + Wayland on Linux, SDL3 + VideoToolbox on macOS)
hydraulics mirror

# Mirror a phone attached to another machine over SSH ControlMaster
hydraulics mirror --peer mac

# Start the local host mux daemon to pool warm HYD1 connections and SSH peer tunnels
hydraulics mux start --json

# Fast agent & automation RPCs (auto-use hydraulics-mux when running; pass --no-mux to bypass)
hydraulics device-info --json
hydraulics ui --json
hydraulics shot --format webp --max-size 1024 --out screen.webp --json
hydraulics shot --format jpeg --crop 100,200,400,600 --max-size 300 --out region.jpg --json
hydraulics input tap 540 1200 --json
hydraulics open https://fairlycertain.dev --json
hydraulics launch com.android.settings --json
```

### CLI subcommands

| Command | Purpose |
| :--- | :--- |
| `hydraulics [mirror] [OPTIONS]` | Mirror an Android device (default when mirror flags are supplied) |
| `hydraulics serve [--socket PATH] [--idle-ttl-ms N] [--peer-ttl-ms N]` | Run the persistent host mux daemon in the foreground |
| `hydraulics mux <start\|stop\|status> [--socket PATH] [--json]` | Manage the local host mux daemon |
| `hydraulics sessions [--json]` | List live local and remote mirror sessions |
| `hydraulics focus <serial> [--peer HOST] [--json]` | Raise the window of a live session for `<serial>` |
| `hydraulics doctor [--server-jar PATH] [--mux-socket PATH] [--json]` | Check `hydraulics-server.jar` ABIs/SHA-256, ADB, host mux, direct USB, FFmpeg licence, and sessions directory |
| `hydraulics version` | Print version and protocol (`hydraulics 0.2.0 (HYD1 protocol v1)`) |
| `hydraulics daemon <status\|start\|stop> [--daemon-idle-ms N] [--json]` | Manage the resident on-device `HYD1` daemon |
| `hydraulics shot [--out PATH] [--format png\|jpeg\|webp] [--quality N] [--max-size N] [--crop X,Y,W,H] [--json]` | Capture a screenshot via host framebuffer IPC or GPU-scaled on-device Binder RPC |
| `hydraulics ui [--display-id N] [--max-depth N] [--max-nodes N] [--include-invisible] [--json]` | Dump the device UI accessibility tree |
| `hydraulics input <tap\|swipe\|text\|key> ... [--json]` | Inject tap, swipe, text, or key events |
| `hydraulics open <URL> [--display-id N] [--json]` | Open a URL on the device |
| `hydraulics launch <PACKAGE> [--force-stop] [--display-id N] [--json]` | Launch an Android app package |
| `hydraulics device-info [--json]` | Query device model, ABI, SDK, and display metadata |

Common mirror flags include `--bitrate=<rate>`, `--codec=h264|h265|av1|vp8|vp9`, `--borderless`, `--camera`, `--peer <ssh-host>`, `--direct-usb`, `--otg`, `--video-backend=auto|vulkan|sdl3`, `--audio-backend=auto|pipewire|sdl3|null`, `--record=<file>`, `--v4l2-sink=<path>`, `--no-abr`, `--no-daemon`, `--no-mux`, and `--telemetry`.

## Benchmarks

All figures below come from committed-HEAD benchmark runs recorded in [harness/benchmarks/history.tsv](harness/benchmarks/history.tsv), [harness/benchmarks/cradle-history.tsv](harness/benchmarks/cradle-history.tsv), [harness/benchmarks/macos-history.tsv](harness/benchmarks/macos-history.tsv), [harness/benchmarks/v2-history.tsv](harness/benchmarks/v2-history.tsv), and [harness/benchmarks/v3-history.tsv](harness/benchmarks/v3-history.tsv).

### Standalone mirroring vs `scrcpy`

| Platform & workload | Metric | `scrcpy v5.2` | `hydraulics` (warm daemon) | Delta |
| :--- | :--- | ---: | ---: | ---: |
| Linux `x86_64` (`Pixel_5_API_35`, `1080x2340`, Vulkan + Wayland, `--no-audio`) | Binary size | 34.58 MB | 1.74 MB | -95.0% |
| Linux `x86_64` (`Pixel_5_API_35`, `1080x2340`, Vulkan + Wayland, `--no-audio`) | First texture | 801.46 ms | 93.41 ms | -88.3% |
| Linux `x86_64` (`Pixel_5_API_35`, `1080x2340`, Vulkan + Wayland, `--no-audio`) | Startup + 3s CPU | 459.85 ms | 76.47 ms | -83.4% |
| Linux `x86_64` (`Pixel_5_API_35`, `1080x2340`, Vulkan + Wayland, `--no-audio`) | Peak RSS | 131.95 MiB | 94.29 MiB | -28.5% |
| macOS `arm64` (physical Android 14 USB, SDL3 + VideoToolbox, `--no-control`) | Device ready | 423.94 ms | 198.09 ms | -53.3% |
| macOS `arm64` (physical Android 14 USB, SDL3 + VideoToolbox, `--no-control`) | First texture | 815.20 ms | 325.47 ms | -60.1% |
| macOS `arm64` (physical Android 14 USB, SDL3 + VideoToolbox, `--no-control`) | Startup + 3s CPU | 413.64 ms | 345.01 ms | -16.6% |

Notes:
- Cold daemon bootstrap on Linux (`Pixel_5_API_35`, `1080x2340`) reaches first texture in `404.66 ms` (`-49.5%` vs `scrcpy v5.2`) and uses `74.83 ms` CPU (`-83.7%`).
- On Radeon 780M with shared `VkDevice` zero-copy `AVVkFrame`, host decode p50 is `190–202 us` and present p50 is `160–162 us` (`366–391 us` total vs `8,881 us` prior to zero-copy, `-95.6%`).
- Under `std.sim.NetEnv`, `AdaptiveJitter` reduced `HomeWifi` drops from `462` to `9` per 500 frames (`-98.1%`, mean playout `21.6 ms`) and `CongestedBurstRecovery` drops from `81` to `1` per 500 frames (`-98.8%`).

### Agent RPCs, snapshots, and host mux (`v2-history.tsv` & `v3-history.tsv`)

| Platform & workload | Operation | `adb` / direct baseline | `hydraulics` (`hydraulics-mux` / IPC) | Delta |
| :--- | :--- | ---: | ---: | ---: |
| Linux `x86_64` (`Pixel_5_API_35`) | `ui` accessibility tree dump (p50) | 1,951.61 ms (`adb uiautomator`) | 4.27 ms | -99.8% |
| Linux `x86_64` (`Pixel_5_API_35`) | `input tap` (p50) | 38.70 ms (`adb input tap`) | 3.07 ms | -92.1% |
| Linux `x86_64` (`Pixel_5_API_35`) | `device-info` (p50) | 4.61 ms (direct daemon) | 3.70 ms | -19.7% |
| Linux `x86_64` (`Pixel_5_API_35`) | `shot` 1024px JPEG via GPU `frameScale` (p50) | 639.84 ms (`adb screencap`) | 17.39 ms (5.3 KB) | -97.3% |
| Linux `x86_64` (`Pixel_5_API_35`) | `shot` 1024px WebP via GPU `frameScale` (p50) | 639.84 ms (`adb screencap`) | 34.91 ms (2.4 KB) | -94.5% |
| Linux `x86_64` (`Pixel_5_API_35`) | Live mirror IPC framebuffer snapshot (JPEG / PNG) | 639.84 ms (`adb screencap`) | 6.87 ms / 26.41 ms | -98.9% / -95.9% |
| Linux -> `--peer mac` (USB phone) | `device-info` over SSH ControlMaster (p50) | 194.38 ms (no mux) | 41.08 ms | -78.9% |
| Linux -> `--peer mac` (USB phone) | `shot` 1024px JPEG over SSH (p50) | 484.06 ms (`ssh adb screencap`) | 146.07 ms | -69.8% |
| macOS `arm64` (physical USB phone) | `shot` 1024px JPEG via GPU `frameScale` (p50) | 391.85 ms (`adb screencap`) | 132.28 ms | -66.2% |
| Linux `x86_64` (`cradle mcp` stdio) | `device_info` / `ui_tree` / 1024px JPEG `screenshot` | — | 5.31 ms / 5.86 ms / 13.90 ms | — |

<details>
<summary>Detailed micro-benchmarks and Cradle integration tables</summary>

#### Paired C-oracle micro-benchmarks (`--release --opt 3`, 7/7 faster)

| Kernel | Paired C (`-O3 -march=native`) | `hydraulics` | Speedup | Delta |
| :--- | ---: | ---: | ---: | ---: |
| `packet_header` | 6.86 ns/iter | 3.57 ns/iter | 1.92x | -48.0% |
| `control_msg` | 41.74 ns/iter | 40.60 ns/iter | 1.03x | -2.7% |
| `device_msg` | 20.52 ns/iter | 16.55 ns/iter | 1.24x | -19.3% |
| `orientation` | 1.16 ns/iter | 0.81 ns/iter | 1.43x | -30.2% |
| `adb_parse` | 877.69 ns/iter | 531.10 ns/iter | 1.65x | -39.5% |
| `utf8_trunc` | 3.99 ns/iter | 1.79 ns/iter | 2.23x | -55.1% |
| `audiobuf` | 17.42 ns/iter | 12.46 ns/iter | 1.40x | -28.5% |

#### Cradle integration (`cradle-history.tsv`)

| Benchmark / Metric | `cradle + scrcpy v3.3.4` | `cradle + scrcpy v5.2` | `cradle + hydraulics` |
| :--- | ---: | ---: | ---: |
| `mirror_local_clean` dispatch | 41.15 ms | 40.54 ms | 3.25 ms |
| `mirror_local_clean` client CPU (3s) | 100.00 ms | 240.00 ms | 50.00 ms |
| `mirror_local_clean` client RSS | 106.07 MiB | 133.93 MiB | 91.85 MiB |
| `mirror_local_fullcfg` first frame | 957.89 ms | 1,052.27 ms | 424.09 ms |
| `mirror_local_fullcfg` dispatch | 725.52 ms | 684.84 ms | 3.68 ms |
| `focus_single_instance` clean median | 41.89 ms | 42.21 ms | 5.01 ms |
| `focus_single_instance` fullcfg median | 714.17 ms | 719.83 ms | 4.25 ms |
| `mirror_ssh_peer` first frame | FAILED | FAILED | 1,062.23 ms |
| `gui_session_refresh` p50 | 27.5112 ms | 27.6892 ms | 0.0435 ms |
| `gui_headless_check` p50 | 43.28 ms | 42.91 ms | 15.83 ms |
| `multi_device_2x` total CPU | 170.00 ms | 500.00 ms | 110.00 ms |
| `multi_device_2x` total RSS | 203.73 MiB | 264.70 MiB | 180.17 MiB |

</details>

## Architecture and workspace layout

Hydraulics keeps wire framing, input state machines, ABR control, ADB orchestration, and media contracts in Blood, with thin `dlopen`-backed C shims for platform GPU, audio, USB, and muxer APIs.

| Path | Role |
| :--- | :--- |
| `pkg/proto/` | Pure Blood (`caps: []`) `HYD1` multiplexed frame codecs and zero-alloc big-endian control/device codecs |
| `pkg/core/` | Pure Blood (`caps: []`) CLI/options parser, closed-loop ABR, geometry, orientation algebra, clock estimator, packet merger, regulators, HID descriptors, and input state machines |
| `pkg/adb/` | ADB output parsers, Smart-Socket client, OpenSSH ControlMaster `--peer` manager, direct USB/ADB framing (`A_CNXN`/`A_AUTH`/ZLP), and tunnel orchestration |
| `pkg/media/` | Typed Blood service contracts, pure-Blood FLAC/WAV/PNG helpers, and `AdaptiveJitter` simulation tests |
| `pkg/media_native/` | Thin `dlopen`-backed C FFI backends (Vulkan Video + Wayland + PipeWire on Linux; SDL3 + FFmpeg + `libopus` + `libusb` fallback) |
| `pkg/client/` | Streaming pipeline orchestration (demuxer, controller, receiver, lifecycle, Unix session IPC v2, host mux IPC) |
| `apps/hydraulics/` | Desktop CLI binary (`hydraulics`), persistent host mux (`serve`/`mux`), resident daemon client, JSON-lines IPC v2, and `doctor` |
| `android/server/` | Native Blood `android-arm64` / `x86_64` `cdylib` server data plane sharing `pkg/proto` and `pkg/core` |
| `android/java-shim/` | Minimal hidden-API Java/DEX shim (`DaemonMain`, `Server`, Binder RPC bridges, GPU `frameScale`/`sourceCrop` capture) for `app_process` |
| `harness/` | Frozen golden fixtures, C-oracle benchmarks, `parity-matrix.tsv` capability matrix, and benchmark histories |

See [hydraulics-plan.md](hydraulics-plan.md), [hydraulics-v2-plan.md](hydraulics-v2-plan.md), and [hydraulics-v3-plan.md](hydraulics-v3-plan.md) for architecture decisions and roadmap phases, and [harness/parity-matrix.tsv](harness/parity-matrix.tsv) for capability coverage.

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md) and [AGENTS.md](AGENTS.md). Pull requests should pass `make check` with zero lint findings.

## Licence

Licensed under the [Apache License, Version 2.0](LICENSE).

Hydraulics itself is 100% Apache-2.0 clean-room and links or vendors zero GPL libraries (`ldd` on Linux resolves only `libm`, `libwayland-client`, `libxkbcommon`, `libpipewire-0.3`, `libc`, and `libffi`). At runtime, Hydraulics dynamically loads (`dlopen`) the user's host FFmpeg libraries (`libavcodec`, `libavformat`, `libavutil`) via standard public LGPL APIs. Default distro and Homebrew FFmpeg packages are commonly built with `--enable-gpl`; deployments requiring strict LGPL-only runtime loading should provide an LGPL-only FFmpeg build via `LD_LIBRARY_PATH` (Linux) or `DYLD_LIBRARY_PATH` (macOS). Run `hydraulics doctor --json` to inspect the active runtime `ffmpeg_license`. See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
