# `compiler-reference/` — FROZEN LEGACY BRIDGE

> **This directory is frozen. It is not a development target.**
>
> Language work goes to [`../compiler/`](../compiler/), which is the primary implementation.
> Changes here are exceptional seed/oracle repairs and should be reviewed as such.

This is the compiler written in Swift. In the current bridge release it is kept for three reasons:

1. **Reference oracle** — the differential gate compiles every test case under both compilers and
   requires them to agree on accept/reject, program output, exit code, and diagnostic text. That
   cross-check catches one-sided drift even when both suites are green.
2. **Build seed** — it builds `bin/compiler/koralc` (and the shared test runner) from source.
   A fresh clone has no compiler; this is how you get the first one.
3. **Backup** — if the self-hosting chain breaks, this is the compiler that still works.

## When you may touch it

Only to keep the oracle honest — for example when `compiler/` deliberately changes language
behaviour and this reference must follow so the two can keep being compared. Ordinary language
work does **not** come here.

It is not a permanent requirement. The target is a pinned Koral release as stage0, with this
directory archived and removed after the stage0, oracle-migration and release gates pass. It is not
deleted now because the repo does not yet publish a checksummed stage0, and a self-host fixed point
alone proves stability under a compiler's own output, not semantic correctness.

## Build it

```bash
swift build -c release --package-path compiler-reference   # from the repo root
# -> compiler-reference/.build/release/koralc
```

Use **release** for anything repeated — the debug build is ~6x slower at generating C.

## Trust boundary

The oracle and the test harness are built by **this** compiler, never by the implementation under
test. If the compiler under test built the harness, a codegen defect in it would corrupt the very
thing meant to catch it.

## See also

- [`../docs/implementation/developer-guide.md`](../docs/implementation/developer-guide.md) — *Compiler roles* and the trust boundary
- [`../tests/README.md`](../tests/README.md) — the differential oracle contract
- [`../docs/implementation/bootstrap-productization.md`](../docs/implementation/bootstrap-productization.md) — why this
  split exists, how the stage0 transition works, and when the legacy implementation may be removed
