# AGENTS.md

`atk-cli`: headless C++23 CLI for the ALIENTEK ATK-DL16 logic analyzer, built for AI agents.
Strict, performance-first style inspired by TigerStyle (Vulcan).
Priority order: **Safety > Performance > Developer Experience**.

## Source of Truth

- `docs/SPEC.md`: requirements, CLI/JSON contract, exit codes, gates. Work proceeds **one gate per session** (SPEC §10); do not start a gate before the previous one is fully checked off.
- `docs/DL16_PROTOCOL.md`: protocol truth table. Wins over SPEC §4 on conflict. Every protocol constant in `src/proto/` must trace to a line there; unresolved `[HIL-VERIFY]` values live only in `src/proto/provisional.hpp`.
- `reference/atk-logic/`: upstream Qt app, **read-only**, not tracked (clone per README). Never build or modify it.

## Layout

```text
src/core/      cross-layer infrastructure (alloc_guard: seal_allocator)
src/proto/     [L1] pure in-memory protocol codec (no libusb / fs / clock)      — Gate 1
src/hal/       [L2] Transport interface: usb (libusb-1.0) + replay; signal_guard — Gate 1
src/capture/   [L3] buffer/stream state machines                                — Gate 1/3
src/storage/   [L4] .bin + .meta.json, VCD/.sr export                           — Gate 1/3
src/analyze/   [L5] stats / inspect                                             — Gate 1
src/cli/       [L6] arg parsing, JSON output, exit codes (exit_code.hpp)
src/main.cpp   entry point
tests/unit/    offline unit tests (one executable per test, check.hpp asserts)
tests/replay/  recorded-USB-frame fixtures (fixtures/README.md)                 — Gate 1
tests/hil/     real-hardware scripts                                           — Gate 2
packaging/     udev rule
```

## Safety Rules (device & contract)

- **Never** send bootloader / firmware-update / MCU-restart opcodes (`0x80`, `0x82`–`0x86`), not even in tests (SPEC REQ-PROTO-07).
- With `--json`, `stdout` carries exactly one JSON object; everything else goes to `stderr`.
- Exit codes come only from `atk::cli::ExitCode` (`src/cli/exit_code.hpp`, SPEC §5.1).

## Build & Verification

Always verify changes with the `debug` preset before finishing a task. Zero warnings are allowed (`-Werror` and `WarningsAsErrors: '*'`).

```bash
# Primary verification (ASan/UBSan + clang-tidy + ctest)
cmake --workflow --preset debug

# Production build check (O2 + signed integer overflow trap + clang-tidy)
cmake --workflow --preset release

# Maximum performance build (O3 + LTO + -march=native)
cmake --workflow --preset maxperf
```

## Hard Coding Rules

Violating these rules will fail compilation or `clang-tidy`:

- **No exceptions or RTTI**: Compiled with `-fno-exceptions -fno-rtti`. Return `std::expected<T, E>` for fallible operations.
- **No recursion**: Direct and indirect recursion are banned (`misc-no-recursion`).
- **Bounded loops only**: Prefer bounded `for` loops with explicit upper limits over unbounded `while` loops.
- **Function limits**:
  - Max 70 lines per function
  - Max 5 parameters per function
  - Max nesting depth of 4
  - Max cognitive complexity of 15
- **Naming**: No single-letter variable, parameter, or loop counter names (e.g., use `index` instead of `i`).
- **Braces & control flow**: Always wrap `if`, `for`, and `while` bodies in `{}`. Keep conditions simple and explicit.
- **Type safety**: No C-style casts (`-Wold-style-cast`), no implicit narrowing or sign conversions (`-Wconversion -Wsign-conversion`), no variable shadowing (`-Wshadow`).
- **Assertions**: Assert preconditions, postconditions, and invariants aggressively. Crash (`std::abort()`) rather than continuing with a broken invariant.

## Memory & Hot-Path Rules

- **Static allocation phase**: All heap allocations must happen during startup (after argument validation, sized from `--samples` / channels / `--max-bytes`, SPEC REQ-ARCH-06). Once `atk::core::seal_allocator()` is called, any call to `operator new` will immediately `std::abort()`.
- **Zero allocation on hot paths**:
  - Pre-allocate (`reserve()`) all buffers/vectors at startup, or use fixed-capacity containers (custom ring buffers).
  - Avoid `std::string` mutations that exceed SSO, `std::make_unique`, `std::make_shared`, and `std::function` on hot paths.
- **No `iostream`**: Never use `std::cout` or `std::cerr` (they may allocate and lock). Use `std::fputs`/`std::fwrite`.
- **Prefer cache-friendly containers**: Avoid `std::list` and `std::unordered_map`. Use contiguous storage (`std::vector`, `std::array`).
- **Dependencies**: libusb-1.0 is the only external dependency (SPEC REQ-ARCH-03). Any other library must build with `-fno-exceptions` and be registered in SPEC and `THIRD_PARTY_NOTICES.md` first.

## Git & Commit Style

Use Conventional Commits with a body explaining **what** changed and **why**:

```text
<type>(<scope>): <short description>

<body explaining the motivation and impact>
```

Allowed types: `feat`, `fix`, `perf`, `refactor`, `test`, `docs`, `chore`, `ci`, `build`.
