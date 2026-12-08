# Contributing

English | [简体中文](CONTRIBUTING.zh-CN.md)

## Build and format

Run this before sending a code or build change. It configures, builds with ASan/UBSan and clang-tidy, and runs ctest:

```bash
cmake --workflow --preset debug
```

Format C++ sources, then check them the same way CI does:

```bash
git ls-files -- '*.cpp' '*.hpp' | xargs -r clang-format -i
git ls-files -- '*.cpp' '*.hpp' | xargs -r clang-format --dry-run --Werror
```

`atk-cli --version` prints the CMake project version, currently 0.1.0. Numbers such as v1.7.x in [`docs/SPEC.md`](docs/SPEC.md) are specification revisions, not release tags. A redistributable build uses the `release` preset. The `maxperf` preset passes `-march=native`, so that binary runs only on the CPU that built it.

## Device safety

Do not send bootloader, firmware-update, or MCU-restart opcodes `0x80` and `0x82`–`0x86`, including from tests. This is SPEC REQ-PROTO-07.

## Do not commit

- `reference/` — clone the pinned upstream commit locally; the README has the commands
- `tests/replay/fixtures/raw/` — keep raw captures untracked and commit only extracted `.frames` files

## Bug reports

A device failure needs the model, MCU/FPGA version, kernel, libusb version, USB path, the command, and the `--json` output. GitHub's bug-report template asks for those fields.
