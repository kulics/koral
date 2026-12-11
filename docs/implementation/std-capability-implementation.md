# std capability implementation

> > **Status**：S0、API-1 `SystemError` 与 P0.4 `std/cli` 已实施 · 2026-12-11
> **对应设计**：[std-capability-design.md](../design/std-capability-design.md)
> **当前范围**：`std/io` 的公开系统错误、系统调用失败迁移，以及
> `std/cli` 的命令行 schema、解析、typed matches、help 与错误契约。

## 摘要

API-1 把 S0 建立的分类探针变成 `std/io` 的公开 `SystemErrorKind` /
`SystemError`，并迁移系统标准库里所有直接返回 `last_error_message()` 的公开
失败路径。迁移后的错误保留稳定分类、raw code、operation、subject 和原始
诊断文本。`SystemError` 只属于 `std/io`，没有并入根 `std`。

S0 盘点的 112 处 `last_error_message()` 用点现为 **0**。地址/UTF-8/路径/
大小等领域校验仍返回原来的类型化错误或 String；它们没有被伪装成系统错误。

## 公开契约

`std/io` 暴露：

- `SystemErrorKind`：13 个稳定值，从 NotFound 到 Other；
- `SystemError.new(kind, operation:, raw_code:, subject:, detail:)`：
  供包外原生适配器构造结构化错误；
- `kind`、`raw_code`、`operation`、`subject`、`detail`；
- `is_retryable`、`is_temporary`；
- `Error.message`、`Error.source`。

字段仍是私有的。`std` 包内构造器
`from_errno` / `from_win32` / `from_winsock` 是 `protected`；Windows
Winsock 路径不再把 WSA code 当成 CRT errno 分类。根模块的
`last_error_message()` 保留为兼容 helper，但 `std/io` / `os` / `net` /
`proc` 的公开系统失败不再使用它。

## 迁移清单

基线统计来自 S0，覆盖每一个 `last_error_message()` 直接调用点：

| 模块 | 文件 | 基线用点 | 当前迁移 |
|---|---|---:|---|
| `std/io` | `stdio.koral` | 3 | stdin read、stdout/stderr write → CRT `SystemError` |
| `std/os` | `dir.koral` | 6 | create/remove/open/temporary directory → CRT 或 Win32 `SystemError` |
| `std/os` | `env.koral` | 6 | env mutation、cwd、hostname、current executable |
| `std/os` | `file.koral` | 13 | read/write、stat、sync、lock、pread/pwrite、seek |
| `std/os` | `fs.koral` | 13 | open/stat/path/link/permission/time/truncate/temp file |
| `std/net` | `tcp_listener.koral` | 7 | create/setopt/bind/listen/accept/address query |
| `std/net` | `tcp_socket.koral` | 25 | connect、option、address、shutdown、read/write |
| `std/net` | `udp_socket.koral` | 15 | bind、send/recv、connect、option、address |
| `std/net` | `unix_socket.koral` | 10 | Unix connect/bind/listen/accept/read/write |
| `std/proc` | `builder.koral` | 1 | spawn 的 Other；NotFound / PermissionDenied 也保留底层错误 |
| `std/proc` | `pipes.koral` | 3 | child stdin/stdout/stderr pipe |
| `std/proc` | `process.koral` | 8 | signal、wait、try_wait、output drain |
| `std/proc` | `signal.koral` | 1 | raise signal |
| `std/proc` | `utils.koral` | 1 | send process signal |
| 合计 | 14 个文件 | 112 | **0** 处直接 `last_error_message()` |

额外迁移 `net/lookup.koral`：`getaddrinfo` 失败过去只有自定义 String，
现在是 resolver-domain `SystemError`。这不属于 S0 的 112 个 last-error 用点。

## 错误域与快照

运行时保持四个来源域：

| 域 | 使用面 | 构造路径 |
|---|---|---|
| POSIX / CRT errno | POSIX 系统调用、Windows `_read` / `_write` / `_wstat` 等 CRT 调用 | `from_errno` |
| Win32 last error | Win32 文件、进程、环境、pipe 与 handle API | `from_win32` |
| Winsock | socket create/connect/bind/accept/io/option | `from_winsock` |
| resolver | POSIX `gai` / Windows Winsock resolver | 内部 resolver capture + `SystemError.new` |

`koral_runtime.c` 在失败点保存 raw code 和对应文本：

- CRT 路径立即快照 `errno` 与 `strerror`；
- Win32 / Winsock 路径立即快照各自 code 与 `FormatMessage` 文本；
- custom timeout/refusal 文本仍是一次性 TLS snapshot；
- cleanup `close`、free、锁释放不会把已保存 code/detail 换成另一条失败；
- socket reactor 把 Windows Winsock code 保存在独立 TLS，而不是只复制进
  CRT `errno`。

纯分类函数仍是：

- `__koral_system_error_kind_errno`
- `__koral_system_error_kind_win32`
- `__koral_system_error_kind_winsock`
- 内部 `__koral_system_error_kind_resolver`

## 分类与 retry 语义

| kind | POSIX errno 代表 | Win32 代表 | Winsock / resolver 代表 |
|---|---|---|---|
| NotFound | `ENOENT` | file/path not found | resolver host/data not found |
| PermissionDenied | `EACCES`, `EPERM` | access denied/sharing/privilege | `WSAEACCES` |
| AlreadyExists | `EEXIST` | file/already exists | — |
| InvalidInput | `EINVAL`, `ENAMETOOLONG`, `EISDIR` | invalid parameter/name/handle | `WSAEINVAL`, `WSAEFAULT`, `EAI_*` bad argument |
| Interrupted | `EINTR` | operation aborted | `WSAEINTR` |
| TimedOut | `ETIMEDOUT` | wait/error timeout | `WSAETIMEDOUT`, resolver temporary failure |
| WouldBlock | `EAGAIN`, `EWOULDBLOCK`, `EINPROGRESS`, `EALREADY` | I/O/lock pending | corresponding `WSAE*` |
| ConnectionRefused | `ECONNREFUSED` | — | `WSAECONNREFUSED` |
| ConnectionReset | `ECONNRESET`, `ECONNABORTED` | — | reset/aborted/not-connected |
| BrokenPipe | `EPIPE`, `ENOTCONN`, `ESHUTDOWN` | broken/no-data pipe | `WSAESHUTDOWN` |
| AddressInUse | `EADDRINUSE` | address already associated | `WSAEADDRINUSE` |
| Unsupported | not supported / sys / address family | not supported/not implemented | unsupported option/protocol/address family |
| Other | 未识别 | 未识别 | 未识别 |

`is_retryable` 覆盖 Interrupted、TimedOut、WouldBlock、ConnectionRefused 与
ConnectionReset。`is_temporary` 收敛为 Interrupted、TimedOut、WouldBlock。
分类之外的原始 code 仍可由 `raw_code` 判断。

## IoError 与领域错误

`IoError.InvalidUtf8`、`WriteZero`、`UnexpectedEof` 保持不变。
accept 的 deadline 仍是 `IoError.TimedOut`；socket `read` / `write` 的系统
timeout 先捕获并耗掉 `SystemError` snapshot，再按既有公开语义返回
`IoError.TimedOut`。其它 socket syscall 失败直接返回 `SystemError`。

负 offset、非法地址、空 UDP buffer、负 timeout、路径/地址解析、glob 语法、
进程 detached 状态与 Piped stdin 等不是系统调用错误，仍保持各自的 String /
typed/domain error。

## Error source 链

`SpawnError` 保留 NotFound / PermissionDenied / Other 分类，并增加
`SystemError` cause payload；`source()` 返回该 cause。`RunError.Other` 保留
program wrapper 和 String/Error cause，`source()` 返回底层
`SpawnError`、`SystemError` 或领域 String。`RunError.Timeout` 仍无 source，
因为它是 command policy deadline，不是底层 syscall root failure。

因此典型 `Command.run` spawn 失败链是：

```text
RunError -> SpawnError -> SystemError
```

## 验证

`tests/runtime-cases/system_error_classify_pin.c` 现在钉住：

- POSIX / CRT errno 分类和 unknown fallback；
- errno capture 的 raw code/detail snapshot；
- Windows Win32 文件/锁/管道分类与 capture；
- Winsock connection/timeout/address 分类、独立域 capture；
- Win32 / Winsock code 不交叉解释。

`tests/compiler-cases` 增加或扩展：

- `system_error_api_test.koral`：构造、全部 accessor、message、retryability、
  Error source；
- `os_file_info_test.koral`：missing file → `SystemError.NotFound` 与 context；
- `net_tcp_test.koral` / `net_lookup_host_test.koral`：connect/resolver 映射；
- `proc_spawn_error_test.koral` / `proc_run_error_partial_test.koral`：
  typed wrapper、三层 source chain。

API-1 生成页为：

- `docs/api/std/io.md`；
- `docs/api/std/proc.md`；
- `os` / `net` / root 签名页已重新生成并由 `--check` 校验无变化。

## API-1 不变量

- `SystemError` 只位于 `std/io`，根 `std` 不导出。
- 未增加 manifest module。
- validation / parse errors 不强制改为 `SystemError`。
- timeout 的既有 `IoError.TimedOut` 语义保留。
- raw code 保持 `Option[Int]`；错误码域不会丢失。
- 任何公开系统失败的 `SystemError` snapshot 都在下一次 syscall 前捕获。
- API-2 / P1 / P2 API 不包含在本次实现中。

## API-4：`std/cli`

`std/cli` 使用 spec builder 与 typed handle 分离的公开模型：

- `CliFlagSpec`、`CliOptionSpec[T]`、`CliArgumentSpec[T]` 负责 schema；
- `CliParser` 负责 subparser 注册、完整 argv 解析与 help 生成；
- `CliOption[T]`、`CliArgument[T]` 是注册后返回的类型化读取 handle；
- `CliMatches` 提供 `option_value` / `option_values` /
  `argument_value` / `argument_values`，不要求消费者先建立 String Dict；
- `CliOutcome` 区分 `Parsed`、`Help` 与 `Error`；
- `CliError` 实现 `Error`，`CliErrorKind` 提供稳定分类。

`CliValue` 的 P0 conformance 仅覆盖 `String`、`Int` 与 `Path`。用户类型
可以实现同一 trait；CLI parser 在读取结果前已经完成转换校验。

公开命令行语法固定为一套可测试规则：

- `-x`、`-abc`、`-o value`、`-ovalue`；
- `--flag`、`--option value`、`--option=value`；
- `--` 结束当前 parser 的 option 解析；
- option 可与普通 positional 交错；
- value option 终止短选项簇，簇尾剩余文本是完整 value；
- 单值 option 重复出现采用 last-value-wins；
- `.repeatable()` 保留全部 occurrence，顺序不变；
- root option 仅在 subparser 名之前有效；
- 不支持长选项缩写、自动 `--no-*`、逗号分隔多值或 response file。

`CliParser.parse(args())` 不打印、不退出。help 结果交给应用输出并返回 0；
parse error 的约定退出码为 2。`grep`、`koral` 与 `koralfmt` 已分别覆盖
复杂短选项、subparser、typed value、repeatable option/argument 以及自动 help。

验证包括：

- `std_cli_core_test.koral`：clusters、attached values、repeat、`--`、
  subparser、类型转换与错误分类；
- `std_cli_help_error_test.koral`：help 和诊断文本的逐项黄金断言；
- `samples/grep` 原有黄金测试；
- `toolchain/koral` 9 个工具链测试；
- `toolchain/koralfmt` 336 个 formatter 测试与 corpus gate。

生成 API 页为 [`docs/api/std/cli.md`](../api/std/cli.md)。
