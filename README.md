<p align="center"><img src="docs/assets/icon.svg" alt="Hydraulics icon" width="84" height="84"></p>

<h1 align="center">Hydraulics</h1>

<p align="center">
  Native <a href="https://github.com/anomalyco/blood">Blood</a> (<code>v0.0.23</code>) Android mirroring, resident daemon, and agent RPC runtime built on the <code>HYD1</code> wire protocol, with zero <code>scrcpy-server</code> dependency, designed to work standalone or as the backend for <a href="https://github.com/fairly-certain/cradle">Cradle</a>.
</p>

<p align="center">
  <a href="https://github.com/fairly-certain/hydraulics/actions/workflows/ci.yml"><img src="https://github.com/fairly-certain/hydraulics/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-Apache--2.0-2B2E33.svg" alt="License: Apache-2.0"></a>
  <img src="https://img.shields.io/badge/platform-Linux%20%7C%20macOS-2B2E33.svg" alt="Platform: Linux | macOS">
  <img src="https://img.shields.io/badge/blood-0.0.23-2B2E33.svg" alt="Blood 0.0.23">
</p>

## Architecture

Hydraulics v2 keeps wire framing, input state machines, ABR control, ADB orchestration, and media contracts in Blood, with thin `dlopen`-backed C shims for platform GPU, audio, USB, and muxer APIs.

- **Resident authenticated daemon (`hydraulics-daemon`) & `HYD1` protocol:** One resident Android process (`com.hydraulics.server.DaemonMain`) listens on an authenticated Unix abstract socket with a per-launch token and SHA-256-verified `hydraulics-server.jar`, multiplexing video, audio, control, Binder RPC, and ABR feedback over `HYD1` frames. Direct `--no-daemon` launches run `com.hydraulics.server.Server` from the same JAR with zero `scrcpy-server` fallback.
- **Primary Linux backend:** Vulkan Video (`VK_KHR_video_decode_*` with a shared `VkDevice` and zero-copy GPU NV12-to-RGB shader) presented directly on Wayland (`xdg_shell`, `wp_viewporter`, `wp_fractional_scale`, relative pointer, pointer constraints), with PipeWire audio.
- **Cross-platform fallback:** SDL3 + FFmpeg (`VideoToolbox` on macOS, `VA-API` or software decode on Linux) + `libopus` + `libusb` (OTG/AOA2 HID) behind the same `pkg/media` Blood service contracts.
- **Adaptive streaming & remote peers:** Closed-loop ABR (`pkg/core/abr.blood`), pause-on-minimise, and native `--peer <ssh-host>` OpenSSH ControlMaster forwarding (`pkg/adb/ssh_peer.blood`).
- **Session IPC v2 & agent RPCs:** Unix JSON-lines IPC v2 (`stats`, `subscribe`, `snapshot`, `open_url`, `input`, `rotate`, `set_bitrate`, `toggle_audio`, `record_start`/`record_stop`, `focus`, `ping`, `quit`), host `<10 ms` framebuffer snapshots, and Android Binder RPC subcommands (`shot`, `ui`, `input`, `open`, `launch`, `device-info`).
- **Pure-Blood core:** `pkg/proto`, `pkg/core`, `pkg/adb`, `pkg/client`, and `pkg/media` provide zero-allocation wire codecs (`HYD1` plus 23 control and 3 device message types), pure-Blood FLAC/WAV/PNG handling, a zero-subprocess ADB Smart-Socket client, and `AdaptiveJitter` buffering.
- **Hybrid native Android server:** `android/server/` compiles to an `android-arm64` / `x86_64` Blood `cdylib` (`libhydraulics_server.so`) sharing `pkg/proto` and `pkg/core`, paired with the minimal hidden-API Java/DEX shim (`android/java-shim/`).

## Benchmarks

All figures are recorded in [harness/benchmarks/history.tsv](harness/benchmarks/history.tsv), [harness/benchmarks/cradle-history.tsv](harness/benchmarks/cradle-history.tsv), [harness/benchmarks/macos-history.tsv](harness/benchmarks/macos-history.tsv), and [harness/benchmarks/v2-history.tsv](harness/benchmarks/v2-history.tsv).

### Standalone vs `scrcpy` (`Pixel_5_API_35`, `1080x2340`, 1w+3r, 3s PTY, `--no-audio`)

| Metric | `scrcpy v3.3.4` | `scrcpy v5.2` | `hydraulics` (`p6-vk-wl` / `p6-record`) | vs `v5.2` |
| :--- | ---: | ---: | ---: | ---: |
| Binary size | 24,511,992 B | 34,577,656 B | 1,743,728 B | -95.0% |
| Windowed device ready | 380.90 ms | 329.21 ms | 183.80 ms | -44.2% |
| Windowed renderer ready | 711.63 ms | 497.00 ms | 291.50 ms | -41.3% |
| Windowed first texture | 716.50 ms | 801.46 ms | 414.01 ms | -48.3% |
| Windowed CPU (3s) | 229.85 ms | 459.85 ms | 71.15 ms | -84.5% |
| Windowed peak RSS | 108.32 MiB | 131.95 MiB | 91.37 MiB | -30.8% |
| Headless record device ready | 391.79 ms | 614.34 ms | 176.59 ms | -71.3% |
| Headless record started | 456.25 ms | 694.49 ms | 405.79 ms | -41.6% |
| Headless record CPU (3s) | 152.32 ms | 302.68 ms | 25.80 ms | -91.5% |

Notes:
- On Radeon 780M with shared `VkDevice` zero-copy `AVVkFrame`, host decode p50 is `202 us` and present p50 is `162 us` (`391 us` total vs `8,881 us` prior to zero-copy, `-95.6%`).
- With the SDL3 fallback backend on Linux, windowed first texture is `704.33 ms` (`-12.1%` vs `v5.2`) and CPU is `419.65 ms` (`-8.7%` vs `v5.2`).
- On a physical ARM64 Android 14 USB phone (`576x1280`), the hybrid Blood `android-arm64` server measured `333.67 ms` device ready (`-11.3%` vs `376.32 ms` Java `scrcpy-server-v5.2`) and `712.02 ms` first texture (`-2.9%` median vs `733.60 ms`, `-23.2%` max: `727.9 ms` vs `947.4 ms`).
- Under `std.sim.NetEnv`, `AdaptiveJitter` reduced `HomeWifi` drops from `462` to `9` per 500 frames (`-98.1%`, mean playout `21.6 ms`) and `CongestedBurstRecovery` drops from `81` to `1` per 500 frames (`-98.8%`).

### Paired C-oracle micro-benchmarks (`--release --opt 3`, 7/7 faster)

| Kernel | Paired C (`-O3 -march=native`) | `hydraulics` | Speedup | Delta |
| :--- | ---: | ---: | ---: | ---: |
| `packet_header` | 6.86 ns/iter | 3.57 ns/iter | 1.92x | -48.0% |
| `control_msg` | 41.74 ns/iter | 40.60 ns/iter | 1.03x | -2.7% |
| `device_msg` | 20.52 ns/iter | 16.55 ns/iter | 1.24x | -19.3% |
| `orientation` | 1.16 ns/iter | 0.81 ns/iter | 1.43x | -30.2% |
| `adb_parse` | 877.69 ns/iter | 531.10 ns/iter | 1.65x | -39.5% |
| `utf8_trunc` | 3.99 ns/iter | 1.79 ns/iter | 2.23x | -55.1% |
| `audiobuf` | 17.42 ns/iter | 12.46 ns/iter | 1.40x | -28.5% |

### Cradle integration (`cradle-history.tsv`)

| Benchmark / Metric | `cradle + scrcpy v3.3.4` | `cradle + scrcpy v5.2` | `cradle + hydraulics (hc2)` |
| :--- | ---: | ---: | ---: |
| `mirror_local_clean` first frame | 286.71 ms | 389.26 ms | 403.84 ms |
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

## Requirements

- [Blood](https://github.com/anomalyco/blood) `v0.0.23` (`~/.blood/bin/blood`)
- `adb` (Android Platform Tools) on `PATH`
- **Android server build (`build/android/hydraulics-server.jar`):** JDK 17+ (`javac`), Android SDK (`platforms;android-35` and `build-tools;35.0.0`), Android NDK `29` (`29.0.14206865`), and `zip` (plus `unzip` or `python3` to verify the JAR marker). Not required if installing with a prebuilt `SERVER_JAR=/path/to/hydraulics-server.jar`.
- **Linux dev headers:** `libwayland-dev`, `libxkbcommon-dev`, `libpipewire-0.3-dev`, `libvulkan-dev`, `libavcodec-dev`, `libavformat-dev`, `libavutil-dev`, `libopus-dev`, `libusb-1.0-0-dev`, and SDL3 headers (for Debian/Ubuntu releases without `libsdl3-dev`, use `scripts/fetch-linux-headers.sh` on 25.04+ or stage `SDL3-3.4.2/include/SDL3` into `/usr/local/include/SDL3`).
- **macOS dependencies:** `brew install sdl3 ffmpeg opus libusb`

## Quick Start

```sh
git clone https://github.com/fairly-certain/hydraulics.git
cd hydraulics
blood pkg fetch
make check                       # blood check --all-errors, blood lint, blood test
./scripts/build-android-server.sh # builds build/android/hydraulics-server.jar (optional before make install)
make install                     # builds the server JAR if needed and installs binary, JAR, and icons
```

`make install` requires `hydraulics-server.jar`. If `build/android/hydraulics-server.jar` is missing and JDK/Android SDK/NDK are detected, it runs `./scripts/build-android-server.sh`; otherwise it fails loudly. On machines without the Android NDK, pass a prebuilt JAR:

```sh
make install SERVER_JAR=/path/to/hydraulics-server.jar
```

Hydraulics v2 requires only `hydraulics-server.jar` (no `scrcpy-server` dependency). It searches `$HYDRAULICS_SERVER_JAR`, `$HYDRAULICS_SHARE_DIR`, `<exe_dir>/../share/hydraulics/hydraulics-server.jar`, `<exe_dir>/share/hydraulics/hydraulics-server.jar`, `<exe_dir>/android/hydraulics-server.jar`, `~/.local/share/hydraulics/hydraulics-server.jar`, `/opt/homebrew/share/hydraulics/hydraulics-server.jar`, `/home/linuxbrew/.linuxbrew/share/hydraulics/hydraulics-server.jar`, `/usr/local/share/hydraulics/hydraulics-server.jar`, `/usr/share/hydraulics/hydraulics-server.jar`, and `build/android/hydraulics-server.jar`. Pass `--server-jar=<path>` or set `HYDRAULICS_SERVER_JAR` to override.

Verify the installation with:

```sh
hydraulics version
hydraulics doctor --json
```

### CLI Subcommands

| Command | Purpose |
| :--- | :--- |
| `hydraulics [mirror] [OPTIONS]` | Mirror an Android device (default when flags are supplied) |
| `hydraulics sessions [--json]` | List live local and remote mirror sessions |
| `hydraulics focus <serial> [--peer HOST] [--json]` | Raise the window of a live session for `<serial>` |
| `hydraulics doctor [--server-jar PATH] [--json]` | Check `hydraulics-server.jar` ABIs/SHA-256, ADB reachability, direct USB, and sessions directory |
| `hydraulics version` | Print version and protocol (`hydraulics 0.2.0 (HYD1 protocol v1)`) |
| `hydraulics daemon <status\|start\|stop> [--daemon-idle-ms N] [--json]` | Manage the resident `HYD1` device daemon |
| `hydraulics shot [--out PATH] [--format png\|jpeg] [--quality N] [--max-size N] [--json]` | Capture a screenshot via host framebuffer or Binder RPC |
| `hydraulics ui [--display-id N] [--max-depth N] [--max-nodes N] [--include-invisible] [--json]` | Dump the device UI accessibility tree |
| `hydraulics input <tap\|swipe\|text\|key> ... [--json]` | Inject tap, swipe, text, or key events |
| `hydraulics open <URL> [--display-id N] [--json]` | Open a URL on the device |
| `hydraulics launch <PACKAGE> [--force-stop] [--display-id N] [--json]` | Launch an Android app package |
| `hydraulics device-info [--json]` | Query device model, ABI, SDK, and display metadata |

Common mirror flags include `--bitrate=<rate>`, `--codec=h264|h265|av1|vp8|vp9`, `--borderless`, `--camera`, `--peer <ssh-host>`, `--direct-usb`, `--video-backend=auto|vulkan|sdl3`, `--audio-backend=auto|pipewire|sdl3|null`, `--record=<file>`, `--v4l2-sink=<path>`, `--no-abr`, `--no-daemon`, and `--telemetry`.

## Workspace Layout

| Path | Role |
| :--- | :--- |
| `pkg/proto/` | Pure Blood (`caps: []`) `HYD1` multiplexed frame codecs and zero-alloc big-endian control/device codecs |
| `pkg/core/` | Pure Blood (`caps: []`) v2 CLI/options parser, closed-loop ABR, geometry, orientation algebra, clock estimator, packet merger, regulators, HID descriptors, and input state machines |
| `pkg/adb/` | ADB output parsers, Smart-Socket client, OpenSSH ControlMaster `--peer` manager, direct USB/ADB framing (`A_CNXN`/`A_AUTH`/ZLP), and tunnel orchestration |
| `pkg/media/` | Typed Blood service contracts, pure-Blood FLAC/WAV/PNG helpers, and `AdaptiveJitter` simulation tests |
| `pkg/media_native/` | Thin `dlopen`-backed C FFI backends (Vulkan Video + Wayland + PipeWire on Linux; SDL3 + FFmpeg + `libopus` + `libusb` fallback) |
| `pkg/client/` | Streaming pipeline orchestration (demuxer, controller, receiver, lifecycle, Unix session IPC) |
| `apps/hydraulics/` | Desktop CLI binary (`hydraulics.main`), resident daemon client, JSON-lines IPC v2, and `doctor` |
| `android/server/` | Native Blood `android-arm64` / `x86_64` `cdylib` server data plane sharing `pkg/proto` and `pkg/core` |
| `android/java-shim/` | Minimal hidden-API Java/DEX shim (`DaemonMain`, `Server`, Binder RPC bridges) for `app_process` |
| `harness/` | Frozen golden fixtures, C-oracle benchmarks, `parity-matrix.tsv` capability matrix, and benchmark histories |

See [hydraulics-plan.md](hydraulics-plan.md) for the architecture decisions, phase plan, and hill-climbing methodology, and [harness/parity-matrix.tsv](harness/parity-matrix.tsv) for feature coverage.

## Licence

Licensed under the [Apache License, Version 2.0](LICENSE).

Hydraulics itself is 100% Apache-2.0 clean-room and links or vendors zero GPL libraries (`ldd` on Linux resolves only `libm`, `libwayland-client`, `libxkbcommon`, `libpipewire-0.3`, `libc`, and `libffi`). At runtime, Hydraulics dynamically loads (`dlopen`) the user's host FFmpeg libraries (`libavcodec`, `libavformat`, `libavutil`) via standard public LGPL APIs. Default distro and Homebrew FFmpeg packages are commonly built with `--enable-gpl`; deployments requiring strict LGPL-only runtime loading should provide an LGPL-only FFmpeg build via `LD_LIBRARY_PATH` (Linux) or `DYLD_LIBRARY_PATH` (macOS). Run `hydraulics doctor --json` to inspect the active runtime `ffmpeg_license`. See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
