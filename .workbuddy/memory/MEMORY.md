# relayer 项目长期约定

- 目录：`D:/relayer`；工具链：MSYS2 clang64 + Qt 6.12.1 + CMake/Ninja + C++17。
- 三个产物：`relayer`（Qt Widgets GUI）、`relayer-cli`（无人值守 Peer）、`relayerd`（中转服务器），共享 `relayer_core`。
- 架构铁律：每个 C 与 S 保持两条 TCP（控制 + 数据），文件数据只走数据通道；S 仅按目标 ID 与通道类型转发，不落盘、不解释 PeerMessage。
- 协议 v1 帧头 24 字节大端：magic `RLYR`、version、type、length、sequence、reserved；最大载荷 64 MiB；消息体使用自定义长度前缀字符串（UTF-8，上限 4096 字节）防止恶意长度分配。
- 认证：nonce 挑战 + HMAC-SHA256(nonce, token)；token 不落配置文件、不上线；口令认证，业务数据明文。压缩功能暂不做，只保留 PeerMessageType 号段 30/31 给后台任务。
- 用户偏好：分阶段增量交付，每步构建+测试+简短反馈；优先复用经过验证的实现，Qt-Base 范围内优先用 Qt 类型保证跨平台；第三方库须先询问。
- 构建：`cmake -S D:/relayer -B D:/relayer/build -G Ninja -DCMAKE_PREFIX_PATH=C:/msys64/clang64 -DCMAKE_CXX_COMPILER=C:/msys64/clang64/bin/clang++.exe`；运行前 PATH 加 `C:/msys64/clang64/bin`。
- 命名坑：Qt signal 名 `connected()` 不能再用作同义查询方法（用 `isConnected()`）；`toString` 在 `using namespace core` 下会与 QtTest 泛型 toString 冲突（用 `typeName()`）。
