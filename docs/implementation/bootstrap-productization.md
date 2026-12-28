# bootstrap 产品化 —— stage0 与发布契约

> **状态（2026-12-26）**：默认 clean-start 已切到 pin 过的 native Koral stage0。
> `compiler-reference/` 已删除；`scripts/verify.sh`、`scripts/release-gate.sh`、项目工具和
> release workflow 不再构建或探测 Swift 编译器。

## 完全自举边界

“完全自举”不表示编译器没有启动根。每个编译器都需要一个可信的可运行起点。
Koral 的起点是上一版正式发布的 native `koralc`；这个起点必须可校验、可离线缓存，
且不得回退到 PATH 中任意二进制、浮动 `latest` 或忽略的 `bin/compiler/koralc`。

目标构建图：

```text
stage0 Koral N（manifest + immutable native archive + SHA-256）
  ├─ build tests/compiler-runner
  ├─ build toolchain/*
  └─ build current compiler -> stage1
                              └─ build current compiler -> stage2
                                                       └─ build current compiler -> stage3
```

## 硬性约束

| 规则 | 含义 |
|---|---|
| **行为零变化 / 诊断文本一字不变** | 奉套件为 oracle，不得改变既有 accept/reject、stdout、exit code 或 diagnostic |
| **不能绕过 / 不硬编码** | 不得用特例表、假实现或魔法数字让门过绿 |
| **固定点失败阻断发布** | stage2 与 stage3 的生成 C、header 和 modules 列表必须逐字一致 |
| **stage0 可审计** | 版本、tag、源码 commit、target、URL、大小、SHA-256 都在 manifest 中 |
| **生成 C 不发布** | 生成 C 只在 `.verify-work/` 中用于 fixed point、dangling scan 和排障 |

## stage0 manifest

正本是 [`../../bootstrap/stage0.toml`](../../bootstrap/stage0.toml)。

每个 target 只登记一个 immutable Release archive：

```toml
[targets.macos-aarch64]
archive = "koral-0.7.0-macos-aarch64.zip"
url = "https://github.com/kulics/koral/releases/download/v0.7.0/koral-0.7.0-macos-aarch64.zip"
sha256 = "..."
size = 5321927
```

resolver `scripts/resolve-stage0.py` 要检查：

1. host/target 是否受支持；
2. archive 大小是否和 manifest一致；
3. archive SHA-256 是否和 manifest一致；
4. zip 包成员路径没有穿越；
5. `bin/koralc[.exe]`、`VERSION`、完整 `std/` 和 runtime C source 都存在；
6. package 自己的 `KORAL_HOME` 下 `koralc --version` 与 manifest target / version一致；
7. 缓存失败不得回退到任意编译器。

显式包入口：

```bash
python3 scripts/resolve-stage0.py --print koralc
python3 scripts/resolve-stage0.py --print package
KORAL_STAGE0=/path/to/extracted/bin/koralc bash scripts/verify.sh
```

离线环境可预先镜像 manifest URL、archive 和源码 tag；解析器只接受缓存中的完整 package。

## Native-only 发布物

Release archive 布局：

```text
koral-<version>-<os>-<arch>/
  bin/
    koralc[.exe]
    koral[.exe]
    koralfmt[.exe]
  std/
  LICENSE
  VERSION
  INSTALL.md
```

发布资产只包含 native 可执行文件、tracked `std/`、LICENSE、VERSION 和安装说明。
不包含生成 C、`.o`、tests、源码 checkout、绝对路径或 legacy Swift 文件。

`scripts/package-release.py` 是唯一 native archive 生产入口；正式发布时固定检查：

- `VERSION`
- `compiler/koral.toml` 的 package version
- `koralc --version`
- 工作树干净
- tag 与 HEAD一致
- host target 与 archive target一致

发布包还要 smoke-test：

- `koralc --version`
- `koral --version`
- `koral check/build/test`
- `koral format`
- bundled `koralfmt --check`
- colocated std 与 `--std-config` 两条入口

## 验证链

默认全链：

1. 解析并校验 pinned stage0；
2. stage0 build project tool、runner 和 cheap repo gates；
3. stage0 build stage1；
4. stage1 emit stage2，compile stage2；
5. stage2 emit stage3，比较生成 C/H/modules；
6. dangling-call scan 为零；
7. stage2/3 fixed point、fixed-point compiler 的完整语义 suite、sample、stdlib 和 runtime pins 全绿；
8. 只有全部通过后才允许 archive/publish。

trust boundary：

- harness 永远由 stage0 编译；
- harness 不由被测 stage1/current 编译；
- stage0 的角色只覆盖 bootstrap、runner trust boundary 与恢复能力；
- 语言语义由固定点 current compiler 的 `EXPECT` suite 取证，旧 stage0 不作为行为 oracle；
- compatibility-diff 只保留为发布/迁移时的手工诊断。

这与主要自举语言的共同结构一致：Rust、Swift 和 Go 都用已发布工具链构建下一代
编译器，随后在新阶段运行该版本自己的行为/编译器测试与自举 reproducibility 检查。
旧工具链负责“能启动下一阶段”，不是当前语言语义的权威副本；兼容性变化通过
新的 EXPECT、测试套件和发布说明接受，而不是要求两个阶段永远逐字一致。

release gate：

- `scripts/release-gate.sh` 接受 manifest stage0 或显式完整 `KORAL_STAGE0` package；
- 不再执行 `swift build`；
- 不再探测 Swift toolchain 或 Swift clang；
- 不再把任意本地 binary 当 stage0。

## Runner 名称与兼容别名

主名称：

- `stage0`：pin 过的 native 起点；
- `current`：当前实现；
- `compat-diff`：stage0 与 current 的可选迁移诊断，不是 release gate；
- `custom`：显式编译器二进制。

兼容别名只保留一个发布周期：

- `bootstrap` → `current`
- `swift` → `stage0`
- `differential` → `compat-diff`
- `--bootstrap-koralc` → `--current-koralc`
- `--swift-koralc` → `--stage0-koralc`

## stage0 升级

stage0 promotion 是独立提交：

1. 新 native release 已经独立发布并校验；
2. 新 archive 在至少一个干净 host 上跑 `scripts/verify.sh`；
3. stage2/3 fixed point、全部测试、runner、toolchain、package smoke 全绿；
4. 更新 manifest 的 version、tag、commit、URL、size 和 SHA-256；
5. 再跑无 Swift 的完整 verify/release gate；
6. 只有新 pin 合并后才允许后续语言或 runtime ABI 工作使用其尚未支持的语法。

不得同时改变：

- 编译器语言语法；
- runtime/metadata ABI；
- stage0 pin。
