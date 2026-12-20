# bootstrap 产品化 —— 约束与裁定

> **状态（2026-12-20）**：主实现已经能通过自编译固定点检查，但从干净源码启动仍依赖
> `compiler-reference/` 的 Swift 编译器。目标是把日常构建、发布和验证切到 **Koral 自己发布的
> stage0**，随后归档并删除 legacy Swift 实现。迁移尚未完成，当前路径仍以本文和
> `scripts/verify.sh` 为准。
>
> 这里的“完全自举”不是“没有 bootstrap”。任何编译器都需要一个可运行的可信启动根；Koral
> 要删除的是第二份 Swift 语言实现，不是隐藏地回到不受控的 PATH、浮动 `latest` 或未审计
> 二进制。

## 边界（明确不做）

- **跨实现生成 C 字节一致**不作为目标。两个编译器给 `DefId` 编号的规则不同，
  产物不可能逐字节相同；对拍的是行为（接受/拒绝、stdout、退出码）与诊断文本。
  自举构建内 stage2/3 仍要逐字节一致，这不是跨实现对拍。
- `--no-std` 是独立议题。
- 不借这个项目加语言特性。
- seed 迁移只改变编译器启动与验证链，不顺带改变语言、runtime ABI 或测试预期。

## 硬性约束

| 规则 | 含义 |
|---|---|
| **行为零变化 / 诊断文本一字不变** | 套件断言精确子串，不得改变（除非用户明确要求行为变化） |
| **不能绕过 / 不硬编码** | 不得用特例表、魔法数字或假实现来过关 |
| **不选最容易通过的办法** | 不得选省事的做法让问题恶化 |
| **一处处手工改** | 禁止盲改正则，逐处手工改 |

（其余仓库级规则见 [`identity-matching-tracking.md`](identity-matching-tracking.md) §2。）

## 信任边界

**测试 harness 永远由独立的 stage0 编出来，绝不由被测实现编。** 否则被测实现里的
codegen 缺陷会污染本该抓住它的那个东西。这条写进验证链第 0 步。

当前 stage0 是冻结的 Swift compiler；切换后，stage0 是上一版已发布、精确钉住的 Koral
compiler。两种实现不能混进同一次结论：stage0 负责编出 stage1、测试 runner 和普通工具链，
stage1 才是被测实现。

## 结论：先移除 Swift 依赖，再考虑归档实现

Koral 已满足“编译器用 Koral 写、能稳定编译自己”这半个前提；尚缺的是：

1. 能被干净机器取得且校验过的 stage0 发行产物；
2. 完整的三阶段构建和 release provenance；
3. 对新语法 / 新 metadata / runtime ABI 的向后兼容窗口；
4. 在 Swift oracle 退出后仍然足够强的行为、运行时和固定点门禁。

因此当前不能直接删除 `compiler-reference/`。正确目标是把它先从**构建关键路径**移出，
保留为短期可选 oracle；随后再从仓库产品面删除。行业项目通常不是取消 seed，而是把一个旧
语言实现替换成一个版本固定的上一版发布编译器。

### 业界做法对照

| 项目 | 启动根 | 固定点 / 兼容经验 | 对 Koral 的启示 |
|---|---|---|---|
| [Rust](https://github.com/rust-lang/rustc-dev-guide/blob/master/src/building/bootstrapping/intro.md) | [`src/stage0`](https://github.com/rust-lang/rust/blob/master/src/stage0) 精确锁 beta 编译器、平台文件和 SHA-256 | stage1 用于开发，release/full bootstrap 再做更高阶段；`cfg(bootstrap)` 隔离 stage0 尚不支持的语法 | 维护可验证 manifest；升级 seed 单独提交 |
| [Go](https://github.com/golang/go/blob/master/src/cmd/dist/README) | 由支持版本的旧 Go 构建 `toolchain1`，再由 `toolchain1` 生成 `toolchain2/3` | 比较 `toolchain2/3`，不是强求旧 seed 与当前输出逐字一致；[rebuild 流程](https://github.com/golang/website/blob/master/_content/blog/rebuild.md)还做发布重建 | stage0 可旧，固定点看 stage2/3；重建报告可作为 release 证据 |
| [GCC](https://gcc.gnu.org/install/build.html) | 宿主 C/C++ compiler 构建 stage1 | 默认 bootstrap 构建三阶段并比较 stage2/3 | 固定点失败必须阻断发布 |
| [OCaml](https://github.com/ocaml/ocaml/blob/trunk/BOOTSTRAP.adoc) | 仓库保留可运行的 boot compiler/runtime | 对字节码、ABI 和 primitive 演进采用先兼容、再切换、最后删除旧面的顺序 | metadata / ABI 迁移要有两个阶段，不能与 seed 升级混成一个改动 |
| [Zig](https://codeberg.org/ziglang/zig-bootstrap/src/branch/master/README.md) | 最小 `zig1.wasm → C` 冷启动路径，再用 Zig 自举 | “无预装 Zig”通过最小 C 编译根实现，不等于没有 seed | 只有明确需要离线冷启动或新平台恢复时，才保留额外 C / 最小 VM 根 |
| [TypeScript v5.9.3](https://github.com/microsoft/TypeScript/blob/v5.9.3/CONTRIBUTING.md) | npm 上固定版本的 LKG / 上一版 compiler | LKG 只在稳定门槛后提升，不把任意日常产物覆盖为 seed | stage0 promotion 应是显式、可审查、可回滚的维护动作 |

结论不是照抄其中一种。Koral 的常规选择应是 **Rust/Go/TypeScript 式的上一稳定版 stage0**；
Zig/OCaml 式冷启动资产只在“无网络源码构建”或“新平台没有可运行 stage0”成为硬要求时再加。

固定点也不是独立信任证明：同源实现可以把同一种错误稳定地复现。当前的 Swift oracle
降低了这个风险；退役后需要由手写预期、旧版兼容对拍、runtime probes 和独立重建共同接替。
这也是 Thompson 的 [“Trusting Trust”](https://dl.acm.org/doi/10.1145/358198.358210) 与
[Diverse Double-Compiling](https://arxiv.org/abs/1004.5548) 给出的边界。

## 当前可行性评估

| 项目 | 当前状态 | 判定 |
|---|---|---|
| Koral 编译器编译自身 | 已有 stage1→stage2→stage3 固定点、确定性 hash seed 和 dangling-call scan | **已具备** |
| 无 Swift 的工具 / runner 构建 | 当前自举二进制可以编出 runner 和工具链，但还不是发布接口 | **技术可行** |
| 可复现 stage0 | 仓库尚无 tag、bootstrap manifest、host artifact、checksum 或签名/provenance | **阻塞项** |
| 默认构建路径 | `scripts/verify.sh`、runner、`koral` 工具仍硬编码 Swift seed 或其路径 | **待改造** |
| 独立行为 oracle | Swift differential 很强；手写预期与 runtime probes 已有，但尚未定义 Swift 退出后的完整替代合同 | **待迁移** |
| 新平台 cold start | 当前 driver 以 host/target 相同为前提 | **按需适配** |

结论：**能移除 `compiler-reference/`，但现在删除不安全。**先发布并固定 Koral stage0，
把 Swift 从构建关键路径切掉；只有 oracle / release / 回滚证据完成后，才删除第二份实现。

## Koral 的目标构建图

```text
stage0 Koral N（固定版本、URL、平台、SHA-256、签名）
  ├─ build tests/compiler-runner
  ├─ build toolchain/*
  └─ build current compiler -> stage1
                              └─ build current compiler -> stage2
                                                       └─ build current compiler -> stage3
```

验收点：

1. stage0 是上一版发行 `koralc`，只从 pin manifest 取得；不使用 PATH 中的 compiler，也不使用
   当前 checkout 已生成的 `bin/compiler/koralc` 作为隐式 seed。
2. stage1 是当前源码的主要行为门；stage0 构建的 runner 永远不由 stage1 替换。
3. stage2 与 stage3 生成的 compiler C 必须字节一致；现有 `KORAL_HASH_SEED` 固定策略保留。
   stage1 与 stage2 由不同编译器生成，C 文本不同不构成失败。
4. stage2 / stage3 二进制仍要跑共享套件、sample、stdlib 和结构性 C pins。
5. release 推广 stage2 产物；stage3 只负责证明固定点和可替换性。若 stage2/3 不一致，
   只查明并修复差异，不通过 strip、路径替换或生成时间规整把失败掩掉。

## 必须做的适配

| 面 | 切换前必须补齐 | 完成后的状态 |
|---|---|---|
| **stage0 产物** | 新增 bootstrap manifest：版本/tag、源码 commit、目标平台、URL、大小、SHA-256、签名/签名者、可复现构建 flags；下载器必须校验缓存，失败不得回退 | 发行产物替代 SwiftPM binary 成为启动根 |
| **构建入口** | `scripts/verify.sh` 改为 stage0→stage1→stage2→stage3；stage0 只来自 manifest / 显式 `KORAL_STAGE0` | 干净树不再执行 `swift build` |
| **compiler 解析顺序** | `toolchain/koral/cmd_build.koral` 的 `compiler-reference` fallback 改为校验后的 stage0 cache；错误信息必须说明如何拉取/固定 stage0 | `koral build/check/test` 不探测 Swift compiler |
| **测试 runner** | 把 `bootstrap|swift|differential` 重构或兼容为 `stage0|current|compat-diff` 等实现无关名称；至少保留旧 flag alias 一个发布周期 | runner 的实现语言不再决定 CLI |
| **C 编译器发现** | `compiler/koralc/driver/run.koral` 不再把 Swift toolchain 当必需前置；`clang` 是显式依赖，可保留 Swift 目录仅作可选已安装工具位置 | 构建前置为 `clang` + Git + stage0，不要求 Swift |
| **release/CI** | 生成并发布每个平台的 stage0 候选、checksum、签名/provenance；PR 跑 stage0→stage1，release 跑干净 full bootstrap 和至少一次独立重建 | stage0 promotion 是专门变更，普通 PR 不覆盖它 |
| **行为 oracle** | Swift differential 在 N/N+1 双跑；同时加强 `// EXPECT*`、运行时 C probes、样本、stage0 兼容子集和 stage1/stage2 行为对拍 | Swift 退出后，手写 oracle + 旧版兼容对拍 + 自举固定点共同取证 |
| **跨平台** | 按 build/host/target 分开记录 stage0；新平台先在可运行平台生成 native stage0，再转交目标机；同一 target 的 std/runtime 必须由当前 compiler 重建 | stage0 是 host executable，不是 target artifact |

### 编译器自身源码兼容规则

stage0 只能理解上一版语言。`compiler/`、`std/` 和 stage1 必须编译的工具源码因此要满足
**上一发行版的 bootstrap 子集**：

1. 先发布“能理解新语法但仍能被旧版编译”的 bridge 版本；
2. 下一次 stage0 pin 推进后，才可在编译器源码里使用新语法；
3. metadata、bytecode、runtime ABI 先双读，再过渡期写旧格式，发布下一版后才切默认并删旧面；
4. 语言、runtime ABI、seed 升级分别提交；一个 PR 不同时改三者。

这条尤其约束编译器自身的导入语法、parser token、AST / MIR 文件格式和 std API。
不能因为“最终版本能编译自己”就让唯一可运行的 bridge 失去启动点。

## 迁移节奏

### 发布 N：建立 bridge

- 仍保留当前 Swift seed，不删除任何恢复路径。
- 产出 stage2 Koral compiler，验证 stage2→stage3 固定点并跑全门。
- 发布该版本的 host artifacts、hash、签名/provenance；冻结为下一版候选 stage0。
- `scripts/verify.sh` 同时跑“Swift→current”和“released Koral→current”，比较结果。

### 发布 N+1：切换默认

- 默认 `verify.sh`、quick start、工具链解析和 release job 使用 N 的 stage0。
- stage0 独立构建 runner / toolchain，不能回退到当前 stage1。
- Swift 路径变为显式兼容开关，只用于 differential oracle 和故障恢复。
- 至少在三个干净 host 上完成一次无 Swift 的 full bootstrap。

### 发布 N+2：归档并删除 Swift

删除前至少连续两个 release / full-bootstrap 周期满足：

- manifest 中的 stage0 可以独立获取、校验、签名验证并离线缓存；
- source tarball 的构建说明不提 Swift 前置依赖；
- stage2/3 字节固定点、全部测试、sample、runtime pins、toolchain gates 全绿；
- 公开执行过至少一次可重复重建；
- Swift-only CLI、路径、文档、SwiftPM package 和 `compiler-reference/` 引用已清零；
- 历史 tag 和归档位置保留，可用于事故分析；删除源码不等于删除构建证据。

### 冷启动与离线构建

主线不建议把 100 MB 级 native binary 或生成 C 直接提交进 Git。若项目承诺“完全离线”、
“无任意旧发行物”或新架构 cold start，再单独提供：

- 固定为发行版本的 bootstrap C / wasm source archive，或
- 可由系统 C compiler 编译的最小 interpreter / compiler。

两者都仍是 stage0，只是比完整 Swift implementation 更小、更可审计。不要为了仓库来源单一而
继续维护第二套完整语义实现。

## 被否掉的方案

### 过度实例化：不用 DCE，改物化

候选之一是靠死代码消除（DCE）收掉过度实例化。**否掉，改做「泛型 tool block 物化」**：
DCE 是在下游擦症状，物化规则才是根因。

两个引用图上的坑，与路线无关：

- mono 的 `FunctionDecl` body 是**占位**，真身要走 `get_concrete_function_body`。
- `Symbol` 既当引用又当类型引用，遍历引用图时会重复访问同一个节点。

**泛型 tool block = generic extension template，调用期物化。** 不是「声明期就算完」。

### witness-per-instance，而不是把 bootstrap 的 fallback 搬进 Swift

跨编译器分歧时评估过两条路：

| 路线 | 做法 | 结论 |
|---|---|---|
| A | 把 bootstrap 的 fallback 逻辑移植进 Swift | ❌ 否掉——两份实现两套 fallback，分歧只会更多 |
| B | 每个实例一份 witness（rustc 的 `Instance` 模型） | ✅ 采用 |

B 是 rustc 的做法：witness 按**实例**记，不是按 trait 记。

### 布局键不给单态化实例再拼一次实参

`layout_key_for_def_id` 里「带实参的 nominal 一律拼上实参」看着更单射，**否掉**：
单态化实例的 `name` **就是** `make_layout_name` 的产物，实参已经在名字里了，再拼一次
同一组实参数两遍，同一个类型会因到达路径不同拼出两个键，生成 C 直接编不过。
实例带实参时不二次拼接是正确规则，不是漏。

### 不用「碰撞加后缀」处理 C 名冲突

oracle 侧曾有 `uniqueCIdentifier`（冲突就加后缀）与 `detectCIdentifierConflicts`，
**零调用**，是个看着在兜底的死件，已删除。**否掉把这套接上**：改名会把两个 Koral 名字
落到同一个 C 名这件事**藏起来**。要补就补**检出**，不补改名。

## panic 的判定方法

**可达的 panic 不得变成面向合法输入的用户诊断。** 一个 panic 如果能被合法输入触发，
那是缺陷；改成报诊断等于把缺陷藏起来。判定分三类：

1. **流水线不变量** —— 不可由合法输入触发，保留 panic。
2. **可由合法输入触发** —— 缺陷，必须修。
3. **内部 API 误用** —— 保留 panic。

## 技术约束

- **vtable 头字段名是 `_Base`，不是 `base`。** 曾经撞过名，故改名并做过双重不撞证明；
  该字段是**布局用**，任何地方都不得按名字读它。
- **vtable 槽序是父 trait 在前。** sema 与 mono 一个按 LIFO（self 在前）一个按父在前，
  两边不一致会让 `methodIndex` 取错。统一**父在前**。
- **用户不该看见 `struct#N`。** `struct#N` / `enum#N` 是身份拼法（`stable_type_key`
  的 `S#N` / `E#N`），不是显示名。显示路径一律读声明名，id 拼法只是最后兜底。
- **`Fn(..)` 与 `(..) -> ..` 不是缺陷。** `Fn(..)` 是身份键拼法，`(T1, ..) -> R` 是显示拼法，
  分离是有意的。
- **prelude 的边界是包身份**（`package_id_for_kind(.Std())` /
  `Driver.packageID(for:packageName:)` 铸的那一个），不是模块路径拼写。
  根模块是「该包里的单段模块」——结构属性，不是拼写。
  （设计侧的「prelude 是显式绑定」见 [`../design/name-resolution.md`](../design/name-resolution.md)
  「prelude 是一条显式绑定」，此处只记实现边界。）
- **`substitute_type` 不展开名义类型。** 替换是**类型表达式**上的遍历；声明图可以有环
  （一个 nominal 的成员转一圈指回它自己），展开声明就会不返回，还会让一个纯外观的函数
  改到它碰到的每个 nominal。实例化成员的具体化在 monomorphization 里做。

### C 标识符转义：一份规则，两端共用

`sanitize_codegen_identifier` 只把 **Koral 标识符**变成合法 C 标识符。
**已经是 C 符号**的拼写不经过它：

- 声明上写的 `cname`（含 Monomorphizer 铸的 mangled name）—— 原样使用。`cname` 就是最终拼法。
- foreign 声明的**名字本身就是 C 符号** —— 原样使用。
- 编译器自造的名字（`__koral_*` / `__mir_*`）—— 原样使用。

字符类是 **ASCII**（`[A-Za-z0-9_]`），逐 **scalar** 判定：C 标识符只有 ASCII，非 ASCII
要变成 `_`，一个字素簇产生几个下划线两端必须一致。关键字转义前缀 `_k_` 只挡**独立**
标识符撞关键字，所以组合成名 `Type_method` 之后两端都削一次。

### 布局键：一份实现，在类型上单射

只有 `CompilerContext.get_layout_key`（`mono/mono_types.koral` 曾有一份拼写不同的副本，
已删）。布局键给单态化的 C 实体命名，也当类型相等谓词用，所以必须**单射**——两个类型
共用一个键就是一个 C 符号。函数类型带签名**且带参数个数**（裸的 `Fn_<params>_<ret>`
拼接是二义的：`() -> R` 与 `(R) -> I` 都拼成 `Fn_R_I`），借用不并进拥有
（`BR_` / `MBR_` 对 `R_` / `MR_`）。

## 角色分工

### 当前桥接期

- `compiler/` —— **主实现**，所有语言与实现改动首先落在这里。
- `compiler-reference/` —— 冻结的 Swift 实现，当前兼任 reference oracle、构建种子和恢复路径。
  它不是开发目标；删除前不能拆掉三项证据中的任一项而不补替代。

### 目标态

- `compiler/` —— 唯一产品实现，验证链只依赖 Koral stage0。
- stage0 发行物 —— 签名/钉住的上一稳定版，只负责启动和构建可信 harness。
- reference oracle —— 手写行为预期、stage0 兼容对拍、stage1/stage2 行为、固定点和 runtime
  probes 共同承担；不再依赖 Swift 语言实现。
- `compiler-reference/` —— 在删除闸门满足后归档；历史 tag 保留。

固定点只能证明“编译器在自身输出下稳定”，不能单独证明“语义正确”，所以 Swift 退出不是
简单删目录，而是把 oracle 职责先迁移、再删实现。

详见 [`developer-guide.md`](developer-guide.md) "Compiler roles" 与
[`../../compiler-reference/README.md`](../../compiler-reference/README.md)。

## 开放缺口

- **`sanitize` 不是单射。** `a-b` 与 `a_b` 都变成 `a_b`，两个 Koral 名字可能落到同一个
  C 名。两端都既不检出也不改名，会以链接期重复符号的形式暴露。要补就得两端同加**检出**
  （改名会把冲突藏起来，见上文被否掉的方案）。

## 参考

- 验证链的权威定义：[`../../scripts/verify.sh`](../../scripts/verify.sh)。
- 差分预言机契约：[`../../tests/README.md`](../../tests/README.md)。
- 身份匹配改造记录：[`identity-matching-tracking.md`](identity-matching-tracking.md)。
