# AGENTS.md

Strict, performance-first C++23 project inspired by TigerStyle (Vulcan).
Priority order: **Safety > Performance > Developer Experience**.

## Build & Verification

Always verify changes with the `debug` preset before finishing a task. Zero warnings are allowed (`-Werror` and `WarningsAsErrors: '*'`).

```bash
# Primary verification (ASan/UBSan + clang-tidy)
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

- **Static allocation phase**: All heap allocations must happen during startup. Once `vulcan_cpp::seal_allocator()` is called, any call to `operator new` will immediately `std::abort()`.
- **Zero allocation on hot paths**:
  - Pre-allocate (`reserve()`) all buffers/vectors at startup, or use fixed-capacity containers (e.g., ETL / custom ring buffers).
  - Avoid `std::string` mutations that exceed SSO, `std::make_unique`, `std::make_shared`, and `std::function` on hot paths.
- **No `iostream`**: Never use `std::cout` or `std::cerr` (they may allocate and lock). Use `std::fputs`/`std::puts` for fatal errors or a lock-free async logger (e.g., Quill).
- **Prefer cache-friendly containers**: Avoid `std::list` and `std::unordered_map`. Use contiguous storage (`std::vector`, `std::array`) or flat hash maps (`absl::flat_hash_map` / `ankerl::unordered_dense`).

## Git & Commit Style

Use Conventional Commits with a body explaining **what** changed and **why**:

```text
<type>(<scope>): <short description>

<body explaining the motivation and impact>
```

Allowed types: `feat`, `fix`, `perf`, `refactor`, `test`, `docs`, `chore`, `ci`, `build`.
