# Memory and dependencies

Read before writing or reviewing C++ code, or changing dependencies.

- Allocate all heap memory during startup, after argument validation. Size buffers
  from `--samples`, channels, and `--max-bytes` ([SPEC REQ-ARCH-06](../SPEC.md)).
  After `atk::core::seal_allocator()`, any call to `operator new` aborts.
- Hot paths must allocate no heap memory. Reserve buffers and vectors at startup,
  or use fixed-capacity containers such as custom ring buffers.
- Avoid string mutations exceeding SSO, `std::make_unique`, `std::make_shared`, and
  `std::function` on hot paths.
- No `iostream`, `std::cout`, or `std::cerr`; they may allocate and lock. Use
  `std::fputs` / `std::fwrite`.
- Prefer contiguous storage (`std::vector`, `std::array`) over `std::list` and
  `std::unordered_map`.
- libusb-1.0 is the only currently permitted external dependency
  ([SPEC REQ-ARCH-03](../SPEC.md)). Before adding another library, register it in
  SPEC and [THIRD_PARTY_NOTICES.md](../../THIRD_PARTY_NOTICES.md), and ensure it
  builds with `-fno-exceptions`.
