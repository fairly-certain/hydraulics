# Contributing to Hydraulics

Contributions are welcome. Keep pull requests focused and tested.

## Development workflow

1. Install [Blood](https://github.com/anomalyco/blood) `0.0.28`.
2. Run the verification suite before opening a PR:

   ```sh
   make check
   make check-contracts
   make test-c
   make test-hyd1
   ```

   `make check` runs `blood check --all-errors`, `blood lint`, and `blood test`. Keep `blood lint` at zero findings.

## Architectural guidelines

- **Keep `pkg/proto` and `pkg/core` pure (`caps: []`).** Both packages are shared between the desktop client and the `android-arm64` / `x86_64` native server; do not add OS, FFI, or host capabilities to them.
- **Keep C shims minimal and safe.** Platform GPU, Wayland, PipeWire, SDL3, FFmpeg, and USB shims live under `pkg/media_native/c/` and `android/server/c/` behind Blood service contracts and must compile cleanly with `-Wall -Wextra -Werror`.
- **Keep `HYD1` wire constants in sync.** Run `make check-contracts` whenever modifying protocol opcodes or constants across Blood, C, and Java.
- **Preserve the Apache-2.0 clean-room boundary.** Never link or vendor GPL libraries.
- **Sanitise fixtures and benchmarks.** Never commit real hardware serial numbers, private LAN/Tailscale IP addresses, or local home-directory paths in tests, fixtures, or documentation.
