# Standard-library capability tests

This directory is the single public-behavior suite for the standard library.
`main.koral` is the only test entry point; module-oriented files below it are
merged in test mode.

- Keep pure API contracts and cross-module behavior here.
- Use one file per coherent module area, normally with 5–20 `#test` cases.
- Keep compiler diagnostics, lowering, ABI, allocator, and stress pins in
  `tests/compiler-cases`.
- Use `t.temp_dir()` for filesystem fixtures and `timeout = ...` for blocking
  operations.
- Keep expected panic messages in the test declaration and end any terminating
  test path with `return never();`.
