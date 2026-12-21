# Koral tests

Koral tests are declared with `#test()` and run with either the package tool or the
compiler:

```bash
koral test
koralc test --package-config koral.json --target-module my_app
koralc test tests/example_test.koral --std-config std/koral.json
```

## Write a test

```koral
using "std/testing" { ... };

#test()
let adds_numbers(t: Test): Result[Void] = {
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

## Termination and timeout expectations

Use declaration metadata when the expected result is a process termination:

```koral
#test(expect_panic = "index out of bounds")
let bounds(t: Test): Result[Void] = {
    let _ = t;
    let value = list[0];
    return never();
};

#test(expect_exit = 23)
let exits_with_status(t: Test): Result[Void] = {
    run_command();
    return never();
};

#test(timeout = 5s)
let bounded_operation(t: Test): Result[Void] = {
    blocking_operation() or return;
    return pass();
};
```

`expect_panic` is always paired with a non-empty string literal. The actual
panic message must contain that string. `expect_exit` accepts an integer
literal in `0..255`; the child must call `exit` explicitly, so `expect_exit =
0` is distinct from a normal passing test.

These declaration options are compile-time literals. `expect_panic` and
`expect_exit` are mutually exclusive. A timeout accepts a Koral duration
literal (`ns`, `us`, `ms`, or `s`) and applies to the complete top-level test,
including cleanup.

Termination and positive-timeout tests are automatically run in child
processes. If execution unexpectedly reaches `never()`, it returns a normal
`TestUnreachable` failure instead of changing control-flow analysis or
requiring a special `#test` return rule. Consequently, missing a `return` is
still an ordinary compiler error.

Code imported only by test builds can live in:

```koral
#if test then {
    using "std/testing" { Test };
};
```

Production builds remove `#test(...)` declarations and select the non-test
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
| `--exact` | Make `--filter` match the complete test name |
| `--skip <text>` | Exclude names containing `text`; repeat for multiple patterns |
| `--list` | List discovered names without compiling a test executable |
| `--verbose` | Show passes, skips, and buffered logs |
| `--isolate` | Run each top-level test in its own process |

Tests without termination expectations or a timeout run in one process by
default. An unexpected test panic therefore terminates that shared run
immediately. `--isolate` makes every top-level test use a separate process:

```bash
koral test --isolate
```

Selection options compose: `--exact` changes only `--filter`, while each
`--skip` removes matches after filtering. They also apply to `--list`.

Subtests always run in their parent top-level test process.
Expected panic and exit tests remain parent-observed and do not make panic or
exit catchable inside Koral code. A timed-out test is reported as a failure and
the remaining isolated tests continue.

## Exit codes

| Code | Meaning |
|---:|---|
| 0 | All selected tests passed or were skipped |
| 1 | A test failed, panicked, exited unexpectedly, or timed out |
| 2 | The CLI, setup, or compilation failed |

The public `std/testing` signatures are in
[`docs/api/std/modules/testing/index.html`](../api/std/modules/testing/index.html).
