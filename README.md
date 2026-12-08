# atk-cli

English | [简体中文](README.zh-CN.md)

Headless command-line tool (C++23, no GUI, no Qt) for the ALIENTEK **ATK-DL16** logic analyzer. It is aimed at AI coding agents (Codex / Claude Code) and embedded developers, and closes the loop: configure a trigger, capture, compute statistics, drill into edges, and locate the fault.

Protocol logic is translated from the official host application [alientek-openedv/atk-logic](https://github.com/alientek-openedv/atk-logic) (GPL-3.0), so this project is released as a whole under GPL-3.0.

## Status

| Gate | Scope | Status |
| :--- | :--- | :--- |
| 0 | Protocol archaeology: `docs/DL16_PROTOCOL.md`, udev rules, capture procedure | Done (captured-trace fixtures still to be added) |
| 1 | Offline implementation and unit tests (proto / capture state machine / storage / analyze / cli) | Done (offline implementation and synthetic-fixture replay only; on-device capture fixtures still to be added) |
| 2 | On-device Buffer-mode HIL for the DL16 | Done (HIL-01..09 all passed on the second round, 2026-12-02, `tests/hil/run_gate2.sh`) |
| 3 | Stream mode and export | Done (one suspended item: decoding real UART/I2C/SPI signals needs an external stimulus; everything else passed — `tests/hil/run_gate3.sh` 7/7 on 2026-12-03, including lossless Stream capture, on-device overflow detection (exit 5 `STREAM_OVERFLOW`), edge-by-edge comparison of a real capture's export chain, and a freeze of the default threshold and the V10 threshold bounds) |

Gate 1 offline work is complete: protocol encode and decode, the full Buffer/Stream capture state machine and atomic commit driven by `capture --replay`, `stats` / `inspect` analysis, and `export` (VCD / sigrok `.sr`). Every subcommand has CLI pre-validation, `--json` output, and an exit-code contract. Gate 2 wired the libusb device backend in `hal/usb` and finished the HIL-01..09 on-device regression on 2026-12-02 (`tests/hil/run_gate2.sh`; rerun 9/9 on 2026-12-03). Gate 3 is complete: lossless on-device Stream capture; on-device hardware-overflow detection (the hidden option `--stream-host-stall-ms` stops reading the IN endpoint for ≥5 s, the device reports order=6 capacity overflow, and atk-cli exits 5 `STREAM_OVERFLOW`, after which the device recovers immediately; oversubscribe injection together with normal reads does not trigger overflow); vcd/sr export of a real capture matches `inspect` edge for edge after sigrok-cli readback; the default threshold of 1.6 V and V10 (±5 V bounds plus 0.1 V steps) are frozen on hardware (`tests/hil/run_gate3.sh`, final round 7/7 on 2026-12-03; see `docs/DL16_PROTOCOL.md` §12.3–§12.6). The only suspended item is decoding real UART/I2C/SPI signals, which needs an external stimulus or a target board (offline synthetic-waveform decode is covered by `tests/sigrok`). `tools/pcap2frames` is deferred until an on-device capture exists.

## Documentation

- [`docs/AGENT_CHEATSHEET.md`](docs/AGENT_CHEATSHEET.md): install, wiring, capture, analysis, export, protocol decode, and exit-code recovery for AI agents
- [`docs/SPEC.md`](docs/SPEC.md): requirements, CLI / JSON contract, exit codes, and phased acceptance
- [`docs/DL16_PROTOCOL.md`](docs/DL16_PROTOCOL.md): USB protocol truth table (each row cites an upstream source line)
- [`tests/replay/fixtures/README.md`](tests/replay/fixtures/README.md): on-device capture procedure, `.frames` replay semantics, and synthetic fixtures
- [`AGENTS.md`](AGENTS.md): global constraints for AI agents, build commands, and the per-task guidance index
- [`CONTRIBUTING.md`](CONTRIBUTING.md): build, formatting, and device-safety rules for changes

## Requirements

- Linux x86_64 / arm64 (v1 does not support Windows). Continuous integration runs on ubuntu-24.04 x86_64 only.
- Clang 19+ or GCC 13+ (C++23 `<expected>` is required)
- CMake 3.25+, Ninja, clang-tidy, clang-format
- libusb-1.0 ≥ 1.0.16 and its pkg-config file (required at build time)
- `sigrok-cli` (tests only: required by the `tests/sigrok` readback and decode tests; located with `find_program` at configure time; if it is missing, that test is marked Skipped with exit code 125 and the other tests still run)

## Build and test

```bash
cmake --workflow --preset debug     # day-to-day: ASan/UBSan + clang-tidy + ctest
cmake --workflow --preset release   # production: O2 + signed-overflow trap + clang-tidy + ctest
cmake --workflow --preset maxperf   # local only: O3 + LTO + -march=native; runs only on the build CPU
./build/debug/atk-cli --version
```

`atk-cli --version` prints the project version, currently 0.1.0. Numbers such as v1.7.x in [`docs/SPEC.md`](docs/SPEC.md) are specification revisions, not release tags. Ship source or a `release` build; a `maxperf` binary is not redistributable.

Formatting:

```bash
git ls-files -- '*.cpp' '*.hpp' | xargs -r clang-format -i            # format
git ls-files -- '*.cpp' '*.hpp' | xargs -r clang-format --dry-run --Werror   # check (same as CI)
```

## Offline replay (`--replay`)

Gate 1 offline acceptance adds the non-default entry `capture --replay <file.frames>`. A `.frames` file in the format described in section 3 of [`tests/replay/fixtures/README.md`](tests/replay/fixtures/README.md) drives the full `capture` state machine and atomic commit. The path does not touch a real USB device. If the OUT bytes actually sent disagree with the fixture, the command fails with the non-zero exit code `USB_IO`:

```bash
./build/debug/atk-cli capture \
  --replay tests/replay/fixtures/synth_buffer_non_rle_offset.frames \
  --out /tmp/replay_cap.bin \
  --mode buffer --rate 20M --samples 400 --channels 0,3,8,15 \
  --threshold 1.65 --trigger 0:rising --pre-trigger 10 --rle off --json
```

## Export (`export`) and sigrok-cli decode

`export` writes a selected window of an offline capture (`.bin` + `.meta.json`) as VCD or a sigrok `.sr` (ZIP STORE) for protocol decode with `sigrok-cli`. Channel names keep their original indices (`D0`..`D15`; a non-contiguous subset is not renumbered). VCD writes the sample period as `$timescale <period_ns> ns`. Every rate in table 4.6 is an exact integer number of nanoseconds. Multipliers other than 1/10/100 fall outside IEEE 1364, and this spelling is what sigrok's VCD input needs in order to recover the exact sample rate. Timestamps are sample indices, and the closing timestamp falls after the last sample, so `sigrok-cli` reconstructs the capture sample by sample and reports the exact sample rate. Output larger than `--max-bytes` (default 256 MiB) aborts and removes the temporary files.

```bash
./build/release/atk-cli export --in capture.bin --format vcd --out capture.vcd \
  --channels 0,2,9 --from -1ms --to 5ms
./build/release/atk-cli export --in capture.bin --format sr --out capture.sr
```

Options and the exit-code contract are in [`docs/SPEC.md`](docs/SPEC.md) §5.2 item 7. The three decode commands below have the same shape as the commands run by the `tests/sigrok` integration test (registered in ctest as `test_sigrok_roundtrip`). Only the file name and channel numbers may differ:

```bash
# UART (8N1): pass the baud rate to the decoder; print RX data bytes (hexadecimal)
sigrok-cli -i capture.vcd -P uart:rx=D2:baudrate=115200 -A uart=rx-data

# I2C: SCL=D0 / SDA=D1; print the 7-bit address (hexadecimal), direction, and data bytes
sigrok-cli -i capture.sr -P i2c:scl=D0:sda=D1 -A i2c=address-read:address-write:data-read:data-write

# SPI: pass the mode (CPOL/CPHA) to the decoder; CS is active-low; read MOSI and MISO separately
sigrok-cli -i capture.vcd -P spi:clk=D0:mosi=D1:miso=D2:cs=D3:cs_polarity=active-low:cpol=0:cpha=0 -A spi=mosi-data
sigrok-cli -i capture.vcd -P spi:clk=D0:mosi=D1:miso=D2:cs=D3:cs_polarity=active-low:cpol=0:cpha=0 -A spi=miso-data
```

## Hidden option: Stream bandwidth oversubscribe (research / HIL only)

`capture` accepts one hidden option that **appears in no --help text and is off by default**:

```bash
./build/debug/atk-cli capture --out /tmp/x.bin --mode stream --rate 100M \
  --samples 100M --channels 0-15 --timeout-ms 20000 \
  --allow-stream-bandwidth-oversubscribe --json
```

- **Purpose**: skip the SPEC §4.6 Stream check `rate × channels ≤ 320e6` (the rate-index ceiling opens up to standard-edition index 11 = 250 MHz), for Gate 3 C2 hardware-overflow injection and device-limit research (`tests/hil/run_gate3.sh`).
- **Risk**: under oversubscribe the device delivers samples by throttling or buffering. The exact delivery mechanism is not settled, and wall-clock time cannot be converted from the configured rate. Behavior above the ceiling accepted by the GUI has not been accepted by the official firmware. **Do not use this for ordinary captures.** It may be combined only with `--mode stream`. Passing it in Buffer mode, or with Plus-only rate indices 12/13, always exits 2. Without this option, every check matches the original contract.
- Measured on 2026-12-03 (MCU 1.9 / FPGA 2.22): on this path the device delivers lossless data and does not return an overflow frame. A real overflow report requires the host to stop reading the IN endpoint completely for ≥5 s (see the next hidden option). Details are in [`docs/DL16_PROTOCOL.md`](docs/DL16_PROTOCOL.md) §12.3 and §12.4.

### Hidden option: Stream host-stall injection (research / HIL only)

`capture` accepts a second hidden option that **appears in no --help text and defaults to off (0)**:

```bash
./build/debug/atk-cli capture --out /tmp/x.bin --mode stream --rate 100M \
  --samples 500M --channels 0-15 --timeout-ms 60000 --max-bytes 2GiB \
  --allow-stream-bandwidth-oversubscribe --stream-host-stall-ms 10000 --json
```

- **Purpose**: after the first order=1 payload, stop reading the IN endpoint for the given number of milliseconds and reset the 2 s idle-window timer. This reproduces the device-side condition `order=6 payload[2]==1` (upstream wording: captured data exceeds the hardware capacity limit), so atk-cli exits 5 `STREAM_OVERFLOW`. That is the Gate 3 C2 on-device criterion (`tests/hil/run_gate3.sh` G3-4).
- **Risk**: on MCU 1.9 / FPGA 2.22, a complete read stall of ≥5 s makes the device report over-capacity as soon as reads resume and discard the buffered data, so this capture fails and exits. A 3 s stall stays lossless. The official firmware has not accepted this behavior. **Do not use this for ordinary captures.** It may be combined only with `--mode stream`. Passing it in Buffer mode exits 2. Without this option, every guard and check matches the original contract.
- Measured on 2026-12-03: `--stream-host-stall-ms 10000` exited 5 `STREAM_OVERFLOW` on 3/3 runs and left no output behind. Each immediately following normal capture exited 0 and was lossless. See [`docs/DL16_PROTOCOL.md`](docs/DL16_PROTOCOL.md) §12.4.

## Device access (Linux)

```bash
sudo install -m 0644 packaging/70-atk-dl16.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules
sudo udevadm trigger --action=add --subsystem-match=usb --attr-match=idVendor=1a86
./build/release/atk-cli list    # accessible=true means the rule is in effect; no replug is required
```

Close the official ATK-Logic application before using atk-cli. Only one process can hold the device at a time.

## Upstream reference source

`reference/` is not part of version control. Clone the commit pinned by the SPEC:

```bash
git clone https://github.com/alientek-openedv/atk-logic reference/atk-logic
git -C reference/atk-logic checkout 0dff562
```

## License

GPL-3.0. See [`LICENSE`](LICENSE), [`NOTICE`](NOTICE), and [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).
