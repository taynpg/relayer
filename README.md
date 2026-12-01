# relayer

跨网络的点对点文件传输工具。一端选文件，另一端收，中间的路径由 relayer 自己找。

> **当前阶段：功能齐了，缺真机验收。** 中继、认证、传输引擎、Qt 客户端与命令行
> 客户端都可用，会话模型是**控制连接 + 数据连接**——传输期间照样能列举、浏览、
> 取消，不用等到传完。
>
> 已实装：请求号配对表（`core/protocol/Pairing`）、数据通道协商
> （`PROTOCOL.md` §11.13）、常驻控制连接（`core/net/ControlLink`，多请求并发、
> 各自独立超时）、数据连接（`core/net/TransferLink`）、断线重连与断点续传、
> 载荷加密（`--encrypt`）、块载荷压缩（`--compress`）。**`cli::Client` 内部
> 已经换成这两条连接**，公共 API 一行未改，26 个三进程端到端场景全绿。
>
> 界面这一项：面板与交互（统一右键菜单 / 拖拽 / 等待窗口 / 任务窗口）都做完了，
> 重连、加密、压缩也都有 GUI 入口。**缺的是验收**——两台真实机器经中继
> 跑一遍；另外「行级下载 / 详细信息 / 跨面板拖拽」这三项目前只有代码审查，
> 没有自动化用例。
>
> 文档：[`docs/DESIGN.md`](docs/DESIGN.md) 是架构与决策（§3.3 双连接），
> [`docs/PROTOCOL.md`](docs/PROTOCOL.md) 是线协议（唯一权威）。

[![CI](https://github.com/taynpg/relayer/actions/workflows/ci.yml/badge.svg)](https://github.com/taynpg/relayer/actions/workflows/ci.yml)

CI 只在打 tag 时运行（`v*`），也支持手动触发。只有一条线：Windows / MSYS2
clang64，跑格式检查与 `-WERROR` 构建，然后用 `Script/PackBuild.py` 出安装包与
绿色版 zip，两者挂到该 tag 的 Release 上（手动触发没有 tag 可挂，只作为
artifact 上传）。CI **不跑测试**：测试在本地按 [构建](#构建) 里那条 `ctest`
跑，发布流水线只负责"能编过、能出包"。

## 路线

| 阶段 | 内容 | 状态 |
|---|---|---|
| 地基 | 目录结构、CMake、三方库、分层检查、构建流水线 | ✅ |
| 协议 | 帧格式、认证、各 body 编码、文档一致性检查 | ✅ |
| 会话层 | **常驻控制连接**（请求号配对、并发、独立超时） | ✅ `core/net/ControlLink` |
| 会话层 | 数据连接（按需建立、id 协商） | ✅ `core/net/TransferLink` |
| 客户端 | 传输引擎接入双连接 | ✅ `cli::Client` |
| 客户端 | 断线重连（重连后按残片续传） | ✅ `ClientConfig::ReconnectPolicy`（GUI 会话默认开启） |
| 界面 | 面板与交互（右键菜单 / 拖拽 / 等待窗口 / 任务窗口） | 🚧 面板已完成、设置项已补齐；缺真实链路验收 |
| 附加 | 压缩传输 | ✅ `--compress`（块载荷 deflate，逐帧决定） |
| 附加 | 载荷加密（AES-256-GCM） | ✅ `--encrypt` / `protocol::PayloadCipher`（GUI 在设置里） |

---

## 它解决什么问题

同一局域网里传文件，办法很多。真正麻烦的是这三种情况：

| 场景 | 常见做法的痛点 | relayer 的做法 |
| --- | --- | --- |
| 两台机器在不同 NAT 后面 | 要么装内网穿透，要么走第三方网盘 | 一台可达的中继做转发；两端都只发起出站连接，不用改防火墙 |
| 文件几个 GB，网络不稳 | 断了从头再来 | 分块传输 + 断点续传；残片可疑时用分块 Merkle 校验定位到具体哪一块 |
| 不想把文件留在别人的机器上 | 网盘中转意味着文件落到对方磁盘 | 中继只转发字节：不落盘、不缓存分片、不解析内容 |

---

## 设计取向

这几条是硬约束，写在 [`docs/DESIGN.md`](docs/DESIGN.md) 里，也由
`tools/check_arch.py` 在 CTest 上强制执行。

**核心库零 Qt。** `core/` 只依赖标准库与 vendored 的 header-only 库，
能单独编译进任何 C++ 项目。GUI 只是它的一种前端。

**服务端只做转发。** `relayerd` 不链接 `filestore`、不读写用户数据、不解析
传输载荷。这条边界让"中继看不到你的文件"成为结构性事实，而不是靠纪律维持。

> **载荷加密是可选的，默认关。** 加 `--encrypt <口令>`（两端相同）之后，
> 发给对端的帧体按 AES-256-GCM 加密（[`PROTOCOL.md`](docs/PROTOCOL.md) §6），
> 密钥由口令派生、带外约定，**中继没有口令**——它照常转发，但读到的是密文。
> 不填就是不加密，中继能看到明文字节。
>
> 默认关是有意的：加密要求两端事先约定同一个口令，而"打开就能用"是这个
> 工具的前提。另外它挡的是"中继那边顺手看一眼"，**挡不住**拿着密文离线
> 爆破弱口令——口令强度就是全部安全性，需要更强的东西时请套隧道。

**文件操作有接口。** `IFileStore` 把路径、读写、原子替换、目录遍历收成一组虚函数。
默认实现用 `std::filesystem`，出问题可以换。`core/` 只允许看到这个接口头，
看不到实现——这条规则由脚本检查，不是靠自觉。

**依赖全部 vendored。** 所有三方库源码入仓，`clone` 下来离线可编。
版本与许可证见 [`third_party/README.md`](third_party/README.md)。

**协议写在文档里，不是只写在代码里。** [`docs/PROTOCOL.md`](docs/PROTOCOL.md)
能脱离代码读懂：帧布局、字段语义、解包算法、握手时序、状态机、错误处理。
它和 `core/include/relayer/core/protocol/Frame.h` 的一致性由
`tools/check_protocol_doc.py` 在 CI 上逐项比对——加帧类型忘了改文档会红。

---

## 跑起来

Windows 上 `relayerd.exe` **双击即可**：默认监听 `0.0.0.0:9527` 并关闭认证
（启动日志会额外打一条警告）。要口令、要换端口就走命令行：

```bash
relayerd --password <口令>              # 需要认证
relayerd --listen 0.0.0.0 --port 9527 --allow-no-auth   # 与双击等价
```

然后双击 `relayer.exe` 填上中继地址（或被中继分配地址的对端标识），
或者用不依赖 Qt 的 `relayer-cli.exe send/recv/ls`（见 `--help`）。

注意 `--allow-no-auth` 是**真的开放**：任何能连上那个端口的人都能借它传文件。
只在内网/本机这样起。

---

## 构建

| 项 | 要求 |
| --- | --- |
| 编译器 | MSVC 2022 / GCC 13+ / Clang 16+ |
| CMake | 3.20+ |
| Qt | 6.5+（仅 GUI 需要） |

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DRELAYER_BUILD_TESTS=ON
cmake --build build
cd build && ctest --output-on-failure
```

只编核心库与测试（不出 GUI，秒级完成）：

```bash
cmake -S . -B build -G Ninja \
  -DRELAYER_BUILD_GUI=OFF -DRELAYER_BUILD_SERVER=OFF -DRELAYER_BUILD_CLI=OFF \
  -DRELAYER_BUILD_TESTS=ON
```

Windows（MSYS2 clang64）下的完整依赖安装见 [`CONTRIBUTING.md`](CONTRIBUTING.md)。

### 打包（Windows / MSYS2 clang64）

一键构建 + 打包，产物是可直接分发的绿色目录、绿色版 zip 与 NSIS 安装包：

```bash
python Script/PackBuild.py                            # 交互式，逐项问
python Script/PackBuild.py --release --pack --yes     # 无人值守（CI 走这条）
```

| 产物 | 说明 |
| --- | --- |
| `build-pack-release/bin/` | 绿色目录，整个拷走就能跑 |
| `build-pack-release/relayer-portable-x64-v<版本>-<release\|dev>-<commit>.zip` | 绿色目录压成的 zip，解压出 `relayer-v<版本>/` |
| `build-pack-release/relayer-setup-x64-v<版本>-<release\|dev>-<commit>.exe` | 安装包 |

依赖：MSYS2 clang64（默认 `C:\msys64\clang64`，可用 `--root` 或 `MSYS2_ROOT` 覆盖）、
`ntldd`、NSIS（`winget install --id NSIS.NSIS -e`）。收集运行库优先用本机的
`msys2Pack`；PATH 里没有它时脚本会退回 `Script/msys2_deps.py`——两者语义相同
（`ntldd -R` + 只复制工具链目录下的 DLL），CI 上走的就是后者。

### 构建选项

| 选项 | 默认 | 说明 |
| --- | --- | --- |
| `RELAYER_BUILD_GUI` | ON | Qt 图形客户端 |
| `RELAYER_BUILD_SERVER` | ON | 无界面服务端 `relayerd` |
| `RELAYER_BUILD_CLI` | ON | 命令行客户端 |
| `RELAYER_BUILD_TESTS` | OFF | 单元测试与架构检查 |
| `RELAYER_WERROR` | OFF | 告警即错误，提交前建议打开 |

---

## 目录

```
common/        最底层共用件，零 Qt。Status/ErrorCode 与密码学原语
core/          通信库，零 Qt。协议、认证、连接、会话、传输引擎
filestore/     文件子系统，零 Qt。IFileStore 与各实现、归档格式
app/           Qt GUI，唯一允许使用 Qt 的模块
server/        无界面服务端
cli/           命令行客户端
tests/         单元测试 + 架构约束与文档一致性检查
tools/         开发脚本
docs/          设计文档与线协议
third_party/   三方库源码
```

依赖方向是单向的：

```
app → core → filestore(接口) → common
```

`common` 是最底层，不允许反向依赖任何上层模块。反向依赖会形成环，
由 `tools/check_arch.py` 的 R1-R6 规则在 CI 上拦下。

`common` 单独抽出来的原因：`filestore` 和 `core` 都要用 `Status` 与 SHA-256，
而两者之间不能互相依赖，否则会形成环。

---

## 参与

提 PR 前请读 [`CONTRIBUTING.md`](CONTRIBUTING.md)，里面有格式、命名、
错误处理的约定，以及提交前的三条自查命令。

## 许可证

[MIT](LICENSE)
