# Koral tests

Koral tests are declared with `#test` and run with either the package tool or the
compiler:

```bash
koral test
koralc test --package-config koral.json --target-module my_app
koralc test tests/example_test.koral --std-config std/koral.json
```

## Write a test

```koral
using "std/testing" { ... };

#test let adds_numbers(t: Test): Result[Void] = {
    let _ = t;
    #expect(1 + 1 == 2) or return;
    #expect("koral".count() == 5, message = "wrong length") or return;
    return pass();
};
```

A test function has exactly one `Test` parameter and returns `Result[Void]`.
`#expect` returns a result, so propagate it with `or return` (or handle it
explicitly). A failed comparison reports both operand values after evaluating
each operand once:

```text
FAIL my_app/adds_numbers: test/math.koral:6:5: wrong value
  left: 1
  right: 2
```

Use `return fail("reason");` for a non-assertion failure, `return skip("reason");`
to skip a test, and `t.log(...)` for buffered diagnostic output. Subtests run
through `t.run(...)`; cleanup actions registered with `t.cleanup(...)` run in
LIFO order on a normal return.

Code imported only by test builds can live in:

```koral
#if test then {
    using "std/testing" { Test };
};
```

Production builds remove `#test` declarations and select the non-test
`#if test` branch, when present.

For a package, reserve manifest module key `"test"` for the conventional test
target. When that key exists, a plain `koral test` selects
`<package>/test`; `--module` remains available for an explicit override or for
packages whose tests are merged into the main module.

## Module working directory

Each test process starts with the target module's entry directory as its working
directory. A package module can therefore open package-relative files directly;
a bare test file uses the directory containing that file.

## Options

`koral test` and `koralc test` share:

| Option | Meaning |
|---|---|
| `--module <name>` | Select a module (package CLI) |
| `--target-module <name>` | Select a module (`koralc`; `--module` is an alias) |
| `--filter <text>` | Run names containing `text` |
| `--list` | List discovered names without compiling a test executable |
| `--verbose` | Show passes, skips, and buffered logs |
| `--isolate` | Run each top-level test in its own process |

Tests run in one process by default. A test panic therefore terminates the run
immediately and is not handled by the runner. Add `--isolate` when complete
reporting after a panic is more important:

```bash
koral test --isolate
```

Subtests always run in their parent top-level test process.

## Exit codes

| Code | Meaning |
|---:|---|
| 0 | All selected tests passed or were skipped |
| 1 | A test failed or panicked |
| 2 | The CLI, setup, or compilation failed |

The public `std/testing` signatures are in
[`docs/api/std/modules/testing/index.html`](../api/std/modules/testing/index.html).
