# testing implementation

> **Status**：P1 进程结果支持已实现 · 2026-12-18
> **对应设计**：[testing-design.md](../design/testing-design.md)
> **当前范围**：`#test`、`#if test`、`#expect`、`std/testing`、
> `koralc test` / `koral test`、isolated top-level tests、panic/exit/timeout
> outcome 与 standard-library 迁移。

## 摘要

测试能力由 compiler 和 `std/testing` 共同实现。compiler 保有测试声明、测试条件、
源码位置和 runner roots；`std/testing` 只处理 test context、typed outcome、log、
cleanup、subtest 与 temporary directory。

首版不包含 golden、property、benchmark 或自动测试文件发现。

## 1. 双编译器测试语法

pinned native stage0 和 self-hosted compiler 都实现：

- `#test()`、`#test(timeout = 5s)`；
- `#test(expect_panic = "message")`、`#test(expect_exit = 7)`；
- `#if test`；
- `#expect(condition, message = ...)`。

普通构建在进入 sema 前移除 `#test`；未选中的 `#if test` 分支只做语法解析。
`#expect` 只对当前测试根模块合法，imported dependency 保持 ordinary context。

Swift side 保留 `testDeclaration` / `TestMetadata` / `expectExpression` AST 节点；
self-hosted side 在 private build-condition item 中保留 test marker 和 metadata，
进入 normal declaration pipeline。
两侧都把结果收口到 `std/testing.__expect`。

## 2. 声明验证

测试声明以 sema 验证为主，避免 ordinary build 因 test-only signature 进入类型检查。

test build 要求：

- 顶层 function；
- 恰好一个 `std/testing.Test` 参数；
- `Result[Void]` 返回；
- metadata 只接受 compiler 可直接读取的 literal；
- `expect_panic` 必须是非空 string 且不能与 `expect_exit` 共存；
- `timeout` 必须是非负 duration literal，`expect_exit` 必须位于 0..255；
- 无 generic、unsafe、access modifier、foreign、intrinsic 或 mutable；
- 名字不能是 `main`。

`std/testing` 的具体 Test identity 由 declaration identity / package identity 判定，
不是依赖 message 文本或单纯拼写。

## 3. `#expect` lowering

`#expect` 先保留 condition 与可选 message，然后在 parser 阶段固定 package-relative
file、line、column。compiler 把它 lowering 到 protected `std/testing.__expect`：

```text
__expect(condition, message, file, line, column): Result[Void]
```

失败返回 `TestFailure`；true 返回 `Ok({})`。Result 在表达式语句位置不能静默丢弃，
正常写法是 `#expect(...) or return;`。

Koral 把源码位置作为编译期事实注入；没有 runtime stack walk，也不依赖 C symbol。

## 4. `std/testing` outcome

公开结果类型：

- `TestFailure`：#expect 的 file/line/column/detail，或 `fail` 的纯 message；
- `TestSkipped`：runner 可机器区分的 skip control。
- `TestUnreachable`：`never()` 返回的 ordinary failure。

`pass` / `fail` / `skip` / `never` 都返回 `Result[Void]`。runner 不通过 Error
message 判断 skip，而是对 `Error` trait object 做类型匹配。`never()` 不终止
进程，也不改写 return analysis；意外执行时只返回明确的 test failure。

## 5. Test context

`Test` 保存：

- 完整 display name；
- buffered logs；
- LIFO cleanup actions；
- child-failed state；
- verbose flag。

`Test.run` 创建独立 child context。child cleanup 在 child 结束时运行，child failure
标记 parent；skip 不标记失败。`temp_dir` 使用 `std/os.create_temp_dir` 并自动注册
remove cleanup。

Koral panic 仍是进程终止。cleanup 的 guarantee 只覆盖 Result 返回路径，不承诺 panic
后的恢复。

## 6. test main 与隔离

compiler 为 test root 合成一个 compiler-owned main。production `main` 在 test mode
不进入 codegen root。

合成 main 为每个顶层 `#test` 分配稳定 index，并通过
`__koral_run_test_entry(name, body, verbose, result_path)` 调用 protected std helper。
`result_path` 为空时保持原 shared-process 协议。
默认模式一次运行全部已选测试：

- 一个测试 panic 直接终止测试进程，runner 不处理并退出；
- `--isolate` 时逐个 index 启动独立进程并继续报告其它 top-level tests；
- `expect_panic`、`expect_exit` 或正 `timeout` 自动让该 suite 使用 child process；
- subtests 在同一个 top-level process 内运行。

Child 在 protocol file 中写 `START`，正常路径覆盖为 `PASS`、`SKIP` 或 `FAIL`。
runtime 的 Koral/C panic hooks 把消息覆盖为 `PANIC`。Parent 结合 protocol 与
process status 判断：

- `START` + 指定 exit code = 预期 `expect_exit`；
- `PANIC` + 包含指定消息 = 预期 `expect_panic`；
- deadline 到期 = timeout failure；
- normal test 只接受 `PASS` / `SKIP`。

Protocol 与临时目录位于同一个 parent-owned directory。`Test.temp_dir` 在 isolated
child 中以此目录为根；normal cleanup 仍由 child 的 LIFO action 负责，panic、exit、
signal、timeout 后由 parent 整目录回收。

测试进程的工作目录自动设置为目标模块入口文件所在目录；bare file 使用测试文件目录。

pinned native stage0 与 self-hosted compiler 都在 reachability 中保留 test roots。测试函数
不依赖名字前缀、C symbol spelling 或用户 `main`。

## 7. CLI

`koralc test`：

- 发现 target module 的 #test；
- `--list` 列名而不执行；
- `--filter <text>` 过滤完整名称；
- `--verbose` 输出 pass/skip/log；
- `--isolate` 为每个 top-level test 使用独立进程；默认单进程；
- 退出 0（pass/skip）、1（test/panic fail）、2（compile/setup/CLI fail）。

`koral test` 只负责 project config、layout lint、target selection、compiler lookup 和
参数转发。它不解析 Koral 测试语法。

## 8. 否决

### 只按 `test_*` 名字发现

否决。命名约定无法验证签名，也无法从普通 build 中稳定移除声明。

### `#expect` 是普通函数

否决。普通函数无法可靠注入调用点 file/line/column，也不能让忽略 Result 成为
compile-time error。

### 必须手动隔离每个 panic-unsafe 测试

否决。预期 panic/exit/timeout 自动隔离。普通未预期 panic 仍保留 shared-process
快速失败语义；需要所有意外 panic 后继续报告时才使用全局 `--isolate`。

### 自动发现 `*_test.koral`

否决。当前 manifest/project lint 已为源码归属建立闭包模型；自动 test package 会
同时引入新的 module 和 import boundary，首版没有稳定消费者。

### 在首版加入 golden / property / benchmark

否决。三者需要各自独立的 update、seed/replay、shrink 或 timing contract，不能因
公开一个 Test 方法就视为完成。

## 9. 验证

`scripts/verify.sh` 增加 seed/self-hosted testing matrix：

- `std/testing` self-tests；
- `basic`、failure、skip、cleanup failure、panic isolation；
- expected panic/exit、panic message mismatch、timeout、invalid metadata；
- invalid #test signature、production #expect、discarded Result；
- standard-library capability test module 只执行一次，不参与多编译器重复；
- `cat`、`sha256sum`、`grep`、`grep-j` migrated suites；
- `--list` 与 verbose output；
- 两编译器 stdout byte-for-byte comparison。

全链还经过 1820/1820 differential、runtime pins、network/runtime stress、formatter
336/336 self-test 与 286-file corpus gate。
