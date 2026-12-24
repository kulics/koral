# samples 能力验证 —— 判据、缺口与被否的下沉

> **状态**：`cat`、`sha256sum`、`expr-eval`、`grep`、`grep-j` 已落地；独立 `http`
> sample 尚未添加。
> 五个样例都有独立清单、构建目标与 `koral test` 验收。
> `grep` 的 stdin/stdout 流句柄与 `grep-j` 的 sendable 并发面均已落地并入 std；
> `std/http`、`std/tls`、`std/mime` 与 `std/websocket` 的实现和测试已经存在；未决
> 只剩 `http` integration sample 的程序形态，以及 grep-j 有序收口是否迁移到 `TaskPool`。
> 本文记**当前**的判据与裁定。

## 为什么用样本

语言能力靠**真实样本程序**验证，不靠单点用例。样本要长到能撞出抽象边界。

**抽象不提前：第一个抽象等第二个用例。** 只有一个用例时，抽象是猜的。

## 分界判据：下沉 `std` 还是留在 sample

四条都满足才下沉：

1. **两个以上用例**都要它（不是「以后可能要」）。
2. 它的**名字与签名**能按 [`../design/std-api-design.md`](../design/std-api-design.md) 的契约定下来。
3. 它不依赖 sample 的领域概念。
4. 它在 `std` 现有面里**确实没有**——先把 std 全表翻完再宣称缺口。

> **踩过的坑**：`make_bytes` 早就在 std 里，却按「缺一个字节构造」开了下沉候选。
> **宣称缺口前先把 std 的完整 API 表翻一遍。**

## 验证

每个样本必须有**黄金参照**（golden reference）并**逐字节对拍**，不能只看退出码。
每个目录都是独立 Koral 包：

- `koral.toml` 用 `[main]` 声明生产模块、用 `[modules.test]` 声明测试模块；
- `koral build` 把被测程序写入该包的 `.build/`；
- `koral test` 自动选择 `"test"` 模块，产物和测试都不依赖仓库根的 `bin/`；
- 测试进程由 Koral 写入/读取输入并启动被测程序，不再依赖 `printf`、管道或 shell
  `grep` 做验收。

`scripts/verify.sh` 逐包执行 `koral check`、`koral build` 和 `koral test`。
`expr-eval` 也用进程级测试喂入 `1+2*3` 与 `quit`，不再把样例冒烟留在 shell 中。

## 被否掉的下沉

- **密码学算法实现不下沉。** sha256sum 只消费 `std/crypto` 的 `Digest` trait
  与 reader helper；压缩算法与 platform backend 不进入样例。

## 命名裁定：自由函数动词在前

自由函数**动词在前**：`create_dir` / `read_file` / `encode_hex`。
（方法名的 `into_*` / `to_*` / `as_*` 契约是另一回事，见
[`../design/std-api-design.md`](../design/std-api-design.md)。）

## 已知语言 / std 缺口

样本做下去会撞到的真缺口（不是抽象候选）：

| 缺口 | 影响 |
|---|---|
| **任务生命周期已补齐** | Thread[T] 直接重放单任务终值；run_task_scope 提供词法 child 收口，channel 仍承接事件流 |
| **应用网络 sample 尚未添加** | `net`、`http`、`tls`、`mime`、`websocket` 能力已在 std；sample 还需把它们与取消、虚拟线程和流式输入组合起来 |

## 各样本要点与坑

### `sha256sum`（已落地）

文件 CLI / 流式。黄金参照是 NIST 向量。

样例只负责打开文件、调用 `Sha256.digest_from_reader` 并格式化输出；不再携带
SHA-256 压缩实现。这个边界让 NIST 向量同时覆盖公开 std 后端和样例的文件
streaming，避免把 consumer 当成独立密码学实现。

### `cat`（已落地）

字节流复制 + 多文件。黄金参照是 `coreutils cat`。

### `grep`（已落地）

ERE 匹配 + stdin / 文件行流 + 多文件前缀。黄金参照是 **`grep -E`**
（期望值取自 `grep -E` 的输出；用 BRE `grep` 当参照会把方言差异当成实现缺陷）。

- flag 面：`-n -i -v -c -l -L -h -o -q -x -w -r` 与可重复的 `-e PATTERN` / `-f FILE`、
  数字选项 `-A/-B/-C/-m`（簇写与分写皆可，`-C2`/`-C 2`）；短 flag 可簇写（`-in`）；
  上下文行按 GNU 格式（`:` 匹配行 / `-` 上下文行 / `--` 组分隔）；`-l` 对 stdin 沿用
  GNU 的 `(standard input)` 显示名；输出模式优先序 `-l`/`-L` > `-c` > 普通。
  与 GNU 的有意分歧记录在 `grep.koral` 头注（`-o`+`-v` 报用法错、`-o` 不跨模式去重）。

- **正则就是 `std/text` 的 `Regex`**（始终 POSIX ERE，`REG_EXTENDED`），`grep` 自己
  没有引擎；方言保真（尤其 Windows 侧手写回溯引擎）是 runtime 的债，对拍
  `grep -E` 时会露出来。
- 行流走 `BufReader(stdin())` / `BufReader(File)` 的 `read_line`：尾换行随行带回，
  **末行无换行原样回写**（`grep` 语义，也是字节保真的钉扎点）。
- 退出码：0 有匹配 / 1 无匹配 / 2 出错（坏模式、文件打不开）。

### `grep-j`（已落地）

并行版 grep，撞并发面。固定字符串匹配（`grep -F` 语义），与正则引擎解耦；
黄金参照 `grep -F`（期望值取自 `grep -F` 实测；本机 Git Bash 的 grep 3.0 在
`-Fi` 上 SIGABRT，`-i` 两例按语义手定）。45 例全绿，其中 5 例钉**并行不变量**。

- **拆法（裁定）**：两层——串行 `-F` 核心（`grep_stream`，每文件产出一个输出块 +
  matched）与并行外壳（`run_parallel`）分离。核心不碰线程，外壳不碰匹配语义；
  `-j 1` 与 `-j N` 走同一个核心，黄金用例双路同钉。
- **`-j NUM`**：worker 线程数，默认 `available_parallelism()`（下限 1）；`-j 0` 报
  `invalid count argument`。stdin 永远串行（单流无从并行）。
- **外壳形状**：`AtomicInt.fetch_add` 认领文件序号 + `FrozenList` 共享
  patterns/files/flags（`type sendable RunFlags` 快照）+ 每文件**恰一条**
  `FileOutcome`（`type sendable` 结构体，带 `Option[String]` 错误槽）。
  协调者按操作数序重排放大器回放输出块——stdout 与串行逐字节一致，不论
  worker 何时完成。**终止靠计数**（outcome 数 = 文件数），不需要哨兵消息或
  关闭序。错误文件在操作数序处截断：之前的块照发、之后的块丢弃、stderr 一条、
  exit 2，与串行逐字节一致（含 stderr）。
- **`-F` 扫描规则**（GNU 实测定型）：位置从左到右推进，命中才越过匹配尾——
  所以 `-w` 还能看到被未定界重叠遮住的出现（`a-a` 在 `a-a-a` 的 offset 2），
  `-Fo` 只打印非重叠的定界出现。空模式是零宽出现集（选中每行；`-o` 零输出；
  `-w` 按零宽位置判界，`a  b` 夹缝成立）。`-o`×`-w`：只打印词界定界出现。
- 与 GNU 的有意分歧记录在 `grep_j.koral` 头注（`-o`+`-v` 用法错、`-o` 按模式
  逐个打印不去重、`-m` 带末匹配的尾上下文、`-i` 仅 ASCII fold、`-j` 是扩展）。
- worker pool **仍是 sample 外壳而非重新实现 TaskPool**：`std/async` 已有
  `TaskPool`，但 grep-j 的协调器还必须按文件序回放、首错截断并维持单流 stdout。
  是否迁移由“TaskPool 是否能表达这些有序收口规则”决定，不再以“缺一个 pool”为由。

### `expr-eval`（已落地）

多模块 REPL，覆盖词法分析、递归下降、AST 和求值环境。`test/expr_eval_test.koral`
以真实进程方式验证表达式结果与退出握手；仍保留扁平多模块源码布局。

### `http`（独立 sample 尚未添加）

网络 + 并发整合（`net` / `async` / `sync` 三个面在样本里的第一次合流）。
阻塞式 socket 调用由现有虚拟线程挂起，Linux/macOS/Windows 的组内 poller 处理
epoll/kqueue/IOCP。HTTP/TLS/MIME/WebSocket、取消与流式协议能力已经落在 std；
当前缺口只是用一个端到端 sample 展示并 pin 它们如何组合，不是缺少协议实现。

## 基名策略：有意不合并

类型显示拼法表里有三套**基名**策略，它们语义不同，**有意不合并**——
合了会让两个不同的东西显示成一个。见
[`identity-matching-tracking.md`](identity-matching-tracking.md) §23.2。
