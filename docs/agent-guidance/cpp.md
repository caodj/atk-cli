# C++ conventions

Read before writing or reviewing C++ code.
Compiler and clang-tidy checks enforce only part of these rules; review the rest
manually. See [CMakeLists.txt](../../CMakeLists.txt),
[.clang-tidy](../../.clang-tidy), and [.clang-format](../../.clang-format).

- No exceptions or RTTI (`-fno-exceptions -fno-rtti`). Return `std::expected<T, E>`
  for fallible operations.
- No direct or indirect recursion (`misc-no-recursion`).
- Use bounded loops with explicit upper limits; prefer `for` loops.
- Functions: at most 70 lines, 5 parameters, nesting depth 4, and cognitive
  complexity 15.
- No single-letter variable, parameter, or loop-counter names; use `index`, not `i`.
- Always wrap `if`, `for`, and `while` bodies in braces.
- No C-style casts, implicit narrowing or sign conversions, or variable shadowing
  (`-Wold-style-cast`, `-Wconversion`, `-Wsign-conversion`, `-Wshadow`).
- Assert preconditions, postconditions, and invariants. Call `std::abort()` rather
  than continuing with a broken invariant.
