# Layout and layer responsibilities

Read before locating implementation work or changing module boundaries.
This is the target layout from [SPEC §3](../SPEC.md); some directories are planned
for later gates and do not exist yet. Check the working tree for current files.

```text
src/core/      cross-layer infrastructure (alloc_guard: SealGuard; sys_posix: signals + fsync)
src/proto/     [L1] pure in-memory protocol codec (no libusb / fs / clock)      — Gate 1
src/hal/       [L2] Transport interface: usb (libusb-1.0) + replay              — Gate 1
src/capture/   [L3] buffer/stream state machines; link (handshake/IO); device_ops (list/pwm/reset) — Gate 1/2/3
src/storage/   [L4] .bin + .meta.json, VCD/.sr export                           — Gate 1/3
src/analyze/   [L5] stats / inspect                                             — Gate 1
src/cli/       [L6] arg parsing, JSON output, exit codes (exit_code.hpp)
src/main.cpp   entry point
tests/unit/    offline unit tests (one executable per test, check.hpp asserts)
tests/replay/  recorded-USB-frame fixtures
tests/sigrok/  sigrok-cli roundtrip/decode integration tests & waveform generator — Gate 3
tests/quickref/ agent cheatsheet example runner & synthetic fixture generator (offline in ctest)
tests/hil/     real-hardware scripts                                           — Gate 2
packaging/     udev rule
```

Replay fixture collection is described in
[fixtures/README.md](../../tests/replay/fixtures/README.md).
