# Frozen Golden Fixtures (`scrcpy v5.2`)

Machine-readable wire-protocol and parser test vectors frozen from upstream `genymobile/scrcpy` tag `v5.2` (commit `ac19d5fc07d4fa6c14afd90c9f882952f7a5b59b`).

This directory is read-only to implementation workers. Do not alter expected bytes or outcomes to make a failing implementation pass.

## Upstream Sources

- `app/tests/test_control_msg_serialize.c` + `app/src/control_msg.h` / `control_msg.c` + `app/src/util/str.c` -> `control_messages_v52.tsv`
- `app/tests/test_device_msg_deserialize.c` + `app/src/device_msg.h` / `device_msg.c` -> `device_messages_v52.tsv`
- `app/src/demuxer.c` + `server/src/main/java/com/genymobile/scrcpy/device/Streamer.java` + `pkg/proto/proto.blood` -> `packet_headers_v52.tsv`
- `app/tests/test_binary.c` + `app/src/util/binary.h` -> `binary_fp_v52.tsv`
- `app/tests/test_orientation.c` + `app/src/options.h` / `options.c` -> `orientation_v52.tsv`
- `app/tests/test_adb_parser.c` + `app/src/adb/adb_parser.c` -> `adb_parser_v52.tsv`

Additional upstream test files inspected for Phase 1 context (not extracted as TSV because they map cleanly to direct Blood tests): `app/tests/test_str.c`, `app/tests/test_cli.c`, `app/tests/test_audiobuf.c`.

## Common Conventions

- All files are UTF-8 TSV with a single header row and LF (`\n`) line endings.
- `origin` column (where present):
  - `upstream`: vector taken verbatim from an upstream `app/tests/*.c` test function.
  - `derived`: boundary or error vector derived from upstream implementation files (`control_msg.c`, `device_msg.c`, `demuxer.c`, `Streamer.java`, `str.c`) or `hydraulics`'s stricter framing rules (`InvalidConfigFlags`).
- Compact hex byte notation (`expected_hex`, `input_hex`, `header_hex`):
  - Plain lowercase hex string with no spaces (may be empty for 0-byte inputs).
  - Run-length segments joined by `+`, where each segment is either literal hex or `<byte_hex>*<count>` (for example `000003fffb+61*262139` or `61*299+c389`).
- `input_fields` / `expected_fields`: semicolon-separated `key=value` pairs; long repeated strings use `repeat(a,N)` and mixed raw bytes use `text_hex=<compact_hex>`.

## File Schemas & Vector Counts

### `control_messages_v52.tsv` (29 vectors: 25 upstream + 4 derived)
Covers all 23 control message types (`0..22`) plus ASCII and UTF-8 boundary truncation cases for `INJECT_TEXT` (`max=300`) and `SET_CLIPBOARD` (`max=262130`).

Columns: `case_id`, `origin`, `msg_type_id`, `msg_type_name`, `input_fields`, `expected_len`, `expected_hex`, `source_ref`.

### `device_messages_v52.tsv` (16 vectors: 4 upstream + 12 derived)
Covers all 3 device message types (`0..2`), max-size clipboard (`262139` text bytes), empty payloads, trailing bytes, `u32::MAX` length non-overflow check, truncated headers/payloads, and unknown message types.

Columns: `case_id`, `origin`, `input_len`, `input_hex`, `expected_status`, `expected_consumed`, `msg_type_id`, `msg_type_name`, `expected_fields`, `source_ref`.
- `expected_status`: `ok` (`expected_consumed > 0`), `incomplete` (`0`), or `error` (`-1`).

### `packet_headers_v52.tsv` (19 derived vectors)
Covers 12-byte big-endian video session headers (normal and `client_resized`), media headers (config, keyframe, normal PTS, PTS=0, max 61-bit PTS `2305843009213693951`, max size `67108864` / 64 MiB), and error cases (`Truncated`, `EmptyPacket`, `PacketTooLarge`, `InvalidConfigFlags`).

Note: `InvalidConfigFlags` enforces `Streamer.java`'s wire invariant that `pts_and_flags == PACKET_FLAG_CONFIG` (`0x4000_0000_0000_0000`) whenever the config bit is set. `app/src/demuxer.c` checks only the config bit mask directly.

Columns: `case_id`, `origin`, `header_hex`, `expected_status`, `kind`, `client_resized`, `width`, `height`, `config`, `key_frame`, `pts_us`, `size`, `error_variant`, `source_ref`.

### `binary_fp_v52.tsv` (34 upstream vectors)
Covers 9 BE/LE read/write integer vectors, 9 `sc_float_to_u16fp` vectors, and 16 `sc_float_to_i16fp` vectors from `test_binary.c`.

Columns: `op`, `kind`, `input`, `expected`, `source_ref`.

### `orientation_v52.tsv` (64 upstream vectors)
Complete `8 x 8` dihedral group composition table for `sc_orientation_apply(src, transform)` from `test_orientation.c`. Bit layout: bit 2 = horizontal flip, bits 0..1 = clockwise 90-degree rotation count (`0..3`).

Columns: `src`, `transform`, `expected`, `src_bits`, `transform_bits`, `expected_bits`.

### `adb_parser_v52.tsv` (23 upstream vectors)
All 14 `sc_adb_parse_devices` (`adb devices -l`) vectors and all 9 `sc_adb_parse_device_ip` (`ip route`) vectors from `test_adb_parser.c`.

Columns: `case_id`, `kind`, `expected_ok`, `input_escaped`, `expected_output`, `source_ref`.
- `input_escaped` uses backslash escapes for `\\`, `\r`, `\n`, and `\t` so every CR/LF/TAB sequence survives TSV parsing losslessly.
- For `kind=adb_devices`, `expected_output` encodes `;`-separated device records as `serial|state|model` (empty `model` represents `None` / `NULL`).
- For `kind=ip_route`, `expected_output` is the parsed IPv4 address string (empty when `expected_ok=false`).
