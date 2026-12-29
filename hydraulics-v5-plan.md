# Hydraulics v5 Plan — Multi-Agent Virtual Displays, Typed Environment Controls, Frame-Aligned `if_tag` UI & Bounded Perfetto Traces

## Goal

Extend Hydraulics v4 (`afb2257`) with four core agent-automation primitives across pure `pkg/core`, FFI-free `pkg/host`, `apps/hydraulics` (`CLI` + `hydraulics-mux`), and `android/java-shim`, while preserving every repository invariant:

- `pkg/proto` and `pkg/core` remain 100% `caps: []` pure Blood.
- `pkg/host` remains FFI-free so Blood test verdict caching stays enabled.
- Every new `.blood` file is `<= 750` lines; no existing owed file exceeds its cap in `scripts/file-size-owed.json`.
- Zero shell interpolation of untrusted inputs; strict validation of package names, permissions, BCP-47 locales, GPS coordinates, trace paths, owners, and display IDs.
- Apache-2.0 clean-room licence (zero GPL dependencies).
- 3-way `HYD1` wire-contract sync enforced by `scripts/check-contracts.py`.

## Phase 1: Pure Core Primitives (`pkg/core`)

- `pkg/core/ui_tag.blood`: 64-bit FNV-1a lowercase 16-hex UI tree tagging (`compute_ui_tree_tag`), matching Cradle's exact algorithm (`offset = 0xcbf29ce484222325`, `prime = 0x100000001b3`) over canonicalised tree payloads (omitting volatile `snapshot_id`, `frame_ts_ns`, and `tag`). Also provides `is_complete_ui_tree`, `is_valid_ui_tag`, and top-level `tag`/`frame_ts_ns` injection.
- `pkg/core/control.blood`: discoverable typed control catalog (`control_catalog_json(is_emulator)`) and strict parser/validator (`parse_control_request_json`, `validate_control_action`) for universal controls (`list`, `theme`, `font_scale`, `permission`, `clipboard`, `locale`, `stay_awake`, `battery`) and emulator-only controls (`gps`, `network`).
- `pkg/core/vdisplay.blood`: deterministic `VirtualDisplayTable` lease state machine (`MAX_LEASES_PER_DEVICE = 4`, `DEFAULT_TTL_MS = 300_000`, `MAX_TTL_MS = 3_600_000`, `create_lease`, `bind_device_display_id`, `check_display_access`, `destroy_lease`, `evict_expired`, `list_leases`).
- `pkg/core/cli_v5.blood`: `V5Options` struct and subcommand/flag parsers for `control`, `display`, `trace`, `ui --previous-tag`, and `act`/`input`/`batch` `--if-tag`.

### Testable Outcomes
- `pkg/core/ui_tag_tests.blood`: matches Cradle's FNV-1a 64-bit reference vector, produces stable tags across `snapshot_id`/`frame_ts_ns`/whitespace changes, changes on any semantic element delta, and rejects empty/error/truncated dumps in `is_complete_ui_tree`.
- `pkg/core/control_tests.blood`: covers all valid controls, catalog schemas for physical vs emulator, emulator-only rejection on physical serials, and strict rejection of shell metacharacters, invalid permissions, invalid BCP-47 tags, and out-of-range numbers.
- `pkg/core/vdisplay_tests.blood`: covers deterministic lease allocation, capacity limits (`4` per device), bounds validation, TTL expiration + eviction, owner mismatch rejection, and forced vs owner-scoped destroy.
- `pkg/core/cli_v5_tests.blood`: covers CLI parsing and validation for all v5 subcommands and flags.

## Phase 2: 3-Way `HYD1_RPC_DISPLAY` Contract & Android Java Shim

- Add `HYD1_RPC_DISPLAY = 22` across `pkg/proto/hyd1.blood`, `android/server/c/hyd_hyd1.h`, `android/java-shim/src/com/hydraulics/server/ShimLogic.java`, and `scripts/check-contracts.py`.
- Add `DisplayRpcReq` parsing/validation and `fnv1a64Hex` helpers to `ShimLogic.java`, covered by JVM `ShimUnitTests` under `-Xlint:all -Werror`.
- Extend `AgentRpcBridge.java` to manage daemon-owned headless `VirtualDisplay` instances (backed by bounded `ImageReader` surfaces) for `create`/`list`/`destroy`, cleanly reporting `unsupported` if the hidden API is unavailable, and emit `frame_ts_ns` (`SystemClock.elapsedRealtimeNanos()`) in `serializeUiTree`. Existing `launch` (`ActivityOptions.setLaunchDisplayId`) and `input` (`InputManager.setDisplayId`) paths already propagate `display_id`.
- Route `HYD1_RPC_DISPLAY` in `DaemonMain.java`.

### Testable Outcomes
- `scripts/check-contracts.py` passes with `HYD1_RPC_DISPLAY` synced 3-way.
- JVM `ShimUnitTests` passes with `-Xlint:all -Werror`.

## Phase 3: Host Protocol Helpers & Client Mux IPC (`pkg/host`, `pkg/client`)

- `pkg/host/v5_proto.blood`: pure Perfetto textproto config builder (`ui` and `full` presets, `duration_ms: 500..=60_000`, `buffer_kb: 1024..=32768`), trace output path & atomic staging path validator, safe non-interpolated `adb` argv builders for universal and emulator-only controls, `HYD1_RPC_DISPLAY` JSON builder, and `if_tag` / `unchanged` JSON helpers.
- `pkg/client/mux_ipc_v5.blood`: mux IPC request/response codecs for `control`, `display_create`, `display_list`, `display_destroy`, and `trace_capture`, plus optional `previous_tag` / `if_tag` / `owner` / `display_id` request wrappers.

### Testable Outcomes
- `pkg/host/v5_proto_tests.blood` verifies preset contents, range caps, path traversal/control-char rejection, zero-interpolation argv construction, and JSON envelopes.

## Phase 4: CLI & `hydraulics-mux` Wiring (`apps/hydraulics`)

- `apps/hydraulics/v5_ui_guard.blood`: injects `tag` + `frame_ts_ns` on `ui`, returns compact `{"ok":true,"unchanged":true,"tag":"...","frame_ts_ns":...}` when `previous_tag` matches, and verifies fresh `ui --compact` completeness + exact tag match before dispatching `act`, `input`, or `batch` when `if_tag` is set (`dispatched: false` on mismatch or incomplete snapshot).
- `apps/hydraulics/control_cmd.blood`: executes `hydraulics control` and mux `control` op via non-interpolated `adb` argv (`std.sys.command` + `std.sys.arg`), verifying emulator serials for emulator-only actions so physical phones return `unsupported`.
- `apps/hydraulics/vdisplay_mux.blood`: hosts `VirtualDisplayTable` inside `hydraulics-mux`, enforces ownership when `display_id > 0` on `launch`, `input`, `ui`, `act`, and `shot`, and dispatches `display_create`/`display_list`/`display_destroy` via `HYD1_RPC_DISPLAY`.
- `apps/hydraulics/trace_cmd.blood`: runs `adb [-s serial] shell perfetto --txt -c - -o -` with stdin config piping and bounded timeout via `std.sys.spawn_io`, writes atomically to `--out`, validates non-zero bytes and exit code, and emits `{ok, out_path, bytes, preset, duration_ms, sha256}`.

### Testable Outcomes
- `apps/hydraulics/v5_tests.blood` verifies `ui` tagging + `unchanged: true`, `if_tag` mismatch/incomplete gating (`dispatched: false`), control physical-vs-emulator dispatch gating, mux virtual-display ownership enforcement, and trace atomic write + empty/error rejection.
- Full `make check` passes (`hygiene`, `typecheck`, `lint`, `test-scripts`, `check-non-blood`, `blood test --dev`).

## What's Next

1. Review `git diff afb2257..HEAD` with Astra and address any findings before pushing to `main`.
2. Benchmark warm `hydraulics ui --previous-tag`, `hydraulics control`, and `hydraulics trace capture --preset ui --duration-ms 1000` on a live Android emulator and physical USB handset.
3. Integrate Hydraulics v5 `if_tag`, `control`, `display`, and `trace` operations into `fairly-certain/cradle`.
