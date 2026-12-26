# Koral Compiler Developer Guide

## Quick Start

### Repository Structure

At repository root:

- `compiler/` — **the primary compiler implementation** (`koralc`), written in Koral and self-hosting.
  This is what you develop.
- `compiler-reference/` — the **frozen legacy** Swift compiler (`koralc`): the current
  bootstrap seed, reference oracle, and recovery path. Not a development target — see
  "Compiler roles" below. Its removal is tracked, but not complete.
- `std/` — standard library sources and runtime C files
- `tests/` — shared integration cases (`compiler-cases/`) and the shared Koral test runner (`compiler-runner/`)
- `toolchain/` — `koral` build tool, `koralc/syntax` shared parser/printer package, `koralfmt` formatter, `doc` std API doc generator, VS Code extension
- `samples/` — sample programs
- `docs/` — documentation, split by audience into `guide/` (language reference + normative grammar),
  `api/` (generated std API), `design/` (design decisions), `implementation/` (this guide + records).
  Start at `docs/README.md`.

### Native prerequisites

- Building the bridge compiler still needs Swift, `clang`, Git, and the platform C runtime
  toolchain.
- On Linux, importing `std/url` links the runtime soname `libidn2.so.0` explicitly. Installing a
  distribution's `libidn2` development package is not required: the Koral C shim carries its
  small stable ABI declaration and contains no `idn2.h` dependency.
- Linux `std/tls` needs OpenSSL headers plus linker/runtime libraries (`libssl` and `libcrypto`,
  typically `libssl-dev`); macOS and Windows use their platform-native TLS stacks.

### Compiler roles

There are two compiler implementations and they are not equal.

- **`compiler/` is the implementation under development.** Every functional change lands here first.
  It is written in Koral and self-hosts; it builds to `bin/compiler/koralc`.
- **`compiler-reference/` is frozen.** During the bridge release it is kept as three things at once:
  1. the **reference oracle** — the differential gate compiles every case under both compilers and
     requires them to agree, so one-sided drift is caught even when both suites are green;
  2. the **build seed** — it is what builds `bin/compiler` (and the test runner) from source;
  3. a **backup** — if the self-hosting chain breaks, this is the compiler that still works.

Do not delete it from the current tree yet. A self-host fixed point already proves that `compiler/`
is stable under its own output, but the repo still lacks a published, checksummed Koral stage0 and
the stronger oracle duties have not all moved elsewhere. Deleting the Swift implementation before
those gates are in place would trade the strongest cross-check for a fixed point that only proves
the compiler is *stable under its own output*, not that it is *right*.

The end state is different: a pinned previous Koral release becomes stage0, Swift stops being a build
dependency, and `compiler-reference/` is archived and removed after the oracle migration has passed
the release gates. The exact sequence, industry comparison, and deletion checklist live in
[`bootstrap-productization.md`](bootstrap-productization.md).

**Why the oracle is shaped this way** (operational contract: [`../../tests/README.md`](../../tests/README.md)):

- The two compilers must agree **in order of how damning the disagreement is**: accept/reject, then
  exact stdout and exit code, then verbatim diagnostic text. Layer 2 is *exact* rather than a
  subsequence match because two compilers can both satisfy "output contains X then Y" and still
  print entirely different things in between.
- **Generated artifacts are deliberately not compared.** The two compilers stamp `DefId`s into C
  symbol names under different numbering rules, so a textual diff of the generated C would be pure
  noise. Behaviour is the contract; the C text is not.

**When you may touch `compiler-reference/`:** only to keep the oracle honest — for example when the
primary implementation deliberately changes language behaviour and the frozen reference must follow
so the two can keep being compared. Ordinary language work does **not** go there. A change to
`compiler-reference/` is exceptional and should be reviewed as such.

> **Naming note.** The test runner's CLI predates these directory names and keeps them: the
> `--compiler bootstrap` kind and the `--bootstrap-koralc <path>` flag mean **the self-hosting
> compiler built from `compiler/`** (`bin/compiler/koralc`), and `--compiler swift` /
> `--swift-koralc` mean the frozen seed in `compiler-reference/`. The flag names describe the
> implementation language and are stable API; the directories above are the source of truth for
> where the code lives.
>
> During the retirement bridge, keep those flags as compatibility aliases. The post-cutover runner
> should expose implementation-independent names such as `stage0`, `current`, and
> `compat-diff`; renaming the modes and changing the build graph belong in separate changes.

### Bootstrap retirement work order

The source-only self-host check is already working. The remaining work is productization, not another
parser or codegen rewrite. Complete it in this order:

1. **Publish a bridge release.** Its self-hosted stage2 must reach the stage2/3 generated-C fixed
   point and pass the full verification chain. Publish checksummed, signed native host artifacts.
2. **Introduce a pinned stage0 resolver.** Add a manifest with release/tag, source commit, platform,
   URL, size, SHA-256 and provenance. A downloader must reject mismatches and must not silently
   fall back to `PATH`, the local ignored `bin/compiler/koralc`, or a floating `latest`.
3. **Run old and new bootstrap paths in parallel.** In this transition, stage0 Koral and the Swift
   oracle build separate stage1 compilers; their suites and compatibility outputs must agree.
4. **Switch the default.** Change `scripts/verify.sh`, `toolchain/koral/cmd_build.koral`, runner
   terminology and docs to use the pinned stage0. The stage0-built runner remains the trust boundary.
5. **Retire Swift after the release gates.** Remove `compiler-reference/`, SwiftPM-specific discovery,
   `swift` runner modes, and Swift-only docs only after two clean release / full-bootstrap cycles.

Keep compiler-source syntax within the currently pinned stage0 subset. A language change that the old
stage0 cannot parse needs a bridge release first; only advance the stage0 pin after that bridge has
been independently published. Runtime / metadata format changes follow the same two-step
reader/writer rule rather than changing the format and the seed in one commit.

The code and build surfaces affected by the cutover are:

- `scripts/verify.sh` — stage0 resolution and stage0→1→2→3 order;
- `toolchain/koral/cmd_build.koral` — remove `compiler-reference` discovery and use the verified cache;
- `tests/compiler-runner/` — implementation-independent compiler labels and a stage0/current
  compatibility comparison;
- `compiler/koralc/driver/run.koral` — treat `clang` as an explicit dependency instead of relying on
  a Swift toolchain as a way to find it;
- release / CI configuration — native stage0 artifacts, checksum, provenance, and a clean
  reproducibility job;
- `compiler-reference/` and all references to it — archive/remove only at the final retirement gate.

### Native release contract

Release only the native `koralc` plus the tracked `std/`, LICENSE and install instructions. The
generated per-module C/H set is an internal fixed-point / debugging artifact; do not publish it,
check it in, or make it a stage0 fallback. A failed native-stage0 download must fail closed, not
switch to generated C or an arbitrary compiler from `PATH`.

The archive is extracted and exercised outside the checkout with no repository `KORAL_HOME`.
The binary must bind `std/` and the C runtime to its colocated package even when a stale override is
present. `--std-config` is the explicit alternate-root mechanism and must also select the runtime
from that same manifest root. The binary must expose its version, pass the full verification chain,
contain only expected system-library dependencies, and have an independently verifiable checksum
committed to the stage0 pin. See the exact package layout and preflight gate in
[`bootstrap-productization.md`](bootstrap-productization.md).

Run [`../../scripts/package-release.sh`](../../scripts/package-release.sh) against the self-hosted
stage2 binary for the current host. The script refuses dirty or untagged input unless a dry-run flag
is explicitly supplied and smoke-tests the archive after extraction. Supported release targets
are `macos-aarch64`, `linux-x86_64`, `linux-aarch64`, and `windows-x86_64`; the requested target must match the host.

The tag-triggered [native release workflow](../../.github/workflows/release.yml) is the
authoritative release entry. Branch pushes and `workflow_dispatch` cannot publish. Build jobs have
read-only repository contents, checkout does not persist credentials, and first-party actions are
pinned to commit SHAs. The workflow cleanly builds stage1, runs the primary 1482-case gate, checks
the stage2/3 fixed point and zero-RC list pin, rebuilds the native archive from stage2, then
independently checks the exact nine-file matrix, archive hashes, native formats, provenance and every
packaged tracked `std/` byte against the tagged commit.

Only the publish job gets `contents: write`. It creates a missing Release once; an existing Release
causes the job to fail. Do not add `--clobber`, cross-run artifact reuse, or a retry branch to this
workflow. If a tagged run fails after the tag exists, rerun that same GitHub Actions run; if source or
release tooling changes, publish a new patch tag instead of replacing immutable assets.
The heavier differential, 10k-network, sanitizer and std-capability matrix remains a separate
pre-release gate rather than one hosted-runner serial chain.

Repository administration is part of the trust boundary: protect the SemVer tag pattern
`v[0-9]+.[0-9]+.[0-9]+` against unauthorized creation, movement and deletion, and restrict
Release-tag creation to maintainers. The job additionally rejects leading-zero or otherwise
non-strict `vX.Y.Z` input. A workflow cannot repair a repository ruleset that lets an untrusted actor
replace the tag before the run starts.

### Build the Compiler

`compiler/` is the implementation you build and use day to day. The self-host rounds already
converge, but a clean checkout still needs a compiler to start: today that is the **frozen Swift
seed** (`compiler-reference/`), so the commands below are the current bridge path. Never substitute
an arbitrary ignored `bin/compiler/koralc` for a reproducible stage0; the pinned-release path is
the planned replacement and is not implemented yet.

Both compilers have a **debug** and a **release** build mode. **Use release for running
tests and for any repeated compilation work**; drop to debug only when you need to step
through the compiler itself.

The frozen seed is built with SwiftPM's two configurations:

```bash
cd compiler-reference

# debug   — unoptimized, for debugging the compiler itself
swift build -c debug       # -> compiler-reference/.build/debug/koralc

# release — optimized, for running tests and compiling anything large
swift build -c release     # -> compiler-reference/.build/release/koralc
```

The debug binary is roughly **6x slower** at generating C for a large package and **3.7x
slower** end-to-end than the release one, so the choice is not cosmetic. Measured on
`compiler/koral.toml`:

| seed build | `emit-c` | `build` (codegen + clang) |
|---|---|---|
| `swift build -c debug` | 264.6 s | 303.1 s |
| `swift build -c release` | 42.9 s | 81.9 s |

Binaries produced from generated C have their own mode, selected by `koralc` flags that
control the clang optimization level (`--debug` / `--release` / `--optimize <level>`,
default `-O1`):

```bash
koralc build app.koral -o out --debug     # clang -O0 -g  (unoptimized, debuggable)
koralc build app.koral -o out             # clang -O1     (default, unchanged behaviour)
koralc build app.koral -o out --release   # clang -O3     (optimized)
koralc build app.koral -o out --optimize 3
```

### Run Tests

The whole verification chain -- seed build and self-check, stage1 build,
self-host fixed point, fixed-point differential oracle, samples, runtime and
toolchain gates -- is one script:

```bash
bash scripts/verify.sh
```

It runs on macOS, Linux and Windows (Git Bash) and is the one entry point for
"does this tree pass". Work files land in `.verify-work/`, not `/tmp`.

For focused debugging, run the suite directly against `bin/compiler/koralc`.
Build the seed and compiler once, then run it:

```bash
cd compiler-reference && swift build -c release && cd ..
compiler-reference/.build/release/koralc build --package-config compiler/koral.toml --target-module koralc --release -o bin/compiler
compiler-reference/.build/release/koralc build --package-config tests/compiler-runner/koral.toml --target-module compiler_runner -o bin/compiler-test-runner
./bin/compiler-test-runner/compiler_runner --compiler bootstrap --bootstrap-koralc bin/compiler/koralc -j=8
```

To debug a failing case, rebuild the seed with `swift build -c debug` and point
`--swift-koralc` at `compiler-reference/.build/debug/koralc` instead. Add `--filter <name>` to
run a single case, and `--verbose` to see the exact compiler command line.

### Run Shared Test Runner

The shared integration test runner is implemented in Koral under `tests/compiler-runner/`.
It defaults to `--compiler bootstrap` — the implementation under development. `--compiler swift`
targets the frozen seed, `--compiler differential` runs both against each other, and
`--compiler custom` takes any binary via `--compiler-bin`.

Important trust boundary:

- **The oracle and the test harness are built by the frozen reference, never by the implementation under test.** Use the seed `koralc` to build both `bin/compiler/koralc` and the test runner executable. If the compiler under test built the harness, a codegen defect in it would corrupt the very thing meant to catch it.
- Run the seed-built runner against the seed-built `bin/compiler/koralc`.
- Do not rebuild the compiler with itself and then use that next-stage binary as the default test harness; that path is reserved for explicit self-hosting validation and is not assumed stable.

```bash
# 1) Build the frozen seed (only when it changed or is missing) — see "Build the Compiler"
cd compiler-reference
swift build -c release
cd ..

# 2) Build the compiler and the test runner WITH THE SEED (trust boundary above)
compiler-reference/.build/release/koralc build --package-config compiler/koral.toml --target-module koralc --release -o bin/compiler
compiler-reference/.build/release/koralc build --package-config tests/compiler-runner/koral.toml --target-module compiler_runner -o bin/compiler-test-runner

# 3) PRIMARY GATE — the suite against bin/compiler/koralc
./bin/compiler-test-runner/compiler_runner --compiler bootstrap --bootstrap-koralc bin/compiler/koralc -j=8

# 4) Seed self-check + the differential oracle (when the seed or cross-compiler agreement is in scope)
./bin/compiler-test-runner/compiler_runner --compiler swift --swift-koralc compiler-reference/.build/release/koralc -j=8
./bin/compiler-test-runner/compiler_runner --compiler differential --swift-koralc compiler-reference/.build/release/koralc --bootstrap-koralc bin/compiler/koralc -j=8
```

Common options:

- `--cases <dir>`: set test case root (default: `tests/compiler-cases`)
- `--compiler <kind>`: select `bootstrap`, `swift`, `custom`, or `differential` compiler mode (default: `bootstrap`)
- `--filter <substring>`: run only cases whose file name or relative path contains the substring
- `-j <N>` / `-j=<N>`: worker count for parallel case execution (default: `1`)
- `--timeout <sec>`: per-case timeout in seconds (default: `120`)
- `--memory-limit <MB>`: per-case RSS ceiling (default: `1024`)
- `--compiler-bin <path>`: explicit compiler executable path when `--compiler custom`
- `--bootstrap-koralc <path>`: explicit path of the self-hosting compiler (built from `compiler/`)
- `--swift-koralc <path>`: explicit Swift compiler executable path
- `--compare-diagnostics`: accepted for compatibility — diagnostic comparison is now always on (see below)
- `--report-file <path>`: write stable summary log (default: `tests/compiler-cases_output/_reports/latest-summary.log`)
- `--verbose`: print per-case command lines
- `-h`, `--help`: print usage

Examples:

```bash
# Run only hello-related cases
./bin/compiler-test-runner/compiler_runner --compiler bootstrap --bootstrap-koralc bin/compiler/koralc --filter hello

# Seed self-check — the frozen reference compiler
./bin/compiler-test-runner/compiler_runner --compiler swift --swift-koralc compiler-reference/.build/release/koralc -j=8

# Point to a custom compiler path
./bin/compiler-test-runner/compiler_runner --compiler custom --compiler-bin path/to/koralc -j=8
```

Current expectations syntax in case files:

- `// EXPECT: <substring>`: output line sequence must contain each substring in order
- `// EXPECT-EXACT: <line>`: normalized non-empty output must exactly match the listed lines
- `// EXPECT-UNORDERED: <substring>`: output must contain each substring, in any order
- `// EXPECT-ERROR: <substring>`: case must exit non-zero and contain each error substring in order
- `// EXIT: <code>`: require an explicit process exit code

Current runner exit codes:

- `0`: all matched cases passed
- `1`: one or more cases failed (assertion, timeout, or infra failure)
- `2`: CLI/configuration errors (e.g. invalid flags or missing compiler binary)

Case names with these prefixes are tagged for conflict grouping metadata:

- `sync_`
- `net_`
- `os_env_`

Windows notes:

- **Path canonical form is `/`**, on every platform. `Path.normalize()` unifies
  separators to `/` and resolves `.`/`..`; `Path.join` joins with `/`. The
  platform separator is produced only at the syscall boundary, inside
  `std/koral_runtime.c`. Both compilers render diagnostics in that form, so the
  differential oracle can require byte-identical text.
- `host_os().is_windows()` in `std/os` derives the answer from the target value
  runtime was compiled for, not from `OS` or any other environment variable --
  an env sniff returns "no" in a stripped environment and then `.exe` naming and
  PATH splitting both come out wrong.
- The default self-hosting compiler path is auto-selected as `bin/compiler/koralc.exe`. A compiler path written the POSIX way (`bin/compiler/koralc`, `compiler-reference/.build/release/koralc`) still resolves: the test runner tries the literal path, then `.exe`, then the SwiftPM target-triple directory.
- Both compilers resolve clang in this order: `KORAL_CLANG`, `clang` on PATH,
  the sibling clang next to a resolved `swift` / `swiftc`, then known platform
  locations. Set `KORAL_CLANG` to an absolute executable path for hermetic or
  stripped-PATH builds; an invalid override is an error, not a silent fallback.
- Output matching normalizes CRLF to LF before evaluating `EXPECT` comments.
- File and process APIs go through the wide Win32/CRT entry points
  (`_wsopen_s`, `_wstat64`, `CreateProcessW`, ...). Koral strings are UTF-8; the
  ANSI "A" APIs interpret bytes in the system codepage and silently resolve the
  wrong file for any non-ASCII path.
- `CreateProcessW` gets a real UTF-16 environment block when the caller passes
  one, and only then sets `CREATE_UNICODE_ENVIRONMENT`.

### Verification Discipline

规则三条，都是踩出来的。

**1. `scripts/verify.sh` 是固定顺序，step 1 挂了会让后面全暗。**

step 0 编 seed → step 1 seed EXPECT 自检 → step 2 seed→stage1 →
step 3 自举不动点与结构钉子 → step 4 seed/fixed-point differential →
runtime、samples、STD 与 toolchain 门。
`set -euo pipefail`，任何一步非零就停。所以「跑完 verify.sh」和「跑到了第几步」是两件事——
看绿结果先确认日志里跑到第几步，别把 step 1 的绿当成全绿。

stage1 只负责产生固定点，不再额外运行第二份 1482-case EXPECT suite；seed 已通过
EXPECT，随后 differential 又要求 fixed-point 输出和诊断与 seed 精确一致，所以这份
重复门不会增加独立语义证据。stage1/fixed-point 调试可以单独跑主套件：

```bash
compiler-reference/.build/release/koralc build --package-config compiler/koral.toml   --target-module koralc --release -o bin/compiler
bin/compiler-test-runner/compiler_runner --compiler bootstrap   --bootstrap-koralc bin/compiler/koralc --timeout 60 -j 4 --report-file .verify-work/gate.log
```

`--filter <substring>` 用于快速回环。最终仍要过一次全链。

**2. 回归测试必须做负向对照。**

新测试要证明**摘掉修复时它会红**，否则它只是带注释的期望输出。做法：临时把修复摘掉、
重编、跑该用例、确认失败，再还原。

反面教材（两个「回归测试」第一版都守不住）：

| 测试 | 为什么第一版是假的 |
|---|---|
| 泛型界限上的方法身份 | 写成了实例调用 `x.render()`；实际走的是另一条路，要写**静态**调用 `T.make()` |
| 继承需求的 vtable | receiver 写成了非泛型名义类型；声明形与实例形同名，bug 不显形，**必须是泛型实例** |

负向对照的症状要记进测试注释——它是「这条测试在守什么」的可验证陈述。

**3. Swift 与 Koral 必须镜像，两侧同时改。**

不能把任一侧当长期临时兼容层。改一侧时先看参照侧对应实现是什么形状；
照抄参照的机制（键形状、双 key、守卫位置）比自己发明一套更不容易偏。

**4. 机制钉与行为钉分居两层，谁也不能替谁。**

行为钉（双编译器套件 `tests/compiler-cases/`）管「算得对不对」——不变量是
**两编译器输出逐字一致**。机制钉管「优化还在不在、契约有没有漂」：ARC 计数
（`tests/runtime-cases/rc_counter_pin.koral`，verify.sh 的 "rc counter pins" 站）、
emitted-C 探针（weak_init_probe）、C 协议压测（runtime stress）——它们钉的是
实现侧事实，**按设计就与种子不同**（种子是语义裁判，不带 koralc 侧的 ARC 优化），
所以绝不能进套件：进了差分预言机会当场 `diverge_runtime`（踩过）。反向同理：
行为全绿挡不住「优化悄悄失效」——退回全复制时程序一个错都不报，只有计数钉会叫。

每个优化落地**必带一对钉**：正钉（精确计数：省了几对）+ 反钉（该动的不动：
用户 `Drop` 类型、外层 def 的循环、借用投影局部——ARC 三轮里的三个洞全是反面）。
钉子站的失败信息报**机制名**（`rc counter pin failed: alias pair elimination`），
红了直接指认哪个优化坏了，不让人从用例名猜。钉子站成本秒级，永驻 verify.sh，
不放可选工具——会漂走的钉子等于没有。

测试面**不进发布产物**：`__koral_rc_stats_*` 整块包在 `KORAL_RC_STATS` 里，普通
构建零痕迹（无分支、无全局量、无符号）；钉子站 emit-c 后用 `-DKORAL_RC_STATS`
单独编运行时链接（与 runtime-stress 站同姿势）。同站的 "release surface OK" 是
这块的反钉——普通构建的运行时对象里搜到任何 `__koral_rc_stats` 当场红。

配套：**一次一个子步骤，独立过验证再进下一步。** 想「在旧路径上再加 fallback」时先停下，
读 [`identity-matching-tracking.md`](identity-matching-tracking.md) §2 的硬性约束。

### Compile Koral Programs

Use the primary implementation (`bin/compiler/koralc`) unless you are specifically exercising the
seed:

```bash
# Build a manifest target module
bin/compiler/koralc build --package-config path/to/koral.toml --target-module app/main

# Type-check only
bin/compiler/koralc check --package-config path/to/koral.toml --target-module app/main

# Build and run
bin/compiler/koralc run --package-config path/to/koral.toml --target-module app/main

# Emit C only
bin/compiler/koralc emit-c --package-config path/to/koral.toml --target-module app/main -o output/

# Disable stdlib preload
bin/compiler/koralc build --package-config path/to/koral.toml --target-module app/main --no-std
```

The frozen seed is reached the same way, just with its own binary:

```bash
compiler-reference/.build/release/koralc build --package-config path/to/koral.toml --target-module app/main
# or, once the seed is built:  cd compiler-reference && swift run koralc build ...
```

Which `koralc` does `koral build` pick? — the Koral build tool (`toolchain/koral`) resolves the
compiler through `find_koralc()`, and **the primary implementation wins**. Under `$KORAL_HOME` it looks for, in order:
`bin/compiler/koralc`, `bin/compiler-clone`, `bin/compiler-new`, `bin/koralc`, `$KORAL_HOME/koralc`,
then — only as a last resort — the seed at `compiler-reference/.build/release/koralc` (or its
Windows triple dir), and finally `compiler-reference/.build/debug/koralc`. Only if none of those
exist does it fall back to `PATH`. So a fresh clone resolves to the seed until you build
`bin/compiler/koralc`, and to the primary implementation from then on.

CLI shape in current implementation:

- `koralc [version|build|check|run|emit-c|test] [--package-config <koral.toml> | <file.koral>] [--target-module <module>] [options]`
- If no command is given, the first argument must be an option such as `--package-config`.
- The default build target is the **main module** — TOML `[main]`, normalized internally to `"."`.
  There is no top-level `entry` key (it was removed); a manifest has `package`, `version`,
  `modules`, and optionally `dependencies`.

Output behavior:

- `check`: type-checks only; it does not run monomorphization, C generation, or clang
- `build`: writes executable and prints `Build successful: <path>`
- `run`: compiles and runs executable
- `emit-c`: writes `<basename>.c` to output directory and exits
- `build` and `run` use a temporary `.c` file that is cleaned up automatically

### Standard Library Resolution (`KORAL_HOME`)

Both compiler implementations resolve the default standard-library manifest in this order:

1. `std/koral.toml` relative to the running executable, walking upward to its bundle/repository
2. `KORAL_HOME/std/koral.toml`
3. `std/koral.toml` in the current directory or its two immediate parents

An installed release therefore uses its own colocated `std/` and runtime even if the shell points
`KORAL_HOME` elsewhere. `--std-config <path>` is an explicit per-invocation override; the selected
manifest's parent supplies both Koral std sources and all native runtime C units. Prefer
`--std-config` for a standalone binary copied away from its bundle; `KORAL_HOME` remains available
as a development fallback.

```bash
# macOS / Linux
export KORAL_HOME=/path/to/koral

# Windows PowerShell
$env:KORAL_HOME = "C:\path\to\koral"
```

Notes:

- If the driver cannot find std sources or `std/koral.toml`, it prints an error and exits.
- `KORAL_HOME` is a development fallback, not the normal installed-release configuration.
- `Driver.getStdLibPath()` is also used to add `std/` include path and `koral_runtime.c` to clang when available.

## Module System Rules That Commonly Drift

The module and import rules are the design's own; their canonical text is
[`../design/module-design.md`](../design/module-design.md) (命名 / 语法 / manifest) and the
normative grammar is [`../guide/grammar.bnf`](../guide/grammar.bnf). This guide does not restate them.

When checking for drift, what most often goes wrong:

- import spelling — has the superseded `using std::io { .. }` form crept back in? The grammar has
  no module-path form and no `..` import item.
- `using "file"` — is it being treated as a submodule declaration or an alias rather than a merge?
- module names — is anything inferring them from the directory tree instead of `koral.toml`?

## Language Rules That Commonly Drift

- String literals use double quotes (`"..."`); rune literals use single quotes (`'x'`).
- Type aliases must start with an uppercase letter.
- `[]` is builtin syntax only for `String`, `List`, `Deque`, `Dict`, `*`, and `*mutable`; custom traits do not define subscript behavior.
- `#let` is a module-level closed literal, not a compile-time expression system.
  `== literal` / `!= literal` lower exactly like the corresponding literal
  pattern, and relational bounds may interchange direct integer/float/rune
  literals with #let names.
- `docs/guide/grammar_preview.koral` is illustrative only and may lead the parser. For grammar-sensitive work, treat `docs/guide/grammar.bnf`, parser code, and tests as authoritative.

The trait / trait-object / weak rules that used to live here are design rulings; their canonical text
is [`../design/traits-and-givens.md`](../design/traits-and-givens.md). What drifts, and what to check:

- trait identity — does any path compare only the base trait name, dropping the trait arguments?
- trait-object patterns — does anything treat them as exhaustive, or auto-deref them?
- trait objects — has an `Object` marker trait been reintroduced?
- weak capability — has it been turned into a marker trait instead of a constraint?

## C Runtime Source Organization

The C runtime is built from independent translation units. `std/koral_runtime.c`
keeps allocation, RC, panic, formatting, and ABI-core helpers; the remaining
sources are grouped under `std/runtime/` as OS/filesystem, process, thread and
scheduler, network, and Unicode modules. The driver compiles each source to its
own object before linking.

`std/runtime/internal.h` is the private dependency boundary between those
units. Public ABI declarations remain in `std/koral_runtime.h`; only symbols
shared by runtime units belong in the internal header. Architecture-specific
assembly and C implementation details stay in the owning `.c` file. A new
independent native implementation outside the runtime should instead be
declared through `std/koral.toml` as a package `c_sources` entry.

Generated Unicode property data lives separately in
`std/runtime/unicode_properties_data.h`. It is a checked-in Unicode 13.0.0
snapshot rather than runtime-generated data. A property row stores the inclusive
range as a start code point plus a 16-bit end delta, reducing the compiled
constant-data cost without changing binary-search lookup behavior. Case
mapping remains a separate generated snapshot because it represents
one-code-point Unicode simple mappings rather than property membership.

## Type Semantics and Drop Semantics

The declaration-site mutability model, the memory-model contract, `Clone` shallow-copy semantics and
the `Drop` contract live in [`../design/type-semantics.md`](../design/type-semantics.md). That is the
canonical text; this guide does not restate it.

## Bootstrap Self-Hosting Repair Notes

### Bounded Self-Host Validation Flow

For late bootstrap failures, do not trust long shell chains that interleave generation, clang, and the next-stage run. Use isolated stages.

Recommended flow:

```bash
# 1) Build stage1 with the frozen seed
compiler-reference/.build/release/koralc build --package-config compiler/koral.toml --target-module koralc --release -o bin/compiler

# 2) Generate stage2 C
./bin/compiler/koralc emit-c --package-config compiler/koral.toml --target-module koralc -o bin/compiler-stage2

# 3) Compile stage2 from its module manifest
RUNTIME_C_SOURCES=(std/koral_runtime.c std/runtime/*.c)
while read -r module; do
  stem=$([ "$module" = metadata ] && echo koralc_metadata || echo "koralc_$module")
  clang -c "bin/compiler-stage2/$stem.c" -I std -I bin/compiler-stage2 \
    -o "bin/compiler-stage2/$stem.o" -Wno-everything -O3
done < bin/compiler-stage2/koralc_modules.txt
clang bin/compiler-stage2/*.o "${RUNTIME_C_SOURCES[@]}" -I std \
  -o bin/compiler-stage2/koralc -Wno-everything -O3

# 4) Generate later stages one step at a time
./bin/compiler-stage2/koralc emit-c --package-config compiler/koral.toml --target-module koralc -o bin/compiler-stage3
while read -r module; do
  stem=$([ "$module" = metadata ] && echo koralc_metadata || echo "koralc_$module")
  clang -c "bin/compiler-stage3/$stem.c" -I std -I bin/compiler-stage3 \
    -o "bin/compiler-stage3/$stem.o" -Wno-everything -O3
done < bin/compiler-stage3/koralc_modules.txt
clang bin/compiler-stage3/*.o "${RUNTIME_C_SOURCES[@]}" -I std \
  -o bin/compiler-stage3/koralc -Wno-everything -O3
./bin/compiler-stage3/koralc emit-c --package-config compiler/koral.toml --target-module koralc -o bin/compiler-stage4
```

What counts as "the chain works":

1. **Every stage compiles.** Every C file in `koralc_modules.txt` must pass
   `clang` with zero errors, and all objects must link into a runnable binary.
2. **A fixed point is reached.** Stage3 and stage4 must have the same manifest
   and byte-identical C/H files. Stage2 is generated by the seed-built compiler
   and is allowed to differ; stage3 onward must stop moving. If they differ,
   `diff -qr` the generated C/H sets — the delta shows which symbols or layouts
   are not yet stable.
   ```bash
   cmp bin/compiler-stage3/koralc_modules.txt bin/compiler-stage4/koralc_modules.txt
   cmp bin/compiler-stage3/koralc_common.h bin/compiler-stage4/koralc_common.h
   cmp bin/compiler-stage3/koral_exports.h bin/compiler-stage4/koral_exports.h
   while read -r module; do
     stem=$([ "$module" = metadata ] && echo koralc_metadata || echo "koralc_$module")
     cmp "bin/compiler-stage3/$stem.c" "bin/compiler-stage4/$stem.c"
     cmp "bin/compiler-stage3/$stem.h" "bin/compiler-stage4/$stem.h"
   done < bin/compiler-stage3/koralc_modules.txt && echo "fixed point"
   ```
3. **The next-stage binary still works.** Run the shared suite against it:
   ```bash
   ./bin/compiler-test-runner/compiler_runner --compiler bootstrap      --bootstrap-koralc bin/compiler-stage2/koralc --timeout 60 -j 8
   ```
   Use it for validation only — see the note below about not promoting a
   next-stage binary to the default harness.
4. **No residual scratch state.** Delete `bin/compiler-stage*` once validated
   (see Cleanup Rules below); each C/H set is still a large temporary artifact.

Two invariants the generated C must hold; both have been violated in ways the
shared suite did not catch, so check them directly when stage2 stops compiling:

- **Every emitted symbol name comes from fully concrete types.** A name built
  while a type is still generic ends up containing the generic parameter markers
  (`Param_K`, `Param_V` from `CompilerContext.get_layout_key`) and is never
  defined, so C falls back to an implicit `int` declaration.

  A marker is `Param_` followed by a **bare type-parameter name**. Do not grep
  for `_Param_` alone: a type that is genuinely called `Param` (e.g. the
  compiler's own `Koralc.Param`) mangles to `List_Koralc_Param_d251`, which
  matches that pattern and is completely healthy. The reliable discriminator is
  the C symptom, not the spelling:
  ```bash
  # should print 0
  grep -hE '^[a-zA-Z_][a-zA-Z0-9_]*\(\);' bin/compiler-stage2/koralc_*.c | wc -l
  ```
  Any non-zero count is a dangling symbol, and that is the bug. It is a symptom,
  not a cause: it means an extension method was instantiated for a type whose
  constraints do not hold, so its body's call targets never resolved. Fix the
  constraint check, not the name builder.
- **A pattern test must not leak state into nested patterns.** `is` and `when`
  lower a pattern test with a cached subject tag/operand/comparison local; when
  recursing into enum payloads or struct fields that cache has to be cleared,
  otherwise the inner pattern compares the OUTER enum's tag against the INNER
  case index. Symptoms are subtle: wrong `when` arms, and codegen decisions like
  "is this value a bare function pointer?" answering wrong, which then skips the
  function-to-closure wrap and emits `f = some_fn;` where a
  `struct __koral_Closure` literal is required.

Operational rules:

- Keep per-case runner timeout enabled. The runner's default is `--timeout 120`; the full
  chain in `scripts/verify.sh` runs at `--timeout 60`, so a case that only passes at 120
  will fail the chain — target 60.
- Wrap long self-host or suite runs in an outer memory / CPU cap. On this macOS setup, a CPU cap remains useful, but Python's `resource.setrlimit` for `RLIMIT_AS` / `RLIMIT_DATA` may reject updates even when the shell reports unlimited limits. If that happens, keep `--timeout` enabled, apply the CPU cap, and reduce runner parallelism instead of assuming address/data limits can always be enforced from Python.
- Prefer ASan over ad hoc logging once a failure is reproducible. In this repair, ASan was decisive for identifying UAFs in `CodeGen`, `MIRFunctionCodeEmitter`, and `RecursiveTypeChecker` working-state handling.

### Cleanup Rules After Bootstrap Debugging

- Remove temporary codegen probe logging after the failing boundary is identified. Keeping those probes in-tree can change ownership/lifetime lowering and create misleading secondary failures.
- Clean out stale stage directories under `bin/` once a repair is validated. Keep only actively useful entrypoints such as `bin/compiler/`, `bin/compiler-test-runner/`, and current user-facing tool outputs.
- If a bootstrap fix touches parser, MIR lowering, mono, or codegen, rerun both self-host validation and focused semantic buckets before trusting a full-suite green result.

### Named-Parameter Guardrail

Named-parameter behavior is an active compatibility surface and must not regress as a side effect of bootstrap repairs.

Do not keep positional-call workarounds in `std/` once named-parameter handling is repaired. Those edits can hide real regressions by making the standard library avoid the affected call paths.

High-signal cases to rerun when parser, sema call lowering, MIR lowering, or codegen call paths change:

- `named_params_basic`
- `named_params_struct`
- `named_params_trait`
- `named_params_generics`
- `named_params_pattern`
- `named_params_errors`
- `named_params_mismatch_error`
- `named_params_pattern_error`
- `named_params_unexpected_label_error`
- `named_params_foreign_error`
- `named_params_lambda_error`

Suggested focused rerun loop:

```bash
cases=(
    named_params_basic
    named_params_struct
    named_params_trait
    named_params_generics
    named_params_pattern
    named_params_errors
    named_params_mismatch_error
    named_params_pattern_error
    named_params_unexpected_label_error
    named_params_foreign_error
    named_params_lambda_error
)

for case_name in "${cases[@]}"; do
    ./bin/compiler-test-runner/compiler_runner --compiler bootstrap --bootstrap-koralc bin/compiler/koralc --filter "$case_name" --timeout 120
done
```

## Standard Library Receiver Design

Receiver form, consumption semantics, naming contract and trait design guidance for `std`
APIs live in [`../design/std-api-design.md`](../design/std-api-design.md). That is the canonical
text; this guide does not restate it. Use its "Review Checklist" when adding or changing a
`std` API.

## Adding a New Type

> **Scope of the recipes below**: the file names and steps in this cluster
> ("Adding a New Type" through "Code Generation Development") are **seed-side**
> (`compiler-reference/Sources/KoralCompiler/…`, Swift). Ordinary feature work lands in
> `compiler/` (Koral) first — the counterparts there are `compiler/koralc/sema/type_handler.koral`,
> `sema/compiler_context.koral`, `sema/type_checker_*.koral`, `parser/core_precedence.koral`,
> `codegen/c_identifier_utils.koral`, and the `Type`/`TypeHandler` equivalents in
> `compiler/koralc/typed/` and `compiler/koralc/sema/`. Touch the seed when the change is to
> the oracle/build seed itself or to close a differential gap on both sides in lockstep.

### 1) Add a New `Type` Case

In `Type.swift`:

```swift
public indirect enum Type {
    // ... existing cases
    case myNewType(/* args */)
}
```

Also update:
- `description`
- `stableKey`
- `canonical`
- `Equatable` implementation

### 2) Add a `TypeHandlerKind`

```swift
public enum TypeHandlerKind: Hashable {
    // ... existing kinds
    case myNewType
}
```

Update mapping in `TypeHandlerKind.from(_ type: Type)`.

### 3) Implement a `TypeHandler`

```swift
public class MyNewTypeHandler: TypeHandler {
    public var supportedKinds: Set<TypeHandlerKind> {
        return [.myNewType]
    }

    public init() {}

    public func generateCTypeName(_ type: Type) -> String {
        return "my_new_type_t"
    }

    public func generateCopyCode(_ type: Type, source: String, dest: String) -> String {
        return "\(dest) = \(source);"
    }

    public func generateDropCode(_ type: Type, value: String) -> String {
        return ""
    }

    public func getQualifiedName(_ type: Type) -> String {
        return "MyNewType"
    }
}
```

### 4) Register in `TypeHandlerRegistry`

Inside `TypeHandlerRegistry.registerBuiltinHandlers()`:

```swift
handlers.append(MyNewTypeHandler())
```

### 5) Update `CompilerContext`

Add branches for the new type in:
- `getLayoutKey(_ type: Type)`
- `getDebugName(_ type: Type)`
- `containsGenericParameter(_ type: Type)`

### 6) Cross-Phase Touchpoint Checklist

A new type family is not done when the seed compiles: the self-hosting compiler
carries the same classification again in every phase, and the two sides must
agree. Walk this list for each side (koralc file · seed file):

| Layer | koralc (`compiler/koralc/…`) | seed (`compiler-reference/Sources/KoralCompiler/…`) |
| --- | --- | --- |
| Type identity / layout | `sema/compiler_context.koral` (`get_layout_key`, `get_debug_name`, `contains_generic_parameter`) | `CompilerContext` (step 5) |
| Typed AST shape | `typed/typed_ast.koral` + its printer | `Sema/TypedAST.swift`, `Sema/TypedASTPrinter.swift` |
| Sema: operators, dispatch, methods | `sema/type_checker_expressions_operators.koral`, `_dispatch.koral`, `_methods.koral`, `type_checker_patterns.koral` | `Sema/TypeCheckerExpressions.swift`, `TypeCheckerMethods.swift`, `TypeCheckerStatements.swift` |
| Monomorphization | `mono/mono_type_identity.koral` / `mono_type_resolution.koral` / `mono_type_node.koral` / `mono_conformance.koral` / `mono_receiver_match.koral` / `mono_type_construction.koral` / `mono_method_helpers.koral` / `mono_call_resolution.koral` / `mono_expr_resolution.koral` / `mono_generic_binding.koral` / `mono_expr_kind.koral` / `mono_generic_method.koral` / `mono_static_call.koral` / `mono_global_node.koral` (resolution split by theme), `mono_expr_substitution.koral`, `mono_functions.koral`, `mono_types.koral` | `Monomorphization/MonomorphizerTypeResolution.swift`, `MonomorphizerExpressionSubstitution.swift` |
| MIR | `mir/mir.koral`, `mir_function_builder.koral` + `mir_lowering_core.koral` / `mir_lowering_control_flow.koral` / `mir_pattern_lowering.koral` / `mir_receiver_lookup.koral` / `mir_method_types.koral` / `mir_lowering_values.koral` / `mir_capture_helpers.koral` (builder split by theme), `mir_verifier.koral` | `MIR/MIR.swift`, `MIRLowerer.swift`, `MIRTypeResolver.swift`, `MIRVerifier.swift` |
| Codegen | `codegen/codegen.koral`, `codegen/codegen_mir.koral` (type names, copy/drop glue, managed payload, control-block init) | `CodeGen/CodeGen.swift`, `CodeGenMIR.swift` + the `TypeHandler` cluster (steps 2–4) |
| Runtime | `std/koral_runtime.c`, `std/runtime/*.c`, and `std/koral_runtime.h` (representation, RC, platform, scheduler, and Unicode) | same sources (shared) |

The cost is real: type classification is re-derived per phase wherever a
decision re-lists Type cases. Until that duplication is collapsed everywhere,
treat this table as the definition of done; when touching a row, prefer
routing the decision through the single-point queries -- `get_layout_key`,
the `TypeHandler` registry, and the handle-family predicates
(`type_is_*` in koralc's `sema/type_handler.koral`; `Type.isHandle` /
`isTrackedHandle` / `isNonWeakHandle` in the seed) -- over adding another
type switch that later phases will have to copy.

## Adding a New Semantic Analysis Pass

### 1) Define Pass Output

In `PassInterfaces.swift`:

```swift
public struct MyPassOutput: PassOutput {
    public let previousOutput: TypeResolverOutput
    public let myData: MyDataType
}
```

### 2) Implement the Pass

```swift
public class MyPass: CompilerPass {
    typealias Input = TypeResolverInput
    typealias Output = MyPassOutput

    var name: String { "MyPass" }

    func run(input: Input) throws -> Output {
        return MyPassOutput(
            previousOutput: input.typeResolverOutput,
            myData: processedData
        )
    }
}
```

### 3) Integrate into `TypeChecker`

Call the new pass from `check()` in `TypeCheckerPasses.swift`.

## Adding Diagnostics

### Use `DiagnosticCollector`

```swift
diagnosticCollector.error(
    "Error message",
    at: sourceSpan,
    fileName: currentFileName,
    fixHint: "Suggested fix"
)

diagnosticCollector.warning(
    "Warning message",
    at: sourceSpan,
    fileName: currentFileName
)

diagnosticCollector.secondaryError(
    "Secondary error",
    at: sourceSpan,
    fileName: currentFileName,
    causedBy: "Primary error description"
)
```

### Add a New `SemanticError`

In `SemanticError.swift`:

```swift
public enum Kind: Sendable {
    // ... existing kinds
    case myNewError(String)
}

// Add in messageWithoutLocation
case .myNewError(let detail):
    return "My new error: \(detail)"
```

## Module System Development

### Add a New Import Kind

1. Extend `UsingDeclarationKind` only if the language actually gains a new source form.
2. Update `ParserDeclarations.swift` and `compiler/koralc/parser/core_precedence.koral`.
3. Update `recordImportToGraph()` and the bootstrap counterpart if the new form changes import visibility.
4. Keep module selection manifest-driven; do not reintroduce directory-inferred module trees
   (the ruling is in [`../design/name-resolution.md`](../design/name-resolution.md)).

### Module Resolution Flow

```text
resolveModule(entryFile:)
  └── resolveFile(file:module:unit:)
        ├── Lexer + Parser → AST
        ├── Extract using declarations
        │   └── resolveUsing(using:module:unit:currentFile:)
        │       ├── resolveFileMerge()    → merge another source file into the same module
        │       └── recordImportToGraph() → record explicit module imports
        └── Collect non-using top-level nodes
```

### Access Control Defaults

The default-access table is a design ruling; its canonical text is
[`../design/name-resolution.md`](../design/name-resolution.md). This guide does not restate it.

## Code Generation Development

### Generate C Code

```swift
let cName = context.getCIdentifier(defId) ?? "fallback"

let registry = TypeHandlerRegistry.shared
let cTypeName = registry.generateCTypeName(type)
let copyCode = registry.generateCopyCode(type, source: src, dest: dst)
let dropCode = registry.generateDropCode(type, value: val)
```

### C Identifier Utilities

Use helpers from `CIdentifierUtils.swift`:

```swift
escapeCKeyword("int")
sanitizeCIdentifier("my-func")
generateFileIdentifier("myfile.koral")

generateCIdentifier(
    modulePath: ["std", "io"],
    name: "print_line",
    isPrivate: false
)
```

### Handle Generic Instantiations

```swift
let key = context.getLayoutKey(.genericStruct(template: "List", args: [.int]))
let debug = context.getDebugName(.genericStruct(template: "List", args: [.int]))
```

## Test Development

### Add an Integration Test

1. Create a `.koral` case under `tests/compiler-cases/`:

```koral
// my_feature.koral
// EXPECT: test passed

let main(): Void = {
    println("test passed");
};
```

(`println` comes from the prelude — no `using` needed. If the case needs another module,
spell the import the current way: `using "std/io" { ... };` or `using "std/os" { Path };`.)

2. Nothing else. The shared runner **discovers cases by walking `tests/compiler-cases/`** — there is
   no registry to update. Rebuild nothing; rerun the runner.

For failure cases, add `// EXPECT-ERROR: ...`; the test harness expects a non-zero exit and matching error output substring.

How integration tests run (current behavior):

- The shared runner executes the compiler binary you point it at (`--bootstrap-koralc` /
  `--swift-koralc` / `--compiler-bin`), which defaults to `bin/compiler/koralc`.
- Build before running tests:

```bash
cd compiler-reference
swift build -c release
cd ..
compiler-reference/.build/release/koralc build --package-config compiler/koral.toml --target-module koralc --release -o bin/compiler
compiler-reference/.build/release/koralc build --package-config tests/compiler-runner/koral.toml --target-module compiler_runner -o bin/compiler-test-runner
./bin/compiler-test-runner/compiler_runner --compiler bootstrap --bootstrap-koralc bin/compiler/koralc -j=8
```

- Output assertions are comment-based — see "Current expectations syntax in case files" above
  (`EXPECT`, `EXPECT-EXACT`, `EXPECT-UNORDERED`, `EXPECT-ERROR`, `EXIT`).
- Each run uses an isolated output directory under `tests/compiler-cases_output/<caseName>/`.
- **Output is auto-cleaned at the start of each run**: everything under `tests/compiler-cases_output/` is removed except `_reports/`. So the directory only ever holds the most recent run's artifacts (for debugging a failure) and cannot accumulate — left unchecked it grew to 110 GB.

### Add Multi-file / Module Tests

```text
tests/compiler-cases/my_module_test/
├── koral.toml              # explicit module table
├── my_module_test.koral    # root module entry ([main])
├── helper.koral            # merged file (using "./helper.koral";)
└── child/
    └── child.koral         # separate module entry declared in manifest
```

```toml
[package]
name = "my_module_test"
version = "0.1.0"

[main]
entry = "my_module_test.koral"

[modules.child]
entry = "child/child.koral"
```

Notes: the package name is `[package].name`; there is **no top-level `entry`** and
**no `requires`** — the module graph is derived from each file's `using` statements. `[main]`
is normalized internally to `"."`, while `[modules.child]` is a submodule (never `pkg::child`).
File merge is spelled `using "./helper.koral";`
(a form with braces — `using "…" { … };` — is a **module import**, not a merge).

## Debugging Tips

> **These recipes are for the seed compiler** (`compiler-reference/`, Swift). Ordinary
> development lands in `compiler/` (Koral) first — its counterparts live in
> `compiler/koralc/` (`sema/type_handler.koral`, `sema/compiler_context.koral`,
> `parser/core_precedence.koral`, `codegen/c_identifier_utils.koral`, …). Use the seed
> recipes when debugging the oracle, the build seed, or a differential mismatch.

### Print AST

```swift
let printer = ASTPrinter()
print(printer.print(ast))
```

### Print TypedAST

```swift
let printer = TypedASTPrinter()
print(printer.print(typedAST))
```

### Inspect `DefIdMap`

```swift
print(defIdMap.description)
```

### Render Diagnostics with Source

```swift
print(diagnosticError.renderForCLI())
```

### Inspect Generated C

```bash
# from inside compiler-reference/ (where Package.swift lives):
swift run koralc emit-c --package-config path/to/koral.toml --target-module app/main -o output/

# or, from the repo root, with either compiler binary:
bin/compiler/koralc emit-c --package-config path/to/koral.toml --target-module app/main -o output/
```

## FAQ

### How are cyclic type references handled?

Design ruling — see [`../design/generics-and-monomorphization.md`](../design/generics-and-monomorphization.md).

### How are generic parameter scopes handled?

Design ruling — see [`../design/name-resolution.md`](../design/name-resolution.md).

### How is C identifier uniqueness guaranteed?

Design ruling — see [`../design/name-resolution.md`](../design/name-resolution.md).

### How do I add a new trait?

1. Define the trait in `std/traits.koral`
2. `TypeChecker` collects trait definitions in Pass 1
3. Pass 3 checks `given` declarations against trait requirements
4. `Monomorphizer` handles generic trait-constraint instantiation

### How do I add a new intrinsic function?

File names below are seed-side (`compiler-reference/`); mirror the change in `compiler/koralc/`.

1. Add a new intrinsic case in `AST.swift`
2. Add type checking in `TypeCheckerExpressions.swift`
3. Add MIR lowering in `MIRLowerer.swift`
4. Add target C emission in `CodeGenMIR.swift` only if the intrinsic needs a backend-specific spelling or runtime helper
5. Declare it in stdlib with `intrinsic`

### How do I add a new foreign binding?

1. Declare external libraries in package or module `links` inside `koral.toml`
2. Declare external functions with `let foreign`
3. Declare external types with `type foreign` (optional fields)
4. CodeGen emits C declarations; Driver appends linker flags from the resolved manifest graph

## Canonical sources and change workflow

### Change control principle

Every functional change must follow a documentation-first loop:

1. update the specification or workflow doc first,
2. update the implementation,
3. update or add tests/samples,
4. validate the affected toolchain in the documented order.

Code alone is not the source of truth. If the behavior changes, the docs must change first.

### Canonical source map

Use these files as the authoritative references:

- `docs/README.md` — the documentation map: which document goes where, and each category's conventions.
- `docs/implementation/developer-guide.md` (this file) — required change workflow, compiler roles and trust boundary, and validation checklist.
- `docs/design/` — **why the language and std are shaped the way they are.** Each design doc is the
  canonical text for its rulings; do not restate them here. Start at `docs/design/README.md`, which
  also carries the shared premise (identity is the declaration's `DefId`) and the de-duplication rule.
- `tests/README.md` — unified test runner contract, flags, buckets, and rerun guidance.
- `compiler/koral.toml`, `tests/compiler-runner/koral.toml`, `std/koral.toml` — build/package targets for the compiler-side builds.
- `toolchain/koralfmt/test/README.md` — formatter gate: language assertions plus the corpus check, and how to run both.
- `compiler/koralc/syntax/README.md` — the formatter's contract (the reason its gate is a gate).
- `README.md` — top-level repo shape, prerequisites, quick start, and public contribution guidance.

### Required change workflow

1. **Document first**: update the governing doc in `docs/` (which one is decided by `docs/README.md`), or `tests/README.md` / toolchain docs when behavior, workflow, or validation steps change.
2. **Update implementation**: change compiler/runtime/toolchain code only after the doc baseline is updated.
3. **Update tests**: update existing expectations or add regression coverage before merge.
4. **Validate the build order**: rebuild the seed if it changed, rebuild the compiler with the seed, then run the shared runner against `bin/compiler/koralc` (primary) and the seed self-check.
5. **Validate samples**: build representative samples after compiler/runtime changes.
6. **Validate toolchain**: run formatter and/or doc-generator validation when formatting rules, std surface, or generated docs are affected.
7. **Self-review**: confirm the diff aligns with the updated docs and the checklist below.

### Ordering rules

#### Compiler changes (primary first; seed-built artifacts)

Use this order when changing compiler, std, runtime, or test-runner behavior. The suite you
optimize for is the **bootstrap** one; the seed builds the artifacts but is not the gate.

```bash
# 1) Build the frozen seed (only when it changed or is missing)
cd compiler-reference
swift build -c release
cd ..

# 2) Build bootstrap and the shared test runner WITH THE SEED (trust boundary above)
compiler-reference/.build/release/koralc build --package-config compiler/koral.toml --target-module koralc --release -o bin/compiler
compiler-reference/.build/release/koralc build --package-config tests/compiler-runner/koral.toml --target-module compiler_runner -o bin/compiler-test-runner

# 3) PRIMARY GATE — run the suite against bin/compiler/koralc
./bin/compiler-test-runner/compiler_runner --compiler bootstrap --bootstrap-koralc bin/compiler/koralc -j=8

# 4) Seed self-check and the differential oracle, when the seed or cross-compiler agreement is in scope
./bin/compiler-test-runner/compiler_runner --compiler swift --swift-koralc compiler-reference/.build/release/koralc -j=8
./bin/compiler-test-runner/compiler_runner --compiler differential --swift-koralc compiler-reference/.build/release/koralc --bootstrap-koralc bin/compiler/koralc -j=8
```

Do not use a bootstrap-built next-stage binary as the default test harness unless the task is explicitly self-hosting validation.

#### Bootstrap changes

When changing `compiler/` sources only, the seed is frozen and does not need rebuilding. Rebuild
in the same seed-first order:

1. rebuild the compiler with the frozen seed (skip the seed rebuild unless it changed),
2. rerun the shared test runner for `--compiler bootstrap` and relevant buckets,
3. run the self-host chain when parser, MIR lowering, mono, or codegen is touched.

### Samples verification

After compiler/runtime changes, build and test every sample package. The sample
directories own their manifests and `koral test` entrypoints; no direct `koralc`
or shell acceptance harness is needed.

```bash
export KORAL_HOME="$(git rev-parse --show-toplevel)"
KORAL="$KORAL_HOME/bin/koral-tool/koral"
for project in cat grep grep-j sha256sum expr-eval; do
  (cd "$KORAL_HOME/samples/$project" &&
    "$KORAL" check &&
    "$KORAL" build &&
    "$KORAL" test)
done
```

### Toolchain verification

`compiler/koralc/syntax` is the canonical lossless syntactic frontend used by
`koralfmt`, the std API doc generator and `koral-migrate`: tokenizer, CST,
parser, printer, and the formatting contract. The module is owned by the
compiler package rather than by a separate syntax toolchain package. Neither tool
scans raw text for declarations. If a change touches how Koral is parsed or
spelled, it lands here first and all consumers follow.

```bash
"$KORAL_HOME/bin/compiler/koralc" test \
  --package-config compiler/koral.toml \
  --target-module koralc/syntax_test \
  --std-config std/koral.toml \
  --verbose

for project in koral koralfmt doc koral-migrate; do
  (cd "$KORAL_HOME/toolchain/$project" &&
    "$KORAL" lint . &&
    "$KORAL" check &&
    "$KORAL" build &&
    "$KORAL" test)
done

# Std API site: rebuild through Koral, then check or regenerate.
(
  cd "$KORAL_HOME/toolchain/doc"
  "$KORAL" run -- --check
)
# Regenerate after a public std change:
(
  cd "$KORAL_HOME/toolchain/doc"
  "$KORAL" run
)
```

The formatter's contract is why its gate can be a gate. The canonical text is
[`../../compiler/koralc/syntax/README.md`](../../compiler/koralc/syntax/README.md); this guide does
not restate it. That is also where the product-binary rebuild lives — the two
targets above are the *gate*, not a stale binary in `bin/`. Running the package
through `koral` keeps the production and test targets on the same source graph.

### PR/change checklist

- [ ] The governing doc was updated before or alongside the code change.
- [ ] The change lands in `compiler/` first; `compiler-reference/` is touched only to keep the frozen oracle honest.
- [ ] Build provenance holds: the oracle and the test harness are built by the frozen seed, never by the implementation under test.
- [ ] A bootstrap-related change keeps the current stage0 subset and does not promote an unverified
      local compiler into a new seed.
- [ ] The shared test runner passes for **`--compiler bootstrap` (the primary implementation)** and the seed self-check when affected.
- [ ] Samples are built when the compiler/runtime surface changes.
- [ ] Toolchain validation is rerun when formatting or docs are affected.
- [ ] The final diff documents the exact verification performed.
