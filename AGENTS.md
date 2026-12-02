# AGENTS.md

`atk-cli` is a headless C++23 CLI for the ALIENTEK ATK-DL16 logic analyzer, built for AI agents.

- Priority: **Safety > Performance > Developer Experience**.
- Project contracts take precedence over existing implementation: follow
  [SPEC](docs/SPEC.md) for requirements and [DL16_PROTOCOL](docs/DL16_PROTOCOL.md)
  for protocol details (it overrides SPEC §4). Report implementation deviations.
- Work on **one gate per session**; do not start the next gate until the previous
  one is fully checked off in SPEC §8.
- `reference/atk-logic/` is untracked, read-only upstream source. Never build or
  modify it; see [README](README.md) for cloning instructions.
- Never send bootloader, firmware-update, or MCU-restart opcodes (`0x80`,
  `0x82`–`0x86`), including in tests (SPEC REQ-PROTO-07).

## Build and verification

Build tooling: CMake + Ninja; no language package manager.
Code or build changes require the `debug` workflow before delivery. Documentation
and comment-only changes require content, link, and whitespace checks only.

```bash
cmake --workflow --preset debug    # ASan/UBSan + clang-tidy + ctest
cmake --workflow --preset release  # O2 + signed-overflow trap + clang-tidy + ctest
cmake --workflow --preset maxperf  # O3 + native instructions + optional LTO + ctest
```

## Read when relevant

Read the linked guidance before the corresponding work; unrelated files need not
be loaded.

| Task | Guidance |
| --- | --- |
| Use atk-cli as a tool (install, wire, capture, analyze, decode, exit-code recovery) | [Agent cheatsheet](docs/AGENT_CHEATSHEET.md) |
| Locate implementation work or change module boundaries | [Architecture](docs/agent-guidance/architecture.md) |
| Write or review C++ | [C++ conventions](docs/agent-guidance/cpp.md) and [Memory](docs/agent-guidance/memory-and-dependencies.md) |
| Change dependencies | [Memory and dependencies](docs/agent-guidance/memory-and-dependencies.md) |
| Change protocol, device interaction, CLI behavior, or their tests | [Protocol and CLI](docs/agent-guidance/protocol-and-cli.md) |
| Select checks or hand off changes | [Verification](docs/agent-guidance/verification.md) |
| Create commits | [Git workflow](docs/agent-guidance/git.md) |
