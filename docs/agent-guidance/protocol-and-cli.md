# Protocol and CLI contracts

Read before changing protocol, device interaction, CLI behavior, or their tests.

- [SPEC](../SPEC.md) defines requirements, CLI/JSON contracts, and exit codes.
  [DL16_PROTOCOL](../DL16_PROTOCOL.md) takes precedence over SPEC §4 for protocol
  details.
- Every protocol constant in `src/proto/` must trace to a line in DL16_PROTOCOL.
  Unresolved `[HIL-VERIFY]` values belong only in `src/proto/provisional.hpp`.
- With `--json`, stdout carries exactly one JSON object; all other output goes to
  stderr.
- Exit codes come only from `atk::cli::ExitCode` in
  [exit_code.hpp](../../src/cli/exit_code.hpp) (SPEC §5.1).
