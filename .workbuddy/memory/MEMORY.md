# relayer —— 项目长期记忆

跨网络的点对点文件传输工具：中继 `relayerd` + Qt 客户端 `relayer` + 命令行
客户端 `relayer-cli`。
仓库：`git@github.com:taynpg/relayer.git`，主分支 `main`，本机工作目录
`D:/Git/relayer`。

## 关键决策（用户明确要求过，别再翻案）

- **服务端只做转发**，不落任何用户数据、不链接 filestore（`DESIGN.md` §3.1）。
- **CI 只在打 tag 时触发**（`v*`），不在每次 push/PR 跑。
- **CI 只有一条线：`windows-2022` + MSYS2 CLANG64**（2026-11-29 收敛，删掉了
  Linux 与 UCRT64）。跑格式检查 → `-WERROR` 构建 + 全部 ctest →
  `python Script/PackBuild.py --release --pack --yes --no-clean` → 上传安装包
  与绿色目录。**别再加回 Linux/MSVC 线**：开发者从不在那上面构建。
- **`third_party/` 整目录入库**，理由是"编译简单是重点，仓库大点没关系"。
- **不着急出成果，慢工出细活**——宁可多写测试也不要留隐患。
- **控制连接 + 数据连接（两条 TCP）**。曾评估"单连接 + 写出队优先级"够用
  （§4.2 留着那次结论），实机否掉了：同一条 TCP 上大文件会占满带宽，列举/
  取消照样排队。现在 `core/net/ControlLink` + `core/net/TransferLink`，
  **别再提议合并回单连接**。
- **默认分块 256 KiB**（不是 4 MiB 上限）。块大小只决定"控制帧最坏等多久"，
  吞吐由在飞字节数决定（`windowBytes` 换算成块数）。改块大小必须确认每块
  固定开销已消掉，否则吞吐腰斩。
- **默认不做整文件内容校验**（2026-11-29）：发送前不整读源文件算摘要，
  `TransferPeer::Config::verifyDigest` 默认 false。要用校验走【粗校验】
  （大小 + 首尾各 64 KiB）或 `op --op sha256`。**别把摘要塞回关键路径。**
- **id 是稳定身份，客户端自己声明**（§3.2；`--id` 是声明不是断言）。对照表
  按 id 投递，id 漂移会发错人。撞名**拒绝连接并提示**，不自动改名、不顶掉先到者。
- **数据连接身份是 `<控制连接 id>~d`**（`kClaimId` 声明，重连后不变），
  **不出现在在线列表**——服务端按 `~d` **后缀**判定（见坑区"命名约定"）。
- **远端浏览面板的路径框可编辑**（2026-11-29 用户问"为什么访问按钮不能点"
  之后改的）：贴一条对端绝对路径点「访问」直接跳，下拉存最近去过的目录。
- **`relayerd` 零参数（双击）默认 `0.0.0.0:9527` + 关闭认证**（`server/main.cpp`
  的 `localDefault`）。例外只开在 `argc == 1`，带任何参数仍要求口令。
  启动日志会打一行警告，不静默。
- **连接面板只放"每次连接要用的"**：本机标识挪进「设定」（唯一写入口），
  面板上「本机标识地址」只读显示中继分配的 id。右键菜单没有「浏览此对端
  的目录」——**设为通信对象就自动浏览**。别把这两样加回去。

## 架构约束

- 单向依赖 `app → core → filestore(接口) → common`，由 `tools/check_arch.py`
  在 CTest 里强制（R1-R6）。`common/` 只有 `Status`/`ErrorCode` + crypto 原语。
- `core/` 只能 include `IFileStore.h`，可以 include `common/`。
- 跨模块边界**不用异常**，全部 `Status` + `ErrorCode`（`common/Status.h`，
  命名空间是 `relayer`）。
- **io 线程上不许做 O(大小) 的活**（§3.9）：打包/解压/整文件哈希/递归删树走
  `Client::Impl::runHeavy`（本地线程池），应答用 `ControlLink::Disposition::
  kDeferred` + `Reply::send()` 延后发。80 MiB 目录打包实测 40 秒，跑在 io
  线程上会饿死心跳，中继 20s+10s 判失联。
- **帧缓冲两道闸**（§3.10）：单连接 64 MiB + 进程级 `BufferBudget` 256 MiB。
  只有前者等于没有全局上限（中继 N 条连接 × 64 MiB）。归还点四处
  （append / consume 压缩 / clear / 析构）少一个就"只涨不落"。
- **`cli/src/RemoteFs`** 是对端请求里"纯文件系统"那一半；`serve*` 留在
  `Client::Impl`（要读连接状态，搬走只会多一层回调）。

## exe 资源（图标 / 版本信息）

- 模板 `cmake/exe_info.rc.in` + `cmake/ExeInfo.cmake` 的
  `relayer_embed_exe_info(target ico 描述)`；版本号取 `project(VERSION)`。
- **窗口图标（qrc + `setWindowIcon`）与文件图标（PE 资源）是两套**：
  只做前者，资源管理器里就是通用空白图标。
- 图标统一从 `app/Resource/` 取（`RELAYER_ICON_DIR`）：Gui→relayer、
  Server→relayerd、Client→relayer-cli。

## 打包（`Script/PackBuild.py`）

```bash
python Script/PackBuild.py                         # 交互式
python Script/PackBuild.py --release --pack --yes  # 无人值守（CI 走这条）
```

- 产物：`build-pack-release/bin/`（绿色目录）+ `build-pack-release/relayer-setup-x64-v<版本>-<release|dev>-<commit>.exe`。
- 构建目录刻意叫 `build-pack-*`，与 cmk 的 `build`/`build-rel` 分开——那两个带测试，
  测试 exe 会混进安装包。
- 只支持 MSYS2 clang64（默认 `C://msys64//clang64`，`--root`/`MSYS2_ROOT` 可换）。
- 收集 DLL 优先 `msys2Pack`（本机工具），没有就退回 `Script/msys2_deps.py`
  （ntldd -R + 只复制工具链目录下的 DLL）。**两套实现实测产物逐字节一致**，
  所以 CI 出的包与本机一致。
- 需要 NSIS（已用 `winget install --id NSIS.NSIS -e` 装到 `C://Program Files (x86)\NSIS`）。

## 工程约定

- C++17 / Qt6 / CMake 3.20+ / Ninja。**MSYS2 clang64**（clang 23.1.3 + libc++），
  `C:\msys64\ucrt64` 已不存在。工具链与 `clang-format` 都在 `C:\msys64\clang64\bin\`。
- 代码风格 `.clang-format`（LLVM 底 + 130 列 + 4 空格 + 指针靠左）。**改风格
  必须全量重排一次**，否则后续提交混入无关 diff。提交前必跑 `clang-format -i`。
- 行尾 `.gitattributes` 是 `eol=lf`；整篇替换文件内容时容易写成 CRLF，提交前归一化。
- 产物在 `build/bin` 与 `build/lib`。

## 构建与验证（统一用 `cmk`，别再手写 cmake）

```bash
cmk build -t Debug     # build/，含 RELAYER_BUILD_TESTS=ON
cmk build -t Release   # build-rel/，-WERROR + tests，提交前跑一次
cmk                    # 无参数 = 重放上次 build（日常增量）
cd build && ctest --output-on-failure   # 9 项，约 390 秒
```

- 配置 `.cmk/cmk_config` 已入库；`cmk_cache`/`cmk_temp` 别动。
- 没有 Qt 的机器/CI 要显式 `-DRELAYER_BUILD_GUI=OFF`。
- 基线（2026-11-29 晚）：Debug 9/9（385 s）、Release 9/9。`core_test`
  约 440 用例 / 6100 断言；`e2e_quick` 27 场景（2 个 slow 被 `--quick` 跳过）；
  `gui_widgets` 是窗口级用例（离屏 QApplication，真投拖放 + 真保存 + 读回 JSON）。

## 文档即契约

- `docs/PROTOCOL.md` 是线协议唯一权威，必须能脱离代码读懂；与 `Frame.h` 的
  一致性由 `tools/check_protocol_doc.py` 在 CTest 里比对（`protocol_doc`）。
- `docs/DESIGN.md` 是架构、硬约束、否决清单、决策记录。改代码前先读 §2 与 §4；
  推翻某决策要在 §6 补一条。**文档只有这两份**，别再重建计划/交接文档。
- 写文档别吹没实现的东西。
- **文档只描述当前实现**，不写版本演进、也不与旧实现对比（2026-11-29 用户明确
  要求：工具是独立的 relayer）。`"relayer/auth/v2"` / `"relayer/payload/v1"`
  是线格式常量，写死且被 `protocol_doc` 比对，不算版本痕迹。

## 当前进度

- ✅ A 地基 / B filestore / C protocol+crypto+auth+状态机 / D transport+transfer
  + 三进程 e2e（已结项）
- 🚧 **E（Qt 前端）**：E1 骨架 + 9 个 `.ui`、E2 `bridge/CoreService`（唯一 Qt
  边界）、E3.1-E3.8 全部控件（InfoDrop / OwnTableWidget / ExplorerControl /
  ComparisonControl / RelayTaskControl / Setting / ReplaceArea / ProgressTracker）
- ⬜ 只剩 **E4 真机验收**：两台真实机器经中继跑一遍，至今只在本机中继 +
  loopback 验过。另有行级下载 / 详细信息 / 跨面板拖拽三项只有代码审查。

功能齐：请求号配对、双连接、断线重连与按残片续传（CLI `--reconnect`、GUI 常开）、
载荷加密 `--encrypt`、块压缩 `--compress`、远端列举/取回/文件操作、全路径访问
（无共享根）、`--verify-digest` 严格校验。吞吐 200-300 MB/s（本机磁盘）。

## 容易踩的坑

**构建 / 工具链**

- **`set_source_files_properties(... COMPILE_OPTIONS ...)` 不生效**：要加 `-O2`
  只能用 `target_compile_options(... PRIVATE "$<$<CONFIG:Debug>:-O2>")`，且改完
  必须 `cmk config` 重新生成，否则 `compile_commands.json` 里根本没有它。
- **RC 文件里的路径必须正斜杠**：`D://Git//...` 里的 `\G` 是转义，windres
  会去 `D:Git...` 找文件。用 `file(TO_CMAKE_PATH)` 转换；模板正文只写 ASCII。
- **验证 PE 图标别指望 .NET**（`Add-Type` 在沙箱里被拦）：用 python 遍历
  `.rsrc`（`RT_ICON=3` / `RT_GROUP_ICON=14` / `RT_VERSION=16`），再拿源码
  ico 里每帧的 PNG 字节去 exe 里做子串命中。
- **NSIS 脚本必须存成 UTF-8 BOM**：无 BOM 直接 `Bad text encoding: xxx.nsi:2`
  （NSIS 3 按 ACP 读脚本，中文全炸）。
- **`makensis` 的参数全以 `/D` 开头，别从 Git Bash / MSYS2 shell 直接调**：
  `/DSRC_BIN_DIR=...` 会被 MSYS 当成路径转义成一堆 `...\PortableGit\D...`。
  要让脚本/python 用原生 CreateProcess 去起它。
- **`sys.stdin.isatty()` 在 Windows 下重定向到 NUL 时会谎报 True**，随后
  `input()` 抛 EOFError。凡是给 CI 用的交互脚本，每个提问都要 `except
  EOFError` 退回默认值。
- **clang64 的编译器进程叫 `c++.exe`**（不是 `clang++.exe`），查卡死时别搜错名字。
- **链接"Permission denied" / `ld returned 1` 无诊断 = exe 正被占用**：先查
  `build-rel/bin/relayer.exe`、`relayerd.exe` 是否还开着，别怀疑编译选项。
- **ninja 增量有时不重编 `.obj`**：改了源码却看到旧行为，先删目标文件。
- **clang64 必须显式 `ASIO_HAS_THREADS`**（已在 `relayer_asio` INTERFACE 上）。
  asio 的判据里有 `__GNUC__ && !__MINGW32__`，而 clang 的 mingw 目标仍定义
  `__MINGW32__` → 四条全不成立 → 无线程：`mutex` 退化成 `null_mutex`，症状是
  "能编过一跑就崩"或定时器一建就抛 `operation_not_supported`（Windows 4317）。
- **asio 三件事**：include 根是 `third_party/`（没有 `asio.hpp` 总头）；目标必须
  标 `SYSTEM`（上游不过本项目 `-Werror`）；`run_one()` 在"有挂起异步操作"时
  **阻塞**，测试用 `run_for(时限)`。
- **clang 有两类 GCC 不报的告警**（`-Werror` 下直接红）：`-Wunused-lambda-capture`、
  `-Wunused-private-field`；另有 `-Wshorten-64-to-32`（`QString::indexOf` 返回
  `qsizetype`，别直接赋给 `int`）。Catch2 的 `TEST_CASE` 要在测试目标上关
  `-Wc2y-extensions`（`relayer_set_test_warnings`）。
- **`#include` 有顺序依赖时会被 clang-format 打乱**（`windows.h` 必须先于
  `bcrypt.h`），用 `// clang-format off/on` 包起来并写清原因。

**内存 / 生命周期**

- **有析构函数的类要顺手禁拷贝/移动**（`FrameReader` 记着预算账，复制=双倍申请，
  移动=两个对象都以为自己欠账）。`BufferBudget::release` 必须夹住"多退"。
- **`noexcept` 的私有 helper 里调 `[[nodiscard]]` 要显式 `(void)`**。
- **`Client::finish()` 是 `sends.clear()`**：子操作的 done 不会被调用。按任务
  等结论的上层（批量发送）必须在会话结束时自己收尾，否则永久"传输中"。

**传输语义（都实际咬过人）**

- **进度是 100ms 一次的"快照"，完成是"事件"**：最后一条快照必然不满 100%，
  所以收尾时**必须补报一条满的**（`Client::onJobFinished` 与
  `onReceivedFile` 各一处）。界面侧另有一道：`RelayTaskControl::markProgressDone`。
  缺了它，用户看到"传完了但停在 94%"。同理，日志里的进度节流要给"满的那条"放行。
- **`--idle-timeout` 只该在传输开始后计时**：判据是 `TransferPeer::started()`
  （发送方=收到 AnswerSend，接收方=open 成功），**不是** `bytesTotal > 0`
  ——后者在 `open()` 那一刻就有值，会把"等对端应答 / 扫残片"当成对端沉默。
- **发送前整读源文件算摘要 = 慢源上的分钟级空转**：SMB 5.4 MiB/s 的 NAS 上
  1 GiB 要 200 秒，而那个 Merkle 根只在收尾比对、`desc.sha256Hex` 没人读。
- **`pump()` 必须先把块登记进 `reading_` 再 `submit`**，反过来有必现丢块窗口
  （症状："只到 8-9/10 块"，池子却是空的）。
- **窗口的 `kInflight` ≠ 在飞**：`outstandingChunks()` 要扣掉 `reading_`/`ready_`，
  不扣会让重传定时器拿旧时间戳判正在重读的块又超时，同一块反复重发。
- **每块 open/close 一次文件 = 每块 ~9ms**（Windows）：写盘流要整段复用，在锁内
  seek/write/flush；`finalize`/`abort` 前必须显式关闭。
- **"大块吞吐更高"在单 TCP 上是错觉**：吞吐看每块固定开销。
- **速度是"最近 1 秒窗口"的速率**（`cli::Client` 的 `SpeedMeter`），不是
  两次 100ms 回调之间的增量——0.1 秒窗口上测速会放大块级抖动（实测旧算法
  54–216 MiB/s 乱跳，新算法相邻差中位 3.4 MiB/s）。显示层的平均速度另算。
- **`packDirectory` 只有 1.3 MiB/s**（preset 1 vs 6 几乎无差；系统 `tar | xz -1`
  2.5 MiB/s）。瓶颈是 xz 的 LZ 搜索，不是我们的 I/O 循环；要快就换 zstd/多线程 xz。
- **命名约定要端到端核对"方向"**：数据连接叫 `<id>~d`（后缀），而过滤函数曾按
  `id.front() == '~'` 判（前缀），两条规则永不相交 → 在线列表多出一倍条目。
  常量名、注释、文档全写着"前缀"，读代码看不出矛盾。**必须找到真正拼接那一行**。
- **界面显示用的前缀必须由拼它的人剥掉**：远端路径框显示成 `peer:D:/x`，回填
  路径前要剥掉 `peer:`，否则会把显示串当真实路径发给对端。

**测试**

- **验收必须跑 Debug，不能只跑 Release**：Release 靠时序侥幸躲过的竞态，只有
  Debug（慢 8 倍）照得出来。
- **别对线程池的时序写精确断言**，断不变量（`pendingReads() <= maxReadInFlight`）。
- **`pumpUntil` 先 `run_for(1ms)` 再判谓词**，谓词里的指针必须判空。
- **"列表里没有 X" 必须配一条反证**，否则"压根没建"时也是绿的。
- **优先级/顺序类用例要先确认能证伪**（改完实现退回旧行为跑一次，看是否真红）。
- **测试向量必须实算**（PBKDF2 用 `hashlib.pbkdf2_hmac`，AES-GCM 用 `cryptography`）。
- **"确定性"测试别用含真随机的路径**（握手 nonce 每次都变）。
- **测试脚手架的反压会伪装成产品故障**：`subprocess.PIPE` 容量有限，没人读就会
  阻塞子进程，症状是"卡在 94%"。e2e 的 `Process` 已改成输出直连文件。
- **Windows 上连被拒端口前有 SYN 重传**，等待要 5 秒以上。
- **新增/改写 e2e 场景时注意 `_wait_progress` 只看最后一条进度**：收尾补报 100%
  之后，等待某个中间区间的调用方要能容忍"最后一条已满"。

**杂项**

- MSYS2 的 GNU tar 不认 `D:/xxx`（当远程主机名），要在目录内用相对路径。
- **`QInputDialog` 的窗口宽度 = 布局 sizeHint**（它给布局设了 `QLayout::SetFixedSize`），
  给对话框设 `minimumWidth` 会被覆盖（设 560 只得 482）；要撑的是输入框自己的
  最小宽度。`app/Base/InputDialog.h` 的 `askText` 是替代静态 `getText` 的统一入口。
- **`QSaveFile::commit()` 靠 rename 覆盖目标：目标文件还有读句柄开着时，
  Windows 上直接 `Access denied`**（`QFile f(path); ...; QSaveFile out(path);`
  同一作用域就中招）。对照表"点保存没反应"就是这么来的——读句柄收进作用域
  即可。失败必须弹窗，只写日志等于没报。
- `lzma_code` 会吞掉第一次"零进展"，截断检测要多读一轮。
- **别用 `std::random_device`** 做安全随机（某些 MinGW 是固定种子 mt19937）。
- **注释里的算术也要验算**（`"relayer/auth/v2"` 曾写成 24 字节，实际 15）。
- `git push` 在沙箱内解析不了 github.com，要 `dangerouslyDisableSandbox`。
- 大目录 `rm -rf` 会被安全策略拦下，改用重新 configure 或只删具体文件。
- **界面上的开关必须有人读**：ReplaceArea 的 useCase/useRegex 传了不用、
  Setting 的压缩阈值照抄默认。加/抄一个面板之前先看消费方代码——假开关是
  这类功能最坏的失败方式（用户以为生效了）。
