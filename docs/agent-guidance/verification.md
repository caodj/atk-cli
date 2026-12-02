# Verification

Read when selecting checks or handing off changes.

- Documentation and comment-only changes: check content, local Markdown links,
  and whitespace. A build is not required.
- Code or build changes: run `cmake --workflow --preset debug` before delivery.
  It configures, builds with ASan/UBSan and clang-tidy, and runs ctest.
- Use the `release` workflow when validating production behavior (O2,
  signed-integer-overflow trap, clang-tidy, and ctest).
- Use the `maxperf` workflow when validating the performance build (O3,
  `-march=native`, LTO when supported, and ctest; build-time clang-tidy is disabled).
- Compiler and clang-tidy warnings are errors (`-Werror` and
  `WarningsAsErrors: '*'`).

Commands are listed in [AGENTS.md](../../AGENTS.md); their configuration lives in
[CMakePresets.json](../../CMakePresets.json) and
[CMakeLists.txt](../../CMakeLists.txt).
