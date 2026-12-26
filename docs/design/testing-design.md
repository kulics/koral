# Koral 测试能力

> **Status**：Implemented · 2026-12-18
> **范围**：测试声明、测试断言、测试上下文、顺序测试 runner、进程结果、timeout、
> CLI 与双编译器契约。
> **非范围**：golden/snapshot、property test、benchmark、并行测试、自动
> `*_test.koral` 发现。
> **对应正本**：[`std-capability-design.md`](std-capability-design.md) 的 P0.3。
> **相关约定**：API 命名见 [`std-api-design.md`](std-api-design.md)，模块与 import
> 见 [`module-design.md`](module-design.md)，条件编译见
> [`cffi-design.md`](cffi-design.md)。
> **对应实现**：[testing-implementation.md](../implementation/testing-implementation.md)。

## 摘要

Koral 首版测试能力由五层组成：

1. `#test()` 声明一个顶层测试函数；
2. `#if test` 保留只在测试构建中需要的 helper、fixture 和 import；
3. `#expect` 在失败时生成带源码位置的类型化 `Result[Void]`；
4. `std/testing` 提供 `Test` 上下文以及 pass/fail/skip/never；
5. `koralc test` 与 `koral test` 发现、编译、运行和报告测试。

首版采用显式测试上下文和 `Result` 流程。断言不 panic；测试函数返回 `Result[Void]`，
runner 通过 Result 区分通过、失败和跳过。

## 背景

当前样例各自复制 `TestResult`、`assert_eq`、临时文件清理和 `run_case`。
这类代码已经证明测试 runner、fixture 生命周期和统一失败输出是标准能力，而不是某个
sample 的领域逻辑。

测试框架还必须服从 Koral 现有边界：

- Koral panic 是进程终止，不提供 catch/recovery；
- 错误传播的主形式是 `Result + or return`；
- `std/testing` 不应隐式进入 root prelude；
- manifest 声明模块导出，测试文件不应绕过 `using` 与源码归属；
- native stage0 与 self-hosted compiler 对测试语法、诊断和运行结果必须一致。

## 目标

1. **声明和发现都是语言级稳定契约。** `#test` 不是字符串约定或命名约定。
2. **测试 helper 可复用。** `#expect` 可用于 `#if test` helper，不限于 `#test` 的
   直接词法函数体。
3. **测试失败可传播。** `#expect`、pass/fail/skip 都返回 `Result[Void]`，并与
   `or return` 组合。
4. **源码位置可稳定诊断。** `#expect` 的失败自动携带文件、行和列。
5. **fixture 生命周期局部可见。** cleanup 是当前测试拥有的 LIFO 行为，不引入全局
   setup/teardown。
6. **默认快速失败，终止型预期自动隔离。** 默认单进程运行；expected panic、
   expected exit 和 timeout 自动为每个相关顶层测试启动独立进程。

## 非目标

- 不在首版加入 golden/snapshot、property test、seed/replay、benchmark 或 `#benchmark`；
- 不引入 parallel test；timeout 是 top-level 壁钟上限，不提供 cancellation API；
- 不自动扫描或注册 `*_test.koral`；
- 不为测试引入独立 package、manifest 字段或第二套 module 规则；
- 不把 `std/testing` 加入 root prelude；
- 不捕获、恢复或重试 Koral panic；
- 不提供隐式全局 setup/teardown 或 class/suite 生命周期；
- 不在首版增加 `#require`，也不同时开放 fatal/non-fatal 两套断言语义。

## 测试声明

### `#test()`

`#test()` 修饰一个顶层普通函数：

```koral
#test()
let add_positive(t: Test): Result[Void] = {
    #expect(1 + 1 == 2) or return;
    return pass();
};
```

可选 metadata 只接受 literal：

```koral
#test(timeout = 5s)
#test(expect_panic = "non-empty expected message")
#test(expect_exit = 23)
```

`expect_panic` 和 `expect_exit` 互斥；预期终止型测试和正 timeout 自动使用
独立进程。`never(): Result[Void]` 表示控制流不应运行到当前位置，如果运行到则
返回 `TestUnreachable` failure。

声明必须同时满足：

1. 只能位于文件顶层，不能位于函数、method 或 given 内；
2. 后面只能接 `let` 函数声明；
3. 恰好一个参数；
4. 参数类型必须是 `std/testing.Test`；
5. 返回类型必须精确为 `Result[Void]`；
6. 必须有函数体；
7. 不能是 generic function；
8. 不能带 access modifier；
9. 不能带 `mutable`、`unsafe`、`foreign` 或 `intrinsic`。

测试名来自函数声明名。runner 的显示名由模块名、函数名和子测试名组成，不依赖底层 C
symbol。

pinned native stage0 与 self-hosted compiler 对每条约束使用相同诊断类别和稳定 message
fragment。声明违例在 test 编译中失败；普通 build/check 仍解析语法，但在语义分析前移除
test 声明。

### 测试构建上下文

测试构建上下文是编译器 target state，不是运行时全局状态：

```text
ordinary build: test_mode = false
test build:     test_mode = true
```

只有被测试的根 target 进入 test 上下文。imported dependency 使用 ordinary context，避免
根包测试导致依赖的测试代码进入主测试二进制。

## 条件编译

`#if` 增加无参数 atom `test`：

```koral
#if test then {
    using "std/testing" { Test, pass, fail, skip };

    let check_fixture(...): Result[Void] = {
        // ...
    };
};
```

`test` 可以与 `os(...)`、`arch(...)` 一起使用 `and` / `or` / `not`：

```koral
#if test and not os("windows") then {
    // POSIX-only test helper
};
```

规则：

- test build 中，当前根 target 的 `test` 为 true；
- imported dependency 中 `test` 为 false；
- ordinary build/check/run 中 `test` 为 false；
- 未选中的分支仍进行词法与语法解析，但不进入名称收集或语义分析。

## `#expect`

```koral
#expect(condition)
#expect(condition, message = "reason")
```

`#expect` 是编译器识别的特殊表达式，不是 std 普通函数：

```koral
#expect(actual == expected, message = "unexpected result") or return;
```

它的契约是：

1. condition 必须是 Bool；
2. message 必须是 String，且是命名参数；
3. 表达式返回 `Result[Void]`；
4. true 返回 `.Ok({})`；
5. false 返回 `TestFailure`；
6. 失败自动注入 package-relative 文件名、行、列；
7. message 缺省时使用稳定的 `expectation failed` 文本；
8. 返回值不能被忽略。

首版 `#expect` 是 fail-fast 的 Result 来源：用户通过 `or return`、`or let` 或显式
return 传播。它不会继续累积同一个测试内的多个 failure。

### 使用上下文

`#expect` 的合法边界是测试构建上下文，不是“直接位于 `#test` 函数体”。
因此它可在 `#if test` helper 中使用：

```koral
#if test then {
    let check_pair(actual: Pair[Int, Int]): Result[Void] = {
        #expect(actual.first == 1) or return;
        #expect(actual.second == 2) or return;
        return pass();
    };
};

#test()
let pair_test(t: Test): Result[Void] = {
    return check_pair(Pair(1, 2));
};
```

普通生产源码中的 `#expect` 是编译错误。restriction 依赖编译上下文，不尝试静态证明
某个动态调用链最终是否来自 `#test`。

## `std/testing`

### `Test`

```koral
given Test {
    public name(self): String;
    public log(self, message: String): Void;
    public run(
        self,
        name: String,
        body: (Test) -> Result[Void],
    ): Bool;
    public cleanup(self, action: () -> Result[Void]): Void;
    public temp_dir(self): Result[Path];
}
```

`Test` 是 runner 为每个顶层测试或子测试创建的上下文值。

#### `name`

返回当前测试的完整显示名，用于 filter、日志和失败报告。

#### `log`

将 String 作为当前测试的缓冲日志。日志在 verbose 模式或测试失败时输出；测试通过的
普通模式不把这些日志写到 stdout。首版不引入 level 或 structured log。

#### `run`

创建并运行一个命名子测试：

```koral
t.run("missing-file", (child) => {
    let r = open_file("missing".to_path(), OpenMode.Read());
    #expect(r is .Error(_)) or return;
    return pass();
});
```

约束：

- 每个子测试有独立的 `Test`；
- 子测试结果独立进入报告；
- true 表示通过或跳过；
- false 表示失败；
- 子测试 cleanup 在子测试结束时执行。

#### `cleanup`

注册属于当前测试的延迟动作：

```koral
t.cleanup(() => close_handle());
```

规则：

- LIFO；
- cleanup action 失败使当前测试失败；
- pass、fail、skip 的正常 Result 返回路径执行 cleanup；
- panic 是进程终止，不承诺继续 cleanup；
- cleanup 执行期间不能再次注册 cleanup。

Koral 已有 `defer`；`cleanup` 解决的是 helper 创建资源、但生命周期属于整个测试的场景，
而不是替代词法 `defer`。

#### `temp_dir`

创建当前测试专属、唯一的临时目录并自动登记 cleanup。它调用
`std/os` 的 `create_temp_dir(temp_dir(), prefix = ...)`，而不是直接返回系统临时目录。

```text
std/os.temp_dir() -> 系统临时根目录
Test.temp_dir()   -> 测试专属自动清理目录
```

删除失败会使当前测试失败。

### pass / fail / skip

```koral
pass(): Result[Void];
fail(message: String): Result[Void];
skip(reason: String): Result[Void];
```

语义：

- `pass()` 返回 `.Ok({})`；
- `fail(...)` 返回 `TestFailure`；
- `skip(...)` 返回 `TestSkipped`；
- runner 通过 Error 的类型区分失败与跳过，不比较 message 文本；
- 普通 String/Error 表示测试失败，不表示 skip。

测试作者通常显式传播：

```koral
return fail("not implemented");
return skip("platform does not support this mode");
return pass();
```

## Runner 模型

### 收集

`koralc test` 在当前根 target 的编译闭包中收集 `#test` 声明。测试函数是测试 runner
的 roots；普通用户 `main` 不作为测试模式入口。

### 执行

首版顺序执行测试。默认所有顶层测试在一个进程运行：

1. 构造 `Test`；
2. 调用测试函数；
3. 读取 Result；
4. 执行 cleanup；
5. 输出 pass/fail/skip；
6. 将进程结果返回父 runner。

普通模式下意外 panic 直接终止共享测试进程，runner 不在进程内恢复。预期
panic/exit 或正 timeout 自动使用独立进程，并由 parent protocol 判定；`--isolate`
为每个顶层测试强制使用独立进程。子测试始终在所属顶层测试进程内执行。
测试进程的工作目录是目标模块入口文件目录。

### 输出

普通模式只显示失败和 summary；`--list` 只显示完整测试名；`--verbose` 显示通过、跳过和
测试缓冲日志。失败至少包含：

- 完整测试名；
- failure/skipped message；
- `#expect` 的源码文件、行、列；
- cleanup failure（如果有）。

### 退出码

| 退出码 | 含义 |
|---:|---|
| 0 | 全部通过；只包含 pass/skip |
| 1 | 至少一个测试 fail/panic、unexpected exit 或 timeout |
| 2 | CLI、manifest、编译或 runner setup 错误 |

## CLI

```text
koralc test [file.koral | --package-config koral.toml] [options]
koral test [options]
```

首版共同选项：

- `--target-module <module>` / `--module <module>`；
- `--filter <pattern>`；
- `--list`；
- `--verbose`；
- `--isolate`；

`koral test` 负责：

1. 读取 `koral.toml`；
2. 做 project layout lint；
3. 选择 target module；
4. 找到 `koralc`；
5. 转发参数并运行测试。

`koralc test` 负责测试模式解析、编译、发现、运行与报告。tooling 层不重新解析
`#test` 或 `#expect`。

## 公开 API 闸门

首版公开 API 只新增一个 manifest module：`std/testing`。

公开声明以 `docs/api/std/modules/testing/index.html` 为准，至少包含：

- `Test`；
- `Test.name/log/run/cleanup/temp_dir`；
- `TestFailure` / `TestSkipped`；
- `pass` / `fail` / `skip`。

`#test`、`#if test`、`#expect` 是语言面，不进入 `std/testing` API 页。

## 错误与位置

`#expect` 创建 `TestFailure` 时携带：

- `file`；
- `line`；
- `column`；
- `message`。

普通 `fail`/`skip` 不强制携带源码位置。helper 内 `#expect` 报告 helper 中
`#expect` 的位置；首版不增加 `Helper()` callsite 重定位。

## 替代方案

### 按函数名发现测试

否定。`test_*` 命名约定不能验证签名、不能从普通构建中剔除，也无法自然承载 #if
test helper。

### `#expect` 作为普通函数

否定。普通函数不能可靠取得调用点文件、行、列，也不能在 Result 被忽略时给出编译期
must-use 诊断。

### 测试函数返回 Void 并在 `fail` 中 panic

否定。Koral panic 是进程终止且不能恢复；用 panic 表示普通断言失败会让 cleanup、
typed skip 和 continue-reporting 更难收口。

### 自动发现 `*_test.koral`

否定。当前 manifest/lint 对每个 `.koral` 文件都有源码归属规则，自动测试文件会引入
新的模块可见性和 package 边界，首版没有真实依赖。

### 单进程执行全部测试

默认采用。Koral panic 不能恢复，因此 panic 会直接中止整轮。`--isolate` 为需要完整
报告的调用方保留逐测试子进程模式。

## 风险与未决

1. **源码位置在 monomorphization 后保真。** `#expect` 必须在 parser/sema 阶段注入
   file/line/column，不能依赖 C runtime 的栈回溯。
2. **test root 的可达性。** 测试函数、helper 与 `Test` 方法必须进入 codegen roots，
   不能被 unreachable pruning 清除。
3. **父 runner 与测试子进程协议。** 协议必须稳定区分 pass/fail/skip/panic/setup
   error，并在三平台转义参数与输出。
4. **cleanup 的 Result 语义。** 测试已有 failure 时，cleanup failure 需要保留两者，
   不能被单一 message 覆盖。
5. **root target 的 test condition。** dependency 编译时必须显式带 false，不能因
   command 全局 test flag 串染。
6. **跨平台临时路径。** prefix、路径比较、删除顺序与 open file 句柄释放由 std/os
   的既有语义保证。

## 实施

按以下顺序实施：

1. 两编译器 parser/AST：`#test`、`#if test`、`#expect`；
2. 两编译器 sema/type check：签名、上下文、Result must-use；
3. `std/testing`：类型、错误、cleanup、temp_dir、outcome；
4. compiler test mode：roots、合成 main、父 runner、子进程协议；
5. `koralc test` / `koral test`；
6. std/testing 自测与至少两个样例迁移；
7. `scripts/verify.sh` 和 docs/api 生成。

实现完成需同时满足：

- pinned native stage0 与 self-hosted compiler 对成功、失败和诊断行为一致；
- `koralc test`、`koral test` 与直接样例迁移行为一致；
- Windows、Linux、macOS 共享同一测试入口与语义；
- `scripts/verify.sh` 全链通过。
