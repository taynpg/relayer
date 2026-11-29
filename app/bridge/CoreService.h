#pragma once

#include <QObject>
#include <QString>
#include <QStringList>
#include <asio/io_context.hpp>
#include <atomic>
#include <map>
#include <memory>
#include <string>
#include <thread>

#include "relayer/cli/Client.h"

// Core → Qt 适配层（见 docs/DESIGN.md §3.7）。
//
// 职责只有三条：
//   1. 生命周期：持有 io_context 与运行它的 io 线程；cli::Client 的实例
//      也由它持有。GUI 线程永不直接碰 Client。
//   2. 线程边界：Client 的状态机是"只在事件循环线程上读写"的单线程设计
//      （见 cli/Client.cpp 文件头），而 GUI 的事件循环在另一个线程。所以
//      所有对 Client 的调用都 asio::post 到 io 线程执行；Client 的回调
//      都发生在 io 线程，信号用跨线程 queued 连接投递回 GUI 线程。
//   3. 字符串边界：core 侧一律 UTF-8 std::string，Qt 侧一律 QString，
//      转换只发生在这里（QString 与 UTF-8 互转是无损的，含中文路径）。
//
// 刻意**不做**的事：
//   - 不把 core 的类型包成 Qt 类型再到处传——POD 的转换在本类边界一次做完；
//   - 不实现"同时跑多个操作"。CLI 门面是一次一操作的，v1 的多任务并行是
//     阶段 F 的功能，到时候每任务一个 Client 实例即可，现在不预造。

namespace relayer::app {

// 在线对端的 Qt 侧视图（PeerEntry 的 QString 版，供表格直接用）。
struct PeerRow {
    QString id;
    QString address;
};

// 远端目录列举的一条（core::session::RemoteEntry 的 QString 版）。
struct RemoteRow {
    QString name;
    bool isDir = false;
    quint64 size = 0;
    qint64 mtime = 0;
};

// 批量路径查询的单条结果（PROTOCOL.md §11.11）。与请求的路径一一对应、
// 顺序相同——按下标对回发送任务的每一项。
struct RemoteMetaRow {
    bool exists = false;
    bool isDir = false;
    quint64 size = 0;
    qint64 mtimeMs = 0;    // 0 = 没有（不存在或取不到）
    QString fingerprint;   // 空 = 无法粗判内容
};

// 一次连接所需的全部参数。收拢成结构体而不是继续给每个方法加参数：
// sendFile 已经 6 个参数，且这三项在所有操作里总是一起出现。
struct ConnInfo {
    QString host;
    quint16 port = 0;
    QString password;

    // 声明"中继已关闭认证"（对应服务端 --allow-no-auth）。
    // 不从 password 为空自动推断：漏填口令应当报错，而不是静默降级成
    // 不认证——与服务端侧"要关认证必须显式 --allow-no-auth"是同一条
    // 原则在客户端的镜像。
    bool noAuth = false;

    // 本机标识（PROTOCOL.md §11.7）。空 = 由中继分配 client-N。
    //
    // 非空时客户端认证后立刻声明它：接受则本机 id 固定下来（跨重连不变），
    // 被占用则连接失败。对照表的对端 id 依赖这个稳定性——id 漂移会让
    // "这行固定发 A"悄悄变成发给别人。
    QString requestedId;
};

class CoreService : public QObject
{
    Q_OBJECT

public:
    explicit CoreService(QObject* parent = nullptr);
    ~CoreService() override;

    CoreService(const CoreService&) = delete;
    CoreService& operator=(const CoreService&) = delete;

    bool busy() const noexcept
    {
        return busy_;
    }

    // busy 是否属于"接收挂起等文件"——这种忙可以被打断（见 runOrAfterReceive），
    // 真正的传输忙不能。
    bool canPreempt() const noexcept
    {
        return busy_ && receivePending_;
    }

    // 最近一次失败是否属于连接级失败（中继断开/对端失联，见
    // cli::Outcome::connectionLost）。任务批次凭它决定"剩余项不再发"。
    // 在 finishOperation 发出 operationFinished 之前置位，GUI 槽读到的
    // 一定是本次结论的值。
    bool lastFailureConnectionLost() const noexcept
    {
        return lastConnectionLost_.load(std::memory_order_acquire);
    }

    // 把本地文件发给对端。remoteName 为空时用本地文件名。
    // 返回 false = 真忙（传输中），本次请求被拒绝；true = 已开始或已排队。
    //
    // 常驻会话活着时在**那条连接上**发（不新建连接、不换本机 id、
    // 不打断接收）；会话不在时回落到一次性连接。
    bool sendFile(const QString& localPath, const QString& remoteName, const QString& toPeerId,
                  const relayer::app::ConnInfo& conn);

    // 批量发送里的一路（阶段 F 的多任务并行）。
    //
    // 与上面的 sendFile 是两条**刻意分开**的路径：
    //   - sendFile 搭常驻接收会话（id 稳定、不换号），但只能串行——一条
    //     TCP 上同时跑两个文件，窗口和 sessionId 会互相打架；
    //   - sendFileTask 每次新建一条连接，多路可以并存。
    //
    // 并发的代价是每路多一次握手。换来的是"发往 B/C/D 的三行同时进行"，
    // 对跨网（RTT 明显）的小文件批量收益最大；局域网里串行本来就快，收益小。
    //
    // taskId 由调用方给（RelayTaskControl 用行号），进度与结论都带着它回来。
    // 同一个 taskId 不允许重复提交。
    bool sendFileTask(qint64 taskId, const QString& localPath, const QString& remoteName, const QString& toPeerId,
                      const relayer::app::ConnInfo& conn);

    // 取消某一路并发发送（停止批次时用）。结论仍会经 sendTaskFinished 回来
    // ——"取消"不是一个静默动作，界面要能据此把该行标成"已取消"而不是
    // 一直停在"传输中"。
    void cancelSendTask(qint64 taskId);

    // 有几路"搭车发送"正在进行（会话内发送）。
    //
    // 是**计数**不是布尔：双连接之后多路可以同时在跑（批量任务就靠这个），
    // 用布尔的版本会让第一路完成时把后面的结论当成"重复"丢掉。
    bool sendInFlight() const noexcept
    {
        return sendCount_.load(std::memory_order_acquire) > 0;
    }

    // 挂起等待别人发文件，落到 targetDir 目录。
    void startReceive(const QString& targetDir, const relayer::app::ConnInfo& conn);

    // 拉一次在线列表，结果从 peerListReceived 发出。返回值语义同 sendFile。
    bool listPeers(const relayer::app::ConnInfo& conn);

    // 刷新在线列表：常驻接收会话活着时在**那条连接上**问（不换 id、不
    // 打断接收），否则回落到 listPeers 的临时连接探测。返回 false =
    // 传输中无法刷新，调用方负责提示。
    bool refreshPeers(const relayer::app::ConnInfo& conn);

    // 在常驻会话上问一次远端目录（PROTOCOL.md §11.8）。
    //
    // 返回 false = 没有可用的常驻会话（没连接、或正在传输）。**不回落成
    // 新连接**：那会顶掉接收会话、换掉本机 id，是文档里反复警告的回归。
    // absPath 是**对端视角的绝对路径**（DESIGN.md §3.8）。空 = 根列表
    // （盘符 + 家目录）。
    bool browsePeerOnSession(const QString& peerId, const QString& absPath);

    // 在常驻会话上请对端把某个文件发过来（PROTOCOL.md §11.9）。
    // absPath 是**对端视角的绝对路径**。文件落到本机的接收目录或 intoDir
    // ——落点由本机决定，对方无权指定（协议里这条是写死的）。
    // asArchive=true：absPath 指向**目录**，请对端打包成 tar.xz（§11.10）。
    // 归档请求要等对端压缩完才回应答，超时是 120 秒。
    //
    // intoDir 非空 = 这一次收到的东西落到那里，收完**自动恢复**成全局接收
    // 目录（对照表的行级下载：每行有自己的本地目录，不能一次下载就把整个
    // 会话的落点永久改掉）。空 = 用全局接收目录。
    bool pullFileFromPeer(const QString& peerId, const QString& absPath, bool asArchive, const QString& intoDir = QString());

    // 批量查对端一批绝对路径的元信息（PROTOCOL.md §11.11）。
    //
    // 用途：发送前检查。结果按**请求顺序**回在 pathMetaFinished 里，
    // 条数与请求一致（不一致时整批失败——按下标对不上就是错位，错位的
    // 覆盖提示会让用户点到别的文件上）。
    bool askPathMeta(const QString& peerId, const QStringList& absPaths);

    // ------------------------------------------------------------------
    // 远端文件操作（PROTOCOL.md §11.12）
    // ------------------------------------------------------------------
    //
    // 都是"让**对端**在它自己的盘上做一件事"，与列举、取回并列。全部搭在
    // 常驻接收会话上：新开连接会顶掉接收会话、换掉本机 id。
    //
    // 返回 false = 当前不能做（没连接、正在传输，或已有别的远端请求在飞）。
    // 结论统一从 remoteFileOpFinished 回来——一个信号而不是五个：
    // 调用方都是"发出去、等一个结论、刷新面板"，区别只在 kind 与 result。
    //
    // kind 取值："sha256" / "rename" / "mkdir" / "delete" / "unpack"。
    // 用字符串而不是 cli::FileOpKind：这个头文件不该把 cli 的枚举泄进 Qt 层。
    bool remoteOpSha256(const QString& peerId, const QString& absPath);
    bool remoteOpRename(const QString& peerId, const QString& absPath, const QString& newName);
    bool remoteOpCreateDir(const QString& peerId, const QString& absPath);
    bool remoteOpDelete(const QString& peerId, const QStringList& absPaths);
    bool remoteOpUnarchive(const QString& peerId, const QString& absPath);

    // 中止当前操作（硬停：不发 cancel 帧，与 CLI 的 abort 同语义）。
    void cancelCurrent();

signals:
    // 操作开始（busy=true）/结束（busy=false）。
    void busyChanged(bool busy);

    // 自己被分配的身份。可能多次发出（见 ClientConfig::onIdAssigned 注释）。
    void assignedIdChanged(const QString& id);

    // 本次会话实际生效的传输选项（来自设置对话框）。
    //
    // 为什么值得单独发一条：**"我以为加密了"是这类功能最坏的失败方式**。
    // 用户勾了加密、口令却两边不一致，或者设置没保存上，界面上看不出任何
    // 区别——错误只会在对端断开时以一句"解密失败"出现。所以每次建配置
    // 就把实际生效的值报给界面，由主窗口写进日志。
    void securityChanged(bool encrypted, bool compressed);

    // 断线重连的过程（Attempt 从 1 开始，delayMs 是这次等多久）。
    //
    // 重连**不是失败**：操作还在跑，只是暂时没有链路。界面上要把它和
    // "传输失败"分开写，否则用户会把"重连中"读成"传完了/传砸了"。
    void reconnecting(int attempt, int delayMs);
    void reconnected();

    // 常驻接收收完一个文件。操作本身不结束（busy 不翻转），会话继续
    // 等下一个文件——id 因此保持稳定，发送方的对端表不会过期。
    void fileReceived(const QString& targetPath);

    // 常驻接收下某一次接收失败（连接还活着，会话原地重建继续等）。
    // 与 fileReceived 对称：busy 不翻转、id 不变，GUI 只需要记日志。
    void receiveFailed(const QString& message);

    // 传输进度。bytesPerSecond 是最近 1 秒窗口内的速率（cli::Client 算好
    // 的），0 表示样本还不够一次窗口——界面显示占位而不要显示假速度。
    void progressChanged(quint64 bytesDone, quint64 bytesTotal, double bytesPerSecond);

    // 批量发送中某一项的进度与结论。与上面两个信号分开，因为并发时
    // "这次进度是谁的"必须能区分——只有一组进度数字的界面在多路并发下
    // 会把 B 的进度画到 C 那一行上。
    void sendTaskProgress(qint64 taskId, quint64 bytesDone, quint64 bytesTotal, double bytesPerSecond);
    void sendTaskFinished(qint64 taskId, bool ok, const QString& summary, const QString& technicalDetail);

    // 一次操作的最终结论。发出后 busy 变 false，之后不会再有该操作的信号。
    // technicalDetail 失败时可能非空（Status 的 message）。
    void operationFinished(bool ok, const QString& summary, const QString& technicalDetail);

    // 一次**发送**的结论（每个文件一次）。与 operationFinished 的区别是
    // 语义层级：operationFinished 表达"会话/操作结束"（busy 翻转、可能要
    // 重连换 id），sendFinished 只表达"这个文件发完了"，常驻会话照旧
    // 活着——GUI 的接收状态机绝不能被它推动。
    void sendFinished(bool ok, const QString& summary, const QString& technicalDetail);

    // list 的结果。与 operationFinished 同批到达（先列表后结论）。
    void peerListReceived(const QList<relayer::app::PeerRow>& rows);

    // 远端列举的结果（browsePeerOnSession 的回程）。一次请求一次信号，
    // 会话不结束。
    // rootListing=true 表示这是一次根列表（条目名是完整路径，不是单段名）。
    void remoteBrowseFinished(bool ok, bool rootListing, const QString& summary, const QList<relayer::app::RemoteRow>& rows);

    // 批量路径查询的结果（askPathMeta 的回程）。rows 与请求的路径一一对应、
    // 顺序相同；ok=false 时 rows 为空，summary 说明原因。
    void pathMetaFinished(bool ok, const QString& summary, const QList<relayer::app::RemoteMetaRow>& rows);

    // 取回请求的结论（收到对端应答时触发，**不是**文件传完）。
    // ok=true 只表示"对方接受了"，文件随后由接收路径报告落点。
    void remotePullFinished(bool ok, const QString& summary);

    // 目录取回的包已自动解开（PROTOCOL.md §11.10.6 的补完）。
    // ok=false 时包会**保留**在接收目录，detail 说明原因。
    void archiveExtracted(bool ok, const QString& dir, const QString& detail);

    // 远端文件操作的结论（PROTOCOL.md §11.12）。
    //
    // result 的含义按 kind 决定：sha256 → 十六进制摘要；unpack → 解出的目录；
    // delete → 没删掉的路径（换行分隔，全成功时为空）；rename/mkdir → 空。
    void remoteFileOpFinished(const QString& kind, bool ok, const QString& summary, const QString& detail, const QString& result);

private:
    void startIoThread();
    void runOnIo(std::function<void()> fn);

    // 操作入口的统一闸门：
    //   - 空闲：同步置 busy，直接跑 beginOp（io 线程）；
    //   - 接收挂起：抢占——取消接收，beginOp 排队等接收的 onDone 落地后执行；
    //   - 传输中：返回 false，调用方负责提示。
    // beginOp 在 io 线程执行，负责建 Client 并发起操作。
    bool runOrAfterReceive(std::function<void()> beginOp);

    // 远端文件操作的统一入口（上面五个公开方法都走它）。
    bool runRemoteOp(cli::FileOpRequest req, const QString& kind);

    // ClientConfig 组装。回调里 emit 的都是 Qt 信号——从 io 线程 emit
    // 跨线程信号是安全的（AutoConnection 退化为 QueuedConnection）。
    cli::ClientConfig makeConfig(const relayer::app::ConnInfo& conn);

    // 最近一次建 Client 用的连接参数指纹（host:port:认证方式:口令）。
    // 只在 GUI 线程读写（makeConfig 与 refreshPeers 的调用方都在 GUI
    // 线程），refreshPeers 靠它判断"表单里的地址是否还是当前会话的
    // 地址"——用户改了地址再点连接，必须换新连接，不能在旧会话上问
    // 旧服务器的列表。
    QString activeConnKey_;

    // 一次操作的公共收尾（io 线程，onDone 回调里调）。
    void finishOperation(const cli::Outcome& o, bool withPeerList);

    // 会话内发送的结论（io 线程，Client 的 sendOnSession 回调里调）。
    void onSendFinished(const cli::Outcome& o);

    // 一次性连接上的发送收尾：发 sendFinished 并翻转 busy（io 线程）。
    void finishSendOperation(const cli::Outcome& o);

    // 常驻会话 + 表单参数一致 + 当前没有发送在跑 → 可以搭车发送。
    bool canSendOnSession(const relayer::app::ConnInfo& conn) const;

    // 下一次收到的 .tar.xz 要不要自动解开。**只在 io 线程读写**。
    //
    // 不放进 ClientConfig：常驻接收会话的 config 在 startReceive 时就定死了，
    // 而"这一次取回是目录"是运行时的、逐次的决定。别人主动发来的 .tar.xz
    // 不能擅自解开——那可能正是用户想收的包。
    bool unpackNextArchive_ = false;

    // 会话的默认接收目录（startReceive 时记下）。**只在 io 线程读写**。
    // 行级下载临时改落点之后，靠它改回原处。
    std::string defaultReceiveDir_;

    // 正在等"落到指定目录"的那次取回的落点；空 = 没有临时落点要还原。
    // **只在 io 线程读写**（pullFileFromPeer 的 post 里置、onFileReceived /
    // onReceiveFailed 里清）。
    std::string pullTargetDir_;

    // 把临时落点改回 defaultReceiveDir_（io 线程）。
    void restoreReceiveDir();

    // 真正发起取回（io 线程）。与 pullFileFromPeer 分开是因为后者要先做一次
    // "这东西还在不在"的预检，预检的回程里再调这里。
    void startPull(std::string peer, std::string path, bool asArchive, std::string into);

    asio::io_context ctx_;

    // 让 ctx.run() 在没有事件时也不返回，否则 io 线程一空闲就退出，
    // 下一个操作就没线程可用了。销毁时用 guard_.reset() + ctx.stop() 收。
    asio::executor_work_guard<asio::io_context::executor_type> guard_;

    std::thread ioThread_;
    std::atomic<bool> stopping_{false};

    // 以下成员只属于 io 线程（与 cli::Client 的单线程契约一致），
    // GUI 线程不碰；busy_ 是唯一例外，它是 atomic。
    //
    // client_ 的生命周期：操作结束后**保留**而不是立即释放——Client 的
    // finish 调用点返回后还会访问自己的成员，在回调栈上析构是 use-after-free。
    // 释放发生在两处：下一次操作时替换（post 进 io 线程执行，不在回调栈上）、
    // 以及 CoreService 析构（此时 io 线程已 join）。
    std::shared_ptr<cli::Client> client_;
    std::string lastId_;   // 去重：同一个 id 不重复发 assignedIdChanged

    // busy_ / receivePending_ 是 atomic：GUI 线程读它们做闸门判断，
    // io 线程写。
    //
    // busy_ 的含义是"**有一个会话在跑**"，不是"忙得不能做别的"——双连接
    // 下常驻会话本来就是长期存在的，它几乎恒为 true。想判断"能不能再开
    // 一个操作"，要看 receivePending_（有常驻接收会话 = 可以并发）。
    std::atomic<bool> busy_{false};
    std::atomic<bool> receivePending_{false};

    // 在飞的搭车发送路数。**只由 io 线程写**（发起时 +1、结论回调里 -1），
    // GUI 线程读它做提示。
    std::atomic<int> sendCount_{0};

    // 最近一次结论的连接级失败标记（io 线程写、GUI 线程读，见
    // lastFailureConnectionLost() 的注释）。
    std::atomic<bool> lastConnectionLost_{false};
};

}   // namespace relayer::app

Q_DECLARE_METATYPE(relayer::app::PeerRow)
Q_DECLARE_METATYPE(relayer::app::RemoteRow)
Q_DECLARE_METATYPE(relayer::app::ConnInfo)
