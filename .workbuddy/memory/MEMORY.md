# relayer —— 项目长期记忆

跨网络点对点文件传输：中继 `relayerd` + Qt 客户端 `relayer` + `relayer-cli`。
仓库 `git@github.com:taynpg/relayer.git`，主分支 `main`，工作目录 `D:/Git/relayer`。
架构看 `docs/DESIGN.md`，协议看 `docs/PROTOCOL.md`（只此两份）。

## 不可推翻的决策

- 服务端只转发：不落用户数据、不链接 filestore。
- 控制连接 + 数据连接（两条 TCP，`ControlLink`/`TransferLink`）。别提议合并。
- 默认分块 256 KiB；吞吐看在飞字节数，不看块大小。
- 发送前不算整文件摘要（`verifyDigest` 默认 false）；要校验走粗校验或 `op sha256`。
- id 由客户端声明且稳定；撞名拒绝连接，不自动改名、不顶掉先到者。
- 数据连接身份 `<id>~d`（后缀），不出现在在线列表。
- `relayerd` 零参数（双击）= `0.0.0.0:9527` + 关认证，只开在 `argc==1`。
- CI 只在打 tag 时触发，只有 windows-2022 + MSYS2 clang64 一条线。
- `third_party/` 整目录入库；不着急出成果，宁可多写测试。
- 改代码前读 DESIGN §2/§4；推翻决策要在 §6 补一条。

## 架构

- `app → core → filestore(接口) → common` 单向，`tools/check_arch.py` 在 CTest 强制；
  跨模块不用异常，`Status` + `ErrorCode`。
- **io 线程不许做 O(大小) 的活**：打包/解压/整文件哈希/递归删树走
  `Client::Impl::runHeavy`，应答用 `kDeferred` + `Reply::send()`。
- **慢请求时限两层**：单轮 `kSlowAskTimeout` 600 s + `ask(..., renewWhileAlive)`
  在连接活着时续期，总封顶 `Config::slowAskTotal`（1 h）。慢活=解压/哈希/删树/打包；
  建目录、重命名是 O(1)，仍用 10 s。离线靠端到端心跳发现，不靠请求超时。
- 帧缓冲两道闸：单连接 64 MiB + 进程 `BufferBudget` 256 MiB。
- `cli/src/RemoteFs` 只放纯文件系统动作；`serve*` 留在 `Impl`。

## 构建与验证（用 `cmk`，别手写 cmake）

```bash
cmk build -t Debug     # build/，含测试
cmk build -t Release   # build-rel/，-WERROR，提交前跑
cmk                    # 重放上次
cd build && ctest --output-on-failure   # 9 项，约 240 秒
```

基线：Debug 9/9、Release 9/9。**验收必须跑 Debug**——Release 靠时序躲过的竞态，
只有 Debug 照得出来。工具链 MSYS2 clang64（`C:\msys64\clang64\bin`，clang 23 +
libc++ + Qt6 + Ninja），风格 `.clang-format`（LLVM + 130 列 + 4 空格）。
**本机 clang-format 与仓库基线不完全一致**：全量 `-i` 会混入无关重排，只格式化
自己改的段落并核对 `git diff`。

## 打包

`python Script/PackBuild.py --release --pack --yes`（CI 走这条），产物在
`build-pack-release/`。只支持 clang64；DLL 优先 `msys2Pack`，否则
`Script/msys2_deps.py`（产物逐字节一致）。NSIS 在 `C:\Program Files (x86)\NSIS`，
`.nsi` 必须 UTF-8 BOM；`makensis` 的 `/D` 别从 MSYS shell 调；RC 里的路径必须正
斜杠；验证 PE 图标用 python 解析 `.rsrc`。

## 文档契约

`PROTOCOL.md` 与 `Frame.h` 由 `check_protocol_doc.py` 在 CTest 比对。**文档只描述
当前实现**：不写版本演进、不与旧实现对比（`"relayer/auth/v2"` 等是线格式常量，
不算版本痕迹）。别吹没实现的东西。

## 进度

A/B/C/D 结项；E（Qt 前端）E1-E3 完成，**只剩 E4 实机验收**（两台真机经中继，
至今只有 loopback）。行级下载等三项只有代码审查。

## 常踩的坑

- 进度是 100ms 快照、完成是事件：收尾必须补报 100%（`onJobFinished` /
  `onReceivedFile` / `markProgressDone`），否则停在 94%。
- 慢请求续期判据别写 `now + period <= deadline`（期限为整数倍时要求零延迟），
  要写 `now < deadline`。
- `pump()` 先登记 `reading_` 再 `submit`；`outstandingChunks()` 要扣 `reading_`/`ready_`。
- 每块 open/close 文件 ≈ 9 ms：写盘流整段复用。
- `--idle-timeout` 判据是 `TransferPeer::started()`，不是 `bytesTotal > 0`。
- 速度是"最近 1 秒窗口"（`SpeedMeter`），采样只在 `Client` 一处。
- `Client::finish()` 是 `sends.clear()`，子操作的 done 不再回调。
- clang64 必须显式 `ASIO_HAS_THREADS`，否则 mutex 退化，一跑就崩。
- 链接"Permission denied"/`ld returned 1` 无诊断 = exe 正被占用。
- 有析构函数的类禁拷贝/移动。
- `QInputDialog` 宽度 = 布局 sizeHint，要撑输入框本身（`app/Base/InputDialog.h`）。
- `QSaveFile::commit()` 靠 rename：目标还有读句柄时 Access denied。
- 命名约定核对方向：`~d` 是后缀，曾按前缀过滤，列表多一倍条目。
- 界面开关必须有人读——假开关是最坏的失败方式。
- 测试："列表里没有 X"要配反证；顺序类用例先确认能证伪；别对线程池时序写精确断言。
