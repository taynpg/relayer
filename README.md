# relayer

基于 Qt（仅使用 Qt-base 模块）与 C++17 的文件中转工具。多个客户端连接到同一台中转服务器，任意两个客户端之间可以互传文件/文件夹，也可以无人值守地长期在线接收文件。

## 产物

| 可执行文件 | 说明 |
| --- | --- |
| `relayerd` | 中转服务器，按目标 ID 转发控制/数据通道的消息 |
| `relayer` | 图形客户端：在线列表、本地/远端文件浏览、拖放传输、路径对照、后台任务 |
| `relayer-cli` | 命令行无人值守 Peer：常驻在线、自动接受传输 |

## 特性

- 每个客户端与服务器建立两条 TCP 连接：**控制通道**（协商、列目录、任务、传输控制）与**数据通道**（文件内容），互不阻塞。
- 24 字节大端帧头 + 增量帧解码；单帧载荷上限 64 MiB，大文件按 512 KiB 块流水传输。
- 发送端**自适应滑动窗口**：小窗口（1 MiB）起步，按 ACK 往返时间用 AIMD 动态调整——慢链路自动收敛到小占用，避免在中转服务堆积；快链路逐步增大到上限（32 MiB）跑满吞吐。接收端每块回累计 ACK，协议帧格式不变。
- 可选口令认证：服务器带 `--token` 启用 HMAC-SHA256 挑战应答，不带则免认证。
- 构建时嵌入 HEAD 短 commit：GUI 标题/设置、`relayer-cli`/`relayerd` 启动日志和 `--version` 均显示 `版本 commit`（例如 `0.4.0 469fc5c`）；没有 `.git` 的源码包显示 `unknown`。
- 每个客户端用唯一 **ID** 标识；允许把通信对象选为自己（自发自收，走完整 TCP 回环，行为与普通传输一致）。
- 在线列表单击只高亮，右键「与它通信」才设为通信对象；自己的 ID 以红色加粗标记。
- 本地/远端两套 `FileBrowserWidget`：新建、重命名、删除、详情、SHA256 校验、压缩（预留接口）。
- 支持跨浏览器拖放上传/下载、从桌面拖入文件到远端；右键上传/下载作用于全部选中项。
- 路径对照表：布局参照 relayFile——顶部配置/加载/新增/复制/删除/保存与搜索替换，左侧 80px 无框可勾选标记筛选，表格列宽和顺序都可拖动；一键上传/下载时把文件名列与目录列拼接成完整路径。从文件浏览拖入：**文件整行覆盖填充**，**文件夹只覆盖落点的目录列**，不动文件名/类型/标记/远端 ID。
- 后台任务面板统一跟踪本地与远端耗时任务；传输弹窗逐文件显示状态、大小、平均速度与瞬时速度。路径对照多选按对端合并为**一个传输弹窗多行**；目标目录不同时取公共父目录、各行加子目录前缀，因此不同落点也只开一个窗口（跨盘符等无公共父的情况除外）。
- 传输请求自动接受（无人值守）；同名策略在「设置」中统一配置，**默认询问**。
- 「设置」中可配置**精检大小上限**（默认 512 KB）：不超过该值的文件用全文件 SHA256 精检，更大的用 10 点分布式采样；设为 0 则全部采样。检验方式由发起方按文件大小决定并随任务发给对方，两端始终用同一方式校验，不会因文件大小跨界而误判。功能仍统一叫「粗校验」。
- 同名决策在**任何数据发出之前**完成：发起方预检目标路径，**一个传输的所有同名文件在一个对话框里逐行显示**，每行可选覆盖或跳过，另有「全部覆盖 / 全部跳过」，取消（关闭窗口）为取消整批；并用**粗校验**（文件大小 + SHA256 指纹：小文件全文件精检、大文件取文件内均匀分布的 10 个采样点每点 4 KiB 覆盖首尾，方式随任务下发）提示内容是否大致一致。跳过的文件根本不进入数据通道。CLI 固定为覆盖以保持无人值守。
- 发给自己（在线列表里选自己的 ID）也走完整的服务端 TCP 回环链路，由独立的接收端处理，因此同名询问、粗校验、进度与结果与发给其他客户端完全一致。
- 传输弹窗与同名询问只显示在发起方；被动应答方（如 A 从 B 下载时的 B）无人值守、不弹任何交互窗口，只记录日志。发起方完成预检与询问后才放行数据。
- 大批量文件检验时显示非模态「正在校验文件」窗口并实时更新进度。点「放弃本批任务」或关闭窗口会中止当前批次，并向对方发送放弃信号；对方收到后立即停止检验，且不再回复该任务的任何后续消息。检验正常结束时窗口自动关闭，不会误触发放弃。

## 构建

依赖：CMake ≥ 3.25、C++17 编译器、Qt 6（Core / Network / Widgets / Test）。

```bash
cmake -S . -B build -DCMAKE_PREFIX_PATH=<Qt6 安装前缀>
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Windows + MSYS2 clang64 示例：

```bash
cmake -S . -B build -G Ninja \
  -DCMAKE_CXX_COMPILER=C:/msys64/clang64/bin/clang++.exe \
  -DCMAKE_PREFIX_PATH=C:/msys64/clang64
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

## 打包（Windows）

一键构建 + 打包脚本在 `Script/PackBuild.py`（仅支持 MSYS2 clang64 工具链，需 `ntldd` 与 NSIS）：

```bash
python Script/PackBuild.py --release --pack --yes
```

产物在 `build-pack-release/`：

- `bin/`：可独立分发的绿色目录（自动 `windeployqt` 并收集 Qt / 运行库 DLL）
- `relayer-setup-x64-v<版本>-release-<commit>.exe`：NSIS 安装包（用户级安装，不弹 UAC）
- `relayer-portable-x64-v<版本>-release-<commit>.zip`：绿色版压缩包

`Script/msys2_deps.py` 是 `msys2Pack` 的等价实现，CI 上用它收集运行库。打 tag（`v*`）时 `.github/workflows/ci.yml` 会自动构建、打包并发布 Release，发布说明取自 `.github/release-notes/<tag>.md`。

## 使用

启动服务器（无参数时默认监听 `0.0.0.0:9868`，免认证；提供 `--token` 才启用口令认证）：

```bash
./relayerd                                                  # 0.0.0.0:9868，无认证
./relayerd --host 127.0.0.1 --port 9868 --token mysecret    # 启用口令认证
```

启动图形客户端：填写服务器、端口与口令（服务器启用认证时才需要），点「连接」。服务器地址既可以是 IP（如 `192.168.1.10`），也可以是主机名（如 `DESKTOP-XXXX`、`server.local`）；主机名交给系统解析，其中 `.local` 这类 mDNS 名称需要系统安装了 mDNS 解析器才能解析，无法解析时会明确提示。本机 ID 在「设置」里查看或修改，首次启动会自动生成（形如「快乐的小猫」）并写入配置文件，重启保持不变。GUI 为单例启动；再次运行会把已打开窗口置前，不会打开第二个实例。连接后，在在线列表右键某个客户端选「与它通信」，随后在下方本地/远端浏览区进行拖放或右键操作。文件浏览的路径下拉默认只列家目录与所有盘符（含映射盘符），其他路径直接输入或粘贴。

启动无人值守 Peer：

```bash
./relayer-cli --host 127.0.0.1 --port 9868 --id backup-node --token mysecret
```

`--id` 省略时会自动生成临时 ID。

## 目录结构

```
src/core/     协议、帧编解码、认证、共享消息类型
src/server/   中转服务器
src/client/   连接管理、文件服务、任务服务（GUI 与 CLI 共用）
src/gui/      主窗口、文件浏览、传输弹窗、路径对照、任务面板、自绘菜单图标
src/cli/      命令行 Peer
Third/        第三方 SingleApplication（GUI 单例启动）
tests/        协议与集成测试
app/Resource/ 三个可执行文件的图标（qrc 与 NSIS 共用）
cmake/        exe 图标与版本信息嵌入
Script/       构建打包脚本、NSIS 配置、运行库收集
.github/      CI 工作流、issue / PR 模板、发布说明
```

## 说明

- 压缩目录（`TaskKind::CompressDir`）目前为预留接口，尚未实现实际压缩。
- 口令不会写入配置文件；GUI 的本机 ID、窗口位置等设置保存在当前用户目录下的 `~/.config/relayer/relayer.ini`（Windows 为 `%USERPROFILE%\.config\relayer\relayer.ini`），不随二进制位置变动，绿色版与安装版共用同一份。
- 路径对照单独保存在同目录的 `mappings.json`，缩进格式、UTF-8、非 base64，可直接手工编辑（退出 GUI 后再改，避免被程序回写覆盖）。结构为 `{"version":1,"current":"当前配置名","profiles":[{"name":"配置名","entries":[{"name":…,"type":"File"/"Dir","tags":…,"localPath":…,"remotePath":…,"remoteId":…}]}]}`。文件不存在时直接创建默认配置；不做旧版 INI 对照数据导入（v1.0 前不做兼容）；解析失败的 JSON 会另存为 `mappings.json.bad`，不会直接覆盖。
