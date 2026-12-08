# std capability implementation

> **Status**：S0 审计与内部分类探针已实施；公开 API 仍保持不变。
> **对应设计**：[std-capability-design.md](../design/std-capability-design.md)
> **当前范围**：P0-S0 的系统错误清单、运行时分类映射、测试钉与文档基线。

## 摘要

S0 只建立 `SystemError` 的实施证据，不暴露新的 Koral 公开声明。当前公开 `std/io`、
`std/os`、`std/net`、`std/proc` 签名与错误传播形态不变。

## 当前系统错误面

以 2026-12-08 的源码为基线，`last_error_message()` 在系统标准库面出现 112 次，其中
89 处直接构造 `Result.Error(last_error_message())`，其余 23 处被 `IoError.Other`、更高层
错误或中间分支包裹。

| 模块 | 直接 Result 字符串错误 | `last_error_message()` 总使用 | 入口文件 |
|---|---:|---:|---|
| `std/io` | 3 | 3 | `stdio.koral` |
| `std/os` | 29 | 38 | `dir.koral`, `env.koral`, `file.koral`, `fs.koral` |
| `std/net` | 46 | 57 | `tcp_listener.koral`, `tcp_socket.koral`, `udp_socket.koral`, `unix_socket.koral` |
| `std/proc` | 11 | 14 | `builder.koral`, `pipes.koral`, `process.koral`, `signal.koral`, `utils.koral` |
| 合计 | 89 | 112 | 14 个实现文件 |

## 每文件覆盖

| 文件 | 当前公共操作面 |
|---|---|
| `std/io/stdio.koral` | `Stdin.read`、`Stdout.write`、`Stderr.write` |
| `std/os/dir.koral` | 建目、递归建目、删目录、建临时目录 |
| `std/os/env.koral` | 环境写入、删除、CWD、hostname、current_exe |
| `std/os/file.koral` | stat、sync、锁、pread/pwrite、Reader/Writer/Seeker |
| `std/os/fs.koral` | 文件与路径操作、权限、时间、链接、临时文件 |
| `std/net/tcp_listener.koral` | bind、listen、accept、local address |
| `std/net/tcp_socket.koral` | connect、keepalive、socket option、shutdown、timeout、read/write |
| `std/net/udp_socket.koral` | bind/send/recv、connect、地址、broadcast、timeout |
| `std/net/unix_socket.koral` | Unix connect/bind/accept、shutdown、read/write |
| `std/proc/builder.koral` | spawn 分类中的底层系统错误 |
| `std/proc/pipes.koral` | StdinPipe/StdoutPipe/StderrPipe 读写 |
| `std/proc/process.koral` | kill/signal/wait/wait_output/try_wait |
| `std/proc/signal.koral` | raise_signal |
| `std/proc/utils.koral` | send_process_signal |

## 错误来源域

当前消息看似统一，底层来源实际分四种：

1. **POSIX errno**
   - 大多数 Unix 文件、进程、网络操作直接保留 `errno`。
2. **Windows Win32 last error**
   - 文件、目录、进程与转换路径在运行时记录到 TLS `s_win32_last_error`。
   - `last_error_message()` 读取一次后清掉该记录。
3. **Windows Winsock**
   - socket shim 把 `WSAGetLastError()` 折进 `errno`。
   - 调用 Koral 时已丢失“这到底是 CRT errno 还是 WSA code”的来源域。
4. **custom text**
   - 超时、拒绝与没有自然系统码的失败只写 `s_custom_error_text`。
   - 它是一次性消息，没有 raw code，也无法独立分类。

这些来源不能共用一个无域 raw code：相同整数在 Win32、Winsock 和 POSIX
不表示相同错误。API-1 的捕获构造器必须保留来源域，且在失败 syscall 后立即调用。

## 首轮分类映射

`std/koral_runtime.h` 现在提供 C 内部分类值；它们是实现探针，不是 Koral 公共 API。
`std/koral_runtime.c` 提供三个纯函数：

- `__koral_system_error_kind_errno(code)`
- `__koral_system_error_kind_win32(code)`（Windows）
- `__koral_system_error_kind_winsock(code)`（Windows）

首轮映射只固定候选 API 中已有的稳定集合：

| kind | POSIX errno 代表 | Win32 代表 | Winsock 代表 |
|---|---|---|---|
| NotFound | `ENOENT` | `ERROR_FILE_NOT_FOUND`, `ERROR_PATH_NOT_FOUND` | 暂不映射 |
| PermissionDenied | `EACCES`, `EPERM` | `ERROR_ACCESS_DENIED` | `WSAEACCES` |
| AlreadyExists | `EEXIST` | `ERROR_FILE_EXISTS`, `ERROR_ALREADY_EXISTS` | 暂不映射 |
| InvalidInput | `EINVAL`, `ENAMETOOLONG`, `EISDIR` | `ERROR_INVALID_PARAMETER`, `ERROR_INVALID_NAME` | `WSAEINVAL`, `WSAEFAULT` |
| Interrupted | `EINTR` | `ERROR_OPERATION_ABORTED` | `WSAEINTR` |
| TimedOut | `ETIMEDOUT` | `WAIT_TIMEOUT`, `ERROR_TIMEOUT` | `WSAETIMEDOUT` |
| WouldBlock | `EAGAIN`, `EWOULDBLOCK`, `EINPROGRESS`, `EALREADY` | `ERROR_IO_PENDING`, `ERROR_LOCK_VIOLATION` | `WSAEWOULDBLOCK`, `WSAEINPROGRESS`, `WSAEALREADY` |
| ConnectionRefused | `ECONNREFUSED` | 暂不映射 | `WSAECONNREFUSED` |
| ConnectionReset | `ECONNRESET`, `ECONNABORTED` | 暂不映射 | `WSAECONNRESET`, `WSAECONNABORTED` |
| BrokenPipe | `EPIPE`, `ENOTCONN`, `ESHUTDOWN` | `ERROR_BROKEN_PIPE`, `ERROR_PIPE_NOT_CONNECTED` | `WSAESHUTDOWN` |
| AddressInUse | `EADDRINUSE` | `ERROR_ADDRESS_ALREADY_ASSOCIATED` | `WSAEADDRINUSE` |
| Unsupported | `ENOTSUP`, `EOPNOTSUPP`, `ENOSYS`, `EAFNOSUPPORT` | `ERROR_NOT_SUPPORTED` | `WSAEOPNOTSUPP`, `WSAEAFNOSUPPORT` |
| Other | 未识别或无候选稳定分类 | 未识别 | 未识别 |

映射函数只依赖显式传入的 code，不读取 last-error TLS，不修改 `errno`，也不改变
`last_error_message()`。API-1 可以在完成兼容评审后使用这些函数。

## 尚未冻结的边界

1. `ENOTDIR`、`EISDIR`、`ENAMETOOLONG`、`ENOSPC` 等是否应得到独立 kind，还是保留
   `InvalidInput` / `Other` 加 raw code。
2. `Interrupted`、`WouldBlock`、`TimedOut` 的 `retryable` / `temporary` 分层还未实现；
   S0 只映射 kind。
3. custom text 类错误没有 raw code；API-1 要决定 `raw_code = None()` 的语义。
4. Windows 部分 typed socket-option helper 当前只返回 `-1`；API-1 迁移时必须同时快照
   WSA code，不能继续依赖可能过期的 last error。
5. `SpawnError` / `RunError` 目前只保存 message；让 `source()` 返回底层
   `SystemError` 会改变公开 enum/错误链设计，必须单独审核。

## 验证

`tests/runtime-cases/system_error_classify_pin.c` 钉住：

- POSIX / CRT errno 的稳定映射与 unknown fallback；
- Windows Win32 文件/锁/管道映射；
- Winsock connection/timeout/address mapping。

`scripts/verify.sh` 在 runtime stress 阶段编译并运行该探针。此阶段不依赖生成 Koral
代码，因此可在双编译器之前发现映射漂移。

## S0 不变量

- `std/koral.json` 不新增模块。
- `std/**/*.koral` 不新增或修改公开声明。
- `docs/api/std` 不发生签名页变化。
- `last_error_message()` 的公开行为保持不变。
- 新增 C 符号仅供运行时探针和未来 protected Koral 构造器使用。
