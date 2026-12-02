# Memory and dependencies

Read before writing or reviewing C++ code, or changing dependencies.

- Pre-allocate capture buffers (per-channel bit buffers, USB transfer pool, fixed
  1 MiB transpose chunk buffer; no full-size `u16` RAM buffer) after argument
  validation ([SPEC REQ-ARCH-06](../SPEC.md)). Wrap the capture hot path
  (`[CONFIGURE]` through `[READOUT]`/`[STREAMING]`) in `SealGuard`
  (`seal_allocator()` / `unseal_allocator()`); while sealed, any `operator new`
  aborts.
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
