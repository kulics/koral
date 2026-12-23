# `compiler/` — the primary compiler implementation

This is the compiler written in Koral. **It is the implementation under development**: every
functional change to the language lands here first.

The compiler already builds itself to a stable fixed point, but no compiler can build itself from
nothing. The current clean-start root is the frozen Swift compiler in `../compiler-reference/`; it
builds `bin/compiler/koralc` from these sources. The target is to replace that bridge with a pinned,
checksummed release of Koral itself, then retire the Swift implementation. An arbitrary local
`bin/compiler/koralc` is not a valid stage0.

## Build it

```bash
# the seed (once, or after it changes)
cd ../compiler-reference && swift build -c release && cd ..

# this implementation, built BY the seed
../compiler-reference/.build/release/koralc build \
  --package-config koral.json --target-module koralc --release -o ../bin/compiler
```

The self-hosting compiler is intentionally release-built because the generated compiler runs the
full frontend several times during bootstrap. Set `KORAL_PROFILE_PHASES=1` to print type-check,
monomorphization, MIR, codegen and C-compilation timings from either compiler implementation.

Builds cache runtime and generated-module C object files by content, compiler ABI, clang identity,
SDK, host and optimization flags. Generated units include their module and common headers in the
key, and cache misses compile in parallel. The seed and self-hosting compilers share the default
per-user cache; set `KORAL_CACHE_DIR` to relocate it or `KORAL_DISABLE_CACHE=1` for a cache-free
diagnostic build.

Large programs emit stable module-hash C/header translation units directly and compile them in
parallel; the compiler never first writes a monolithic generated C amalgamation. POSIX optimized
builds link those units with ThinLTO so cross-TU inlining is retained; small programs stay in one
translation unit. Set `KORAL_DISABLE_MULTI_TU=1` to force the single-unit path while diagnosing a
C compiler or linker issue. `KORAL_MULTI_TU_THRESHOLD` can temporarily override the 1MB diagnostic
threshold for benchmarks; non-positive or invalid values retain the default.

See [`../docs/implementation/bootstrap-productization.md`](../docs/implementation/bootstrap-productization.md)
for the stage0 manifest, release, compatibility and deletion gates. Until the bridge release is
published, the commands below remain the supported path.

**Trust boundary:** the test harness is also built by the seed, never by this implementation. If
the compiler under test built the thing meant to test it, a codegen defect here would corrupt the
oracle. A self-built next-stage binary is likewise never the default test harness — that path is
reserved for explicit self-hosting validation.

> The runner's `--compiler bootstrap` kind and `--bootstrap-koralc` flag mean **this**
> implementation (the self-hosting one, `bin/compiler/koralc`). The flag names predate the
> directory names and are stable API — see *Compiler roles* in the developer guide.

## Gate it

The primary suite gate is this implementation:

```bash
../bin/compiler-test-runner/compiler_runner --compiler bootstrap --bootstrap-koralc ../bin/compiler/koralc -j=8
```

Self-hosting validation (stage2/3 fixed point, dangling-call scan) and the cross-compiler
differential gate live in [`../docs/implementation/developer-guide.md`](../docs/implementation/developer-guide.md) and
[`../tests/README.md`](../tests/README.md).
