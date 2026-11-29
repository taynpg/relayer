#include "relayer/cli/Client.h"

#include <algorithm>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <chrono>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <map>
#include <utility>

#include "RemoteFs.h"
#include "relayer/common/crypto/Sha256.h"
#include "relayer/core/net/ControlLink.h"
#include "relayer/core/net/TransferLink.h"
#include "relayer/core/protocol/PayloadCipher.h"
#include "relayer/core/session/DataChannel.h"
#include "relayer/core/session/FileList.h"
#include "relayer/core/session/FileOp.h"
#include "relayer/core/session/PathMeta.h"
#include "relayer/core/session/PathText.h"
#include "relayer/core/session/PeerTable.h"
#include "relayer/core/transfer/TransferPeer.h"
#include "relayer/filestore/TarXzArchiver.h"

// Client 的实现：**双连接**客户端门面。
//
//   control_  常驻控制连接（net::ControlLink）—— 认证、在线表、列举、
//             元信息、文件操作、数据通道协商。每个请求带请求号，多条可以
//             同时在飞。
//   data_     数据连接（net::TransferLink）—— 只跑文件传输的帧，按需建立。
//
// 与上一版的根本差别，一句话：**应答不再靠"下一个回来的就是我的"配对**。
// 上一版每条连接上一次只能挂一个请求，于是"列举、元信息、取回、远端操作"
// 四者必须互斥，而且传输期间连列举都做不了（同一条 TCP 上数据帧会把控制帧
// 压在写队列后面）。
//
// 直接后果是代码短了：上一版有一大张 dispatch() 表，按"帧类型 + 哪个在飞
// 标志位"判断这帧归谁；现在每个请求的回调自带上下文，那张表连同
// browseActive / metaActive / pullActive / opActive 四个标志位一起消失。
//
// 线程模型不变：所有成员只在 io 线程上读写，没有锁。回调里可以直接发下一个
// 请求（ControlLink 保证回调时 pending 表已经干净）。

namespace relayer::cli {

namespace {

using core::net::ControlLink;
using core::net::TransferLink;
using protocol::Frame;
using protocol::FrameType;
namespace transfer = core::transfer;

// 数据通道协商的重试节奏。
//
// 为什么要重试：双方都在控制连接就绪后立刻建自己的数据连接，但两条连接的
// 握手是并行的，先到的一方问"你的数据连接叫什么"时，另一方可能还在握手。
// 那时它回 kNotReady，而这不是错误——协议里明写了它是"暂时建不起来"。
// 200ms × 40 = 8 秒，覆盖 PBKDF2 在慢机器上的握手时间。
constexpr auto kNegotiateRetryDelay = std::chrono::milliseconds(200);
constexpr int kNegotiateMaxAttempts = 40;

// 重连之后的协商预算。
//
// 对端这时往往也在重连：它要先连上中继、再把数据连接拿起来，才轮得到
// 应答我们。8 秒在这个场景里偏紧——"对端其实回来了，发送方已经放弃"。
// 150 × 200ms = 30 秒，仍然有界。
constexpr int kNegotiateMaxAttemptsAfterReconnect = 150;

// 慢请求的应答时限：目录取回、解压、整文件哈希、递归删除的应答都在**对端
// 干完之后**才发（PROTOCOL.md §11.10.2 / §11.12）。
//
// 这个数必须与打包上限对得上，否则"合法的慢"会被自己的超时掐死：
//
//   RemoteFs::kMaxPackBytes = 256 MiB
//   打包吞吐实测 ≈ 1.3 MiB/s（80 MiB 内容不可压的目录，xz 只用得上这一个量级；
//   系统 `tar | xz -1` 在同样数据上是 2.5 MiB/s，可见瓶颈是 LZ 搜索而不是
//   我们的 I/O 路径）
//   → 最坏 256 / 1.3 ≈ 200 秒，再给慢盘留一倍余量 → 600 秒。
//
// 整文件哈希按文件大小线性增长，没有打包那样的上限：本机 SSD 上几百 MB/s，
// 网络盘只有几 MB/s 到几十 MB/s，几十 GiB 的文件要跑几十分钟。所以慢活除了
// 这个单轮时限，还要 ControlLink 的续期（对端在线就一直等），单靠调大这个
// 常数只能把阈值往后挪，治不了根。
//
// 120 秒的老值只够 156 MiB：超过就把"正在打包"报成"对端可能已离线"，
// 方向完全指错。真嫌慢该去改打包吞吐（换 zstd / 多线程 xz），而不是把
// 超时调回去。
constexpr auto kSlowAskTimeout = std::chrono::seconds(600);

std::string fileNameOf(const std::string& path)
{
    filestore::PathPolicy policy;
    return policy.fileName(path);
}

// 数据连接的 id：`<控制连接 id>~d`。
//
// 服务端把 `~d` 后缀保留给内部连接（session::kInternalIdSuffix），在线列表
// 会把它过滤掉——用户看到的"在线对端"是人，不该多出一条自己的数据连接。
//
// 为什么不用服务端分配的 client-N：那个号每次重连都变，对端缓存的
// "数据连接 id"立刻过期；声明成确定的名字后，重连后仍然叫同一个名字。
// 超长时退回不声明（用分配的号），代价只是它会出现在在线列表里。
std::string dataIdFor(const std::string& controlId)
{
    if (controlId.empty()) {
        return {};
    }
    const std::string candidate = controlId + "~d";
    if (candidate.size() > core::session::kMaxDataChannelIdBytes) {
        return {};
    }
    return candidate;
}

// 速率计：最近一秒窗口内的平均速率（字节/秒）。
//
// ## 为什么不是 Δ字节 / Δt
//
// 进度回调是 100ms 一拍（TransferLink::Config::progressInterval），所以
// 上一版那种"两次回调之间的增量除以两次回调之间的时间"其实是在 **0.1 秒**
// 的窗口上测速：一个 256 KiB 的块晚到一拍、或者 TCP 攒了一批才交给上层，
// 单次结果就能差两三倍。界面 100ms 刷一次，用户看到的就是速度在
// 2 MiB/s 和 20 MiB/s 之间来回闪（2026-11-29 报的"跳动太大"）。
//
// ## 为什么是"窗口两端"而不是"瞬时值的滑动平均"
//
// 平滑一串已经失真的读数，得到的还是失真；直接拿窗口两端的总字节数与
// 总时间相除，才是"这 1 秒里实际过去了多少数据"。1 秒的选择：块级抖动
// 被摊平，而 1 秒的滞后经过 100ms 一次的界面刷新后基本看不出来。
//
// 样本上限由窗口/间隔决定（约 11 个），不需要额外设限。
class SpeedMeter
{
public:
    static constexpr auto kWindow = std::chrono::milliseconds(1000);

    // 丢掉全部样本：下一次 update 会以当时的计数为起点重新计时。
    // 重新挂上链路（重连续传）时调一次——否则窗口会跨过那段沉默，
    // 恢复后的第一秒显示的是"断线期间的平均"，也就是接近 0。
    void clear()
    {
        samples_.clear();
    }

    // 喂一次计数，返回窗口内的速率；样本不够（第一拍）时返回 0，
    // 调用方据此显示 "-"——显示一个凭一拍算出来的速度比显示占位更糟。
    double update(std::uint64_t bytes, std::chrono::steady_clock::time_point now)
    {
        // 计数倒退 = 换了一路/换了一个文件（接收侧的计数会回到 0），
        // 旧样本与新计数没有可比性。
        if (samples_.empty() || bytes < samples_.back().bytes) {
            samples_.clear();
            samples_.push_back({now, bytes});
            return 0.0;
        }

        samples_.push_back({now, bytes});

        // 只留"窗口起点"及其之后的样本：front 是最后一个不晚于
        // now - kWindow 的样本，于是跨度总是 ≥ 1 秒（样本攒够之后）。
        const auto boundary = now - kWindow;
        while (samples_.size() > 1 && samples_[1].at <= boundary) {
            samples_.pop_front();
        }

        const auto span = std::chrono::duration<double>(samples_.back().at - samples_.front().at).count();
        if (span <= 0.0) {
            return 0.0;
        }
        return static_cast<double>(samples_.back().bytes - samples_.front().bytes) / span;
    }

private:
    struct Sample {
        std::chrono::steady_clock::time_point at;
        std::uint64_t bytes = 0;
    };
    std::deque<Sample> samples_;
};

}   // namespace

struct Client::Impl {
    Impl(asio::io_context& ctxIn, ClientConfig cfg, std::function<void(const ProgressReport&)> prog,
         std::function<void(const Outcome&)> done)
        : ctx(ctxIn), config(std::move(cfg)), onProgress(std::move(prog)), onDone(std::move(done)),
          alive(std::make_shared<char>(0)), reconnectTimer(ctxIn), idleTimer(ctxIn), watchdog(ctxIn), connectTimer(ctxIn),
          cipher(protocol::PayloadCipher::fromPassphrase(config.encryptPassphrase))
    {
        // 口令派生只做一次（PBKDF2 两万次迭代）：控制连接与数据连接用的是
        // 同一个口令、同一把密钥。空口令返回 nullptr，表示"不加密"——
        // 刻意不用"空密钥加密"，那样"忘填口令"会变成静默的弱加密。
    }

    // ---- 基本 ----

    asio::io_context& ctx;
    ClientConfig config;
    std::function<void(const ProgressReport&)> onProgress;
    std::function<void(const Outcome&)> onDone;

    filestore::StdFileStore store;

    // 回调存活的凭据。Impl 由 unique_ptr 持有，回调里没法用 weak_ptr 指到
    // 它，而 asio 的异步回调可能在 Client 析构之后才轮到（定时器、连接关闭
    // 通知）。所以每个捕获 `this` 的异步回调都同时持有一个 weak_ptr，进回调
    // 先判 expired()==false 再用 `this`。
    //
    // 早先这里的判据是"shared_ptr::use_count() == 1"，那种写法只要别处多拷
    // 一份引用就会误判成"还活着"。现在统一用 weak_ptr + expired()。
    std::shared_ptr<char> alive;

    // 正在析构。析构期间不能再往上层报结论——那时上层对象可能已经没了。
    bool destroying = false;

    // ---- 连接 ----

    std::shared_ptr<ControlLink> control;
    std::shared_ptr<TransferLink> data;

    enum class DataState {
        kIdle,
        kConnecting,
        kReady,
        kFailed,
    };
    DataState dataState = DataState::kIdle;
    std::vector<std::function<void(bool)>> dataWaiters;
    std::string dataId;            // 本机数据连接的 id（协商时告诉对端的就是它）
    std::string requestedDataId;   // 声明给服务端的名字（`<控制连接 id>~d`）
    // 等 claim 生效的兜底。claim 可能失败（名字被占用），那时永远不会等到
    // 真名，不能无限等——用临时号也能工作，只是对端缓存的 id 会随重连变。
    asio::steady_timer claimWait{ctx};
    bool claimWaitStarted = false;

    // 数据连接的"代次"。每重建一次自增，旧链路的 onReady / onClosed 靠它
    // 作废——**必须**有这道闸：被换掉的旧对象还排在队列里的回调，会把新
    // 链路刚设好的状态改回去（状态说就绪、实物是死的）。那种不一致没有
    // 任何日志痕迹，只表现为"取回永远失败、而且报的是对端的问题"。
    std::uint64_t dataGen = 0;

    // 对端控制连接 id → 对端数据连接 id。协商一次就记住，之后直接复用。
    std::map<std::string, std::string> peerDataIds;

    // 在飞的协商：peer → 等待者。同一对端只发一次请求，多个调用方排队。
    struct Negotiation {
        std::vector<std::function<void(bool, std::string)>> waiters;
        bool inFlight = false;
    };
    std::map<std::string, Negotiation> negotiations;

    // 协商失败的**原因**，按对端记着给措辞用。
    //
    // 三种情况对用户意味着完全不同的动作，全都写成"对端的数据连接不可用"
    // 只会让人去查对面，而问题可能就在本机：
    //   kSelfNotReady  本机数据连接没了/没建好 → 等一下重试，或看本机日志
    //   kPeerNotReady  对端说"我还没准备好"     → 等它连上
    //   kNoAnswer      对端一个字都没回         → 它离线了，或标识填错了
    enum class NegotiateWhy {
        kNone,
        kSelfNotReady,
        kPeerNotReady,
        kNoAnswer,
        kProtocol,
    };
    std::map<std::string, NegotiateWhy> negotiateWhy;

    // 在飞的一路发送。进度与结论都按 job 存：并发时"这条进度是谁的"
    // 必须能区分，只有一组全局数字的界面会把 B 的进度画到 C 那一行。
    //
    // ## 为什么按"本进程的稳定编号"存，而不是按 TransferLink 的 job id
    //
    // 重连会把数据连接整个换掉，旧 job id 随之作废；而这里的作业要跨重连
    // 存活（断点续传靠它）。所以两套编号分开：
    //   SendJob::id        本进程内稳定，重连前后是同一个
    //   SendJob::linkJobId 当前挂在哪条数据连接上的哪一路；0 = 已被打断、等续发
    struct SendJob {
        std::uint64_t id = 0;
        std::uint64_t linkJobId = 0;

        std::string source;
        std::string remoteName;   // 已经定好的落点名（不交给下层去猜）
        std::string peerId;       // 对端的**控制连接** id：重连后重新协商要用
        std::string peerDataId;   // 当前已知的对端数据连接 id

        // 已经因为断线重发过几次。
        int attempts = 0;

        std::function<void(const Outcome&)> done;
        std::function<void(const ProgressReport&)> progress;

        // 速率基线也按路单独算——共用一个基线会让两路的瞬时速率互相污染。
        std::uint64_t lastBytes = 0;
        SpeedMeter meter;
        double speed = 0.0;
    };
    std::map<std::uint64_t, SendJob> sends;              // key = 稳定编号
    std::map<std::uint64_t, std::uint64_t> linkToSend;   // linkJobId → 稳定编号
    std::uint64_t nextSendId = 1;

    // ---- 断线重连 ----
    //
    // 三个状态说清楚：
    //   suspended        断线了、正在重连（或等下一次重试）。这期间不结束
    //                    操作，也不让空闲看门狗把"没有进展"判成对端失联。
    //                    **整个重连周期都为真**，不按单次尝试重置。
    //   reconnectPending 当前这一次已经在排队/握手。断线会同时惊动多条路径
    //                    （控制连接的 onClosed、数据连接的 onClosed、连接
    //                    看门狗），没有它，"重试 3 次"会被记成 1 次断线
    //                    失败 3 次。
    //   reconnectAttempts 连续失败次数。成功后清零，放弃时用来报"N 次"。
    //   awaitReconnectReady 控制连接已重建、还没拿到最终身份。身份定下来
    //                    之前不能恢复数据连接——它的名字取决于身份。
    asio::steady_timer reconnectTimer;
    int reconnectAttempts = 0;
    bool suspended = false;
    bool reconnectPending = false;
    bool awaitReconnectReady = false;

    // 主动替换/关闭控制连接期间为真：那种 onClosed 是"我们自己干的"，
    // 不该被当成断线（否则重建连接这个动作本身就会触发一次重连）。
    bool closingControl = false;

    Action action = Action::kList;
    std::string assignedId;
    bool startedOnce = false;
    bool finished = false;

    // 接收目录（对端发来的文件落在这里，相对路径也按它还原）。
    std::string targetPath;

    // 一次性的自检 / 搭车动作的"只做一次"标志。
    bool selfBrowseStarted = false;
    bool selfSendStarted = false;
    bool pullStarted = false;

    // list 的结果（finish 时要搬进 Outcome）。
    std::vector<core::session::PeerInfo> peers;

    // browse 的结果。
    std::vector<core::session::RemoteEntry> remoteEntries;
    core::session::FileListStatus listStatus = core::session::FileListStatus::kOk;
    bool rootListing = false;

    // fileOp 的结果。
    std::string opSha256Hex;
    std::string opExtractedDir;
    std::vector<std::string> opFailedPaths;
    FileOpKind opKind = FileOpKind::kSha256;

    // 请求参数（一次性动作的输入）。
    std::string browsePeerId;
    std::string browseRelPath;
    std::string toPeerId;
    std::string peerPathSource;
    std::string peerPathRemoteName;

    // 进度速率的基线（接收方向；发送方向每路一个，在 SendJob 里）。
    std::uint64_t lastBytes = 0;
    SpeedMeter rxMeter;
    double lastSpeed = 0.0;

    TransferStats lastStats;

    // 空闲看门狗。传输层自己也有一个（TransferPeer 的 finalizeTimeout），
    // 但那只覆盖"收尾阶段等确认"；"传了一半对端消失"必须由调用方判——
    // 发送方进程被 kill 之后，接收方在本端观察到的唯一事实就是"没有进展"。
    asio::steady_timer idleTimer;
    std::uint64_t lastActivityBytes = 0;
    std::chrono::steady_clock::time_point lastActivity = std::chrono::steady_clock::now();
    // 传输是否真的开始过（收到过非零 total）。用它把"还没开始传"和
    // "传到一半停了"区分开——前者沉默是正常的（发送方在算摘要、对端还没
    // 点发送），后者才是故障。
    bool transferStarted = false;

    asio::steady_timer watchdog;

    // 连接看门狗：从 connect() 起算，到控制连接就绪为止。
    //
    // 必须有它。没有的话，某些"连不上"的路径（TCP 被拒、握手无响应）里
    // 连接层可能既不回调 ready 也不回调 closed，事件循环就此空转——现象是
    // 进程挂着不动，既不成功也不报错，只能靠外面 kill。手写一个上限，
    // 让每一种失败都有一个明确的结论。
    asio::steady_timer connectTimer;

    // 载荷加密（PROTOCOL.md §6）。空 = 不加密。由口令派生一次，两条连接共用。
    std::shared_ptr<const protocol::PayloadCipher> cipher;

    // 应答对端请求时的本机文件系统操作（打包、摘要、删树、路径还原）。
    //
    // 抽出去的理由见 RemoteFs.h：那一半代码不认识任何连接状态，留在 Impl
    // 里只会让"读连接状态"和"遍历目录树"互相穿插。
    //
    // 声明位置有讲究：它持有 store 与 targetPath 的引用，所以必须排在
    // 这两个成员之后（否则构造时引用还没初始化）。
    RemoteFs fs{store, targetPath};

    // ---------------------------------------------------------------------
    // 收尾
    // ---------------------------------------------------------------------

    // 结束只能发生一次。所有路径（成功、失败、超时、连接断）都走这里，
    // 否则会出现"先因为超时报错，两秒后又因为对端回帧报成功"。
    void finish(bool ok, std::string summary, Status status = Status{}, bool connectionLost = false)
    {
        if (finished) {
            return;
        }
        finished = true;
        watchdog.cancel();
        connectTimer.cancel();
        idleTimer.cancel();
        reconnectTimer.cancel();

        // 会话级结论统一由下面这次 onDone 发出，正在进行的子操作不再单独
        // 回调（上层收到两个结论会把同一项算两遍）。
        sends.clear();
        linkToSend.clear();
        negotiations.clear();
        dataWaiters.clear();

        if (data) {
            data->close();
        }
        if (control) {
            control->close();
        }

        if (destroying) {
            return;
        }

        if (onDone) {
            Outcome o;
            o.ok = ok;
            o.summary = std::move(summary);
            o.status = std::move(status);
            o.connectionLost = connectionLost;
            o.stats = lastStats;
            if (action == Action::kList) {
                for (const auto& p : peers) {
                    o.peerList.push_back(PeerEntry{p.id, p.address});
                }
            } else if (action == Action::kBrowse || !remoteEntries.empty()) {
                // 除了 ls，**自检列举**（--self-browse）也会带出目录内容，
                // 而它的 action 是 kReceive——只按 action 判会把结果丢掉，
                // 现象是"列了两项却说 count=0"。
                o.remoteEntries = remoteEntries;
                o.listStatus = listStatus;
                o.rootListing = rootListing;
            } else if (action == Action::kFileOp) {
                o.sha256Hex = opSha256Hex;
                o.extractedDir = opExtractedDir;
                o.failedPaths = opFailedPaths;
            }
            auto cb = std::move(onDone);
            onDone = nullptr;
            cb(o);
        }
    }

    // 硬上限：与传输空闲超时不是一回事。后者看"有没有进展"，本项看
    // "总共花了多久"，测试用它兜底，避免一个逻辑 bug 把 CI 拖到全局超时。
    void armHardTimeout()
    {
        if (config.hardTimeout.count() <= 0 || finished) {
            return;
        }
        watchdog.expires_after(config.hardTimeout);
        std::weak_ptr<char> token = alive;
        watchdog.async_wait([this, token](const std::error_code& ec) {
            if (ec || token.expired()) {
                return;
            }
            finish(false, "超时：操作总时长超过上限", Status::Fail(ErrorCode::kTimeout, "hard timeout"));
        });
    }

    // 空闲看门狗：500ms 一次的粗粒度检查。
    //
    // 为什么不是"每次收到帧就重置一个定时器"：那要在每个回调里插一行，
    // 漏一处就永远不超时。周期性检查只依赖两个状态（字节数、开始标志），
    // 加新代码时不会悄悄失效。
    void armIdleWatch()
    {
        if (finished || config.idleTimeout.count() <= 0) {
            return;
        }
        idleTimer.expires_after(std::chrono::milliseconds(500));
        std::weak_ptr<char> token = alive;
        idleTimer.async_wait([this, token](const std::error_code& ec) {
            if (ec || token.expired() || finished) {
                return;
            }
            checkIdle();
            armIdleWatch();
        });
    }

    void checkIdle()
    {
        if (finished || !transferStarted) {
            // 还没开始传：沉默是正常的（发送方在算摘要、接收方在等请求帧）。
            lastActivity = std::chrono::steady_clock::now();
            return;
        }
        if (suspended) {
            // 重连期间没有字节进展是**预期**的：数据连接正在重建、发送方
            // 正在等对端接受续传。这里要是照常判定，症状是"刚断线两秒就
            // 报对端失联"，把重连机制彻底抵消掉。
            lastActivity = std::chrono::steady_clock::now();
            lastActivityBytes = lastBytes;
            return;
        }
        if (lastBytes != lastActivityBytes) {
            lastActivityBytes = lastBytes;
            lastActivity = std::chrono::steady_clock::now();
            return;
        }
        const auto idle = std::chrono::steady_clock::now() - lastActivity;
        if (idle < config.idleTimeout) {
            return;
        }

        // 措辞要准：这里的结论是"对端没动静"，不是"传输失败"。对端进程被
        // kill 之后本地能观察到的**唯一**事实就是没有进展——把这点说清楚，
        // 测试失败时人才不会往错的方向查。
        finish(false,
               "对端长时间无响应（" +
                   std::to_string(std::chrono::duration_cast<std::chrono::seconds>(config.idleTimeout).count()) + " 秒无进展）",
               Status::Fail(ErrorCode::kTimeout, "peer idle"),
               // 发送方视角的"对端失联"就是连接级失败：可能是对端进程死了，
               // 也可能是中继链路断了。批次执行者凭它决定"剩余项不再发"。
               true);
    }

    // ---------------------------------------------------------------------
    // 连接
    // ---------------------------------------------------------------------

    void connect()
    {
        startControlLink(/*first=*/true);
        armHardTimeout();
        armIdleWatch();
    }

    // 建（或重建）控制连接。首次与重连共用同一份装配代码——两条路径要是
    // 各写一遍，迟早有一条忘了某个 handler，而症状是"重连成功之后 XX 就不
    // 好使了"，最难查。
    void startControlLink(bool first)
    {
        ControlLink::Config cc;
        cc.host = config.host;
        cc.port = config.port;
        cc.password = config.password;
        cc.noAuth = config.serverAllowNoAuth;
        cc.payloadCipher = cipher;
        cc.requestedId = config.requestedId;

        ControlLink::Handler h;
        std::weak_ptr<char> token = alive;

        h.onReady = [this, token](std::string id) {
            if (token.expired()) {
                return;
            }
            onControlReady(std::move(id));
        };
        h.onClosed = [this, token](Status why) {
            if (token.expired()) {
                return;
            }
            onControlClosed(std::move(why));
        };
        h.onPeerRequest = [this, token](const Frame& req, Frame& answer, ControlLink::Reply reply) {
            if (token.expired()) {
                return ControlLink::Disposition::kUnknown;
            }
            return serveRequest(req, answer, std::move(reply));
        };

        // 旧对象先关掉再换：重连时 `control` 里那条连接已经死了（或者正在
        // 死的路上），留着它只会让 canOperate() 之类的地方读到过期的状态。
        if (control) {
            closingControl = true;
            control->close();
            closingControl = false;
        }
        control = ControlLink::connect(ctx, std::move(cc), std::move(h));

        // 连接 / 认证的整体时限。握手本身有超时，这里兜的是"连 TCP 都没
        // 建立起来且没人报错"的情形。
        //
        // 重连时它也要重新上弦：中继重启期间 TCP 会立刻被拒（那条路径由
        // onClosed 收尾），但"连上了、握手却停住"只能靠这个上限。
        connectTimer.cancel();
        connectTimer.expires_after(config.connectTimeout);
        std::weak_ptr<char> ct = alive;
        connectTimer.async_wait([this, ct, first](const std::error_code& ec) {
            if (ec || ct.expired() || finished) {
                return;
            }
            if (first && startedOnce) {
                return;   // 首次连接已经就绪，看门狗完成使命
            }
            if (first) {
                finish(false, "连不上中继（" + std::to_string(config.connectTimeout.count()) + " 秒内没完成认证）",
                       Status::Fail(ErrorCode::kTimeout, "connect timeout"));
                return;
            }
            // 重连的这一次也没走完握手：计入一次失败，接着退避重试。
            //
            // 先把"这一次还在进行"的标记清掉：scheduleReconnect 靠它防重入，
            // 带着它调进来会**被自己的防重入挡回去**，于是既没有重试也没有
            // 结论——进程挂到天荒地老（症状：断线后两端都静默不动）。
            reconnectPending = false;
            awaitReconnectReady = false;
            scheduleReconnect("连不上中继（" + std::to_string(config.connectTimeout.count()) + " 秒内没完成认证）");
        });
    }

    void onControlReady(std::string id)
    {
        // ControlLink 会在两处通知：握手刚过（此时还不知道自己叫什么）与
        // 收到 kAnswerId 之后（真实 id）。所以本函数必须幂等。
        const std::string previous = assignedId;
        if (!id.empty()) {
            assignedId = std::move(id);
        }

        // 契约输出：id 由服务端分配且递增，测试无法预知接收端会拿到
        // client-几。没有这一行，测试只能靠解析 list 的输出猜，而每次
        // list 又会消耗一个新的 id——猜的过程改变答案。
        //
        // **只打非空、且只打一次**。踩过的坑：第一行若是 `ASSIGNED_ID=`，
        // 脚本 head -1 拿到空串，于是"接收端没拿到 id"这个报错出现在完全
        // 正常的连接上。声明了标识时还要多一条：临时号不算数，只认等于
        // 声明的那个（服务端会先发 client-N，改名成功后再发真名）。
        const bool identityFinal = config.requestedId.empty() || assignedId == config.requestedId;
        if (!assignedId.empty() && assignedId != previous && identityFinal) {
            std::printf("ASSIGNED_ID=%s\n", assignedId.c_str());
            std::fflush(stdout);
            if (config.onIdAssigned) {
                config.onIdAssigned(assignedId);
            }

            // 数据连接的 id 依赖控制连接的最终 id（`<id>~d`），所以在身份
            // 确定之后才建立它。提前建会拿到 `~` 后面跟着临时号的垃圾名字。
            if (action == Action::kReceive || action == Action::kSend || !config.selfSendPath.empty()) {
                ensureDataLink([](bool) {});
            }

            if (action == Action::kReceive && config.askListOnStart) {
                requestPeerList();
            }

            // 自检与搭车动作都要**最终身份**：声明了 --id 时，第一次回调的
            // id 还是临时号（甚至为空），那时发出去的 `to` 是错的。
            if (action == Action::kReceive) {
                startReceiveExtras();
            }
        }

        if (startedOnce) {
            // 重连后的恢复点。等**最终身份**再动：数据连接叫 `<身份>~d`，
            // 拿临时号建出来的连接，对端缓存的名字下一次就失效。
            if (awaitReconnectReady && identityFinal) {
                awaitReconnectReady = false;
                onLinkRestored();
            }
            return;
        }
        startedOnce = true;
        connectTimer.cancel();   // 控制连接已就绪，连接看门狗完成使命

        switch (action) {
        case Action::kList:
            requestPeerList();
            return;

        case Action::kBrowse:
            // 只要 `to` 对，不必等自己的 id——服务端在认证时就登记了这条
            // 连接，转发目标查得到。
            requestFileList();
            return;

        case Action::kSend:
            ensureDataLink([this](bool ok) {
                if (!ok) {
                    finish(false, "无法建立数据连接", Status::Fail(ErrorCode::kIoError, "data link failed"));
                    return;
                }
                negotiateDataId(toPeerId, [this](bool ok2, std::string peerDataId) {
                    if (!ok2) {
                        finish(false, negotiationFailed(toPeerId),
                               Status::Fail(ErrorCode::kTimeout, "data channel negotiation failed"));
                        return;
                    }
                    // 进度必须走 per-job 回调。`reportProgress` 一旦认出这是
                    // 某一路发送，就只调它的回调然后 return——全局 onProgress
                    // 是接收侧的通道。这里不接，CLI 的 `send` 就完全没有进度行
                    // （400 MiB 传完一行都没有，2026-11-29 实测）。
                    startSend(peerPathSource, peerPathRemoteName, toPeerId, peerDataId, {}, [this](const ProgressReport& r) {
                        if (onProgress) {
                            onProgress(r);
                        }
                    });
                });
            });
            return;

        case Action::kReceive:
            // 接收方本身不主动做事：数据连接挂好常驻 receiver 之后等对端推。
            // 自检 / 取回那几件事需要**最终身份**，所以在 onControlReady 的
            // identityFinal 分支里启动（见 startReceiveExtras）。
            return;

        case Action::kFileOp:
            runFileOpOnce();
            return;
        }
    }

    // 接收会话上的"一次性搭车动作"：自检列举、取回、自检发送。
    //
    // 三者都要求身份**最终确定**（见 onControlReady 的注释），且各自只做
    // 一次。放在这里而不是 switch 里，是因为 switch 只在第一次认证回调时
    // 跑一遍，而那时 id 可能还是空的——声明了 --id 的客户端会因此**永远
    // 不启动**这些动作，症状是 recv 挂着不动直到硬超时。
    void startReceiveExtras()
    {
        // 自检列举：在常驻接收会话上向自己发一次 kAskFileList，列完即退出。
        // 存在的理由是 CLI 的 ls 走 browsePeer（一次性连接），那条路与
        // GUI 的"在常驻会话上列举"不是同一份代码，只测 ls 覆盖不到。
        if (config.selfBrowse && !selfBrowseStarted) {
            selfBrowseStarted = true;
            browseNow(assignedId, config.selfBrowsePath, [this](const Outcome& o) {
                // 结果先落回成员再收尾：finish() 是按成员构造 Outcome 的。
                remoteEntries = o.remoteEntries;
                listStatus = o.listStatus;
                rootListing = o.rootListing;
                finish(o.ok, o.summary, o.status);
            });
            return;
        }

        // 取回：请求搭在控制连接上，回程的文件由数据连接收下。
        if (!config.pullFrom.empty()) {
            maybeStartPull();
            return;
        }

        // 自检发送：把自己的文件发给自己（§11.3.1）。一条命令就能验证
        // "中继 + 认证 + 双连接 + 传输 + 落盘"整条链路，不必找第二台机器。
        if (!config.selfSendPath.empty() && !selfSendStarted) {
            selfSendStarted = true;
            ensureDataLink([this](bool ok) {
                if (!ok) {
                    finish(false, "无法建立数据连接", Status::Fail(ErrorCode::kIoError, "data link failed"));
                    return;
                }
                negotiateDataId(assignedId, [this](bool ok2, std::string peerDataId) {
                    if (!ok2) {
                        // 自己是自己，协商失败说明链路有问题：报出来，别让
                        // 进程挂在"等文件"上直到硬超时。
                        finish(false, "自我协商失败（数据连接不可用）",
                               Status::Fail(ErrorCode::kTimeout, "self negotiate failed"));
                        return;
                    }
                    startSend(config.selfSendPath, std::string(), assignedId, peerDataId, [this](const Outcome& o) {
                        // 成功不做额外动作：接收侧收完会自己 finish。失败要
                        // 提前结束，否则进程挂在"等文件"上，看不出是自检发送
                        // 出了问题。
                        if (!o.ok && !finished) {
                            finish(false, "自检发送失败：" + o.summary, o.status);
                        }
                    });
                });
            });
        }
    }

    void onControlClosed(Status why)
    {
        if (finished || closingControl) {
            // closingControl：这是 startControlLink 里我们自己关掉旧连接的
            // 动作，不是断线。当成断线处理会让"重建连接"本身触发一次重连。
            return;
        }

        // 这一次尝试（退避后的重连）也失败了：清掉"正在连"，让下一次还能
        // 排进去。suspended 保持为真——整个重连周期还没结束。
        reconnectPending = false;
        awaitReconnectReady = false;

        // 声明标识被拒：这不是"网络断了"，措辞必须让用户知道该改什么。
        // 两种原因的处置完全不同——被占用是要么换名字、要么关掉占用的那台；
        // 不合法是名字本身不能用。
        if (why.code == ErrorCode::kIdTaken) {
            finish(false, "标识「" + config.requestedId + "」已被占用，该标识同时只能有一条连接", std::move(why), true);
            return;
        }
        if (why.code == ErrorCode::kIdInvalid) {
            finish(false, "标识「" + config.requestedId + "」不合法（不能为空/超长/含非法字符）", std::move(why), true);
            return;
        }

        // 漏填 --no-auth 时的症状是"连上立刻被断开"，与中继不可达完全不同，
        // 给一条可照做的提示，而不是让用户去猜协议细节。
        std::string msg = why.message;
        if (!config.serverAllowNoAuth && msg.find("non-auth frame") != std::string::npos) {
            msg += "（中继可能以 --allow-no-auth 启动，客户端请加 --no-auth 重试）";
        }

        // 载荷加密配置不一致。这两种情况的原文是协议层的英文说明（那是给
        // 开发者看的），对用户要换成"你该改什么"。
        //
        // 靠字符串匹配而不是错误码：两者都是 kAuthFailed（语义上确实都是
        // "这条连接不可信"），而这里需要的只是把动作说清楚。上一处
        // non-auth frame 的提示也是同一种做法，保持一致。
        if (msg.find("encrypted payload") != std::string::npos) {
            msg += "（对端启用了载荷加密：本端也要加 --encrypt，且口令必须相同）";
        } else if (msg.find("payload decryption failed") != std::string::npos) {
            msg += "（载荷解密失败：两端的 --encrypt 口令不一致，或数据在链路上被改动）";
        }

        // 连接没了，正在跑的传输不会有结论。报一次连接级失败——重试剩余
        // 工作没有意义（批次执行者凭 connectionLost 打住）。
        const bool userClosed = why.code == ErrorCode::kCancelled && !suspended;

        if (!userClosed && config.reconnect.enabled && why.code != ErrorCode::kAuthFailed) {
            // 网络问题：进重连。**不结束操作**——发送的作业会挂在这里，
            // 等链路回来之后按断点续传重发（见 resumeSends）。
            //
            // kAuthFailed 排除在外：口令错、载荷解密失败这类问题不会因为
            // 重试而变好，重连只会把一个明确的配置错误变成"重连中…"，
            // 然后无限重试下去。
            //
            // 会话级状态必须在这里清干净：缓存的"对方数据连接 id"是上一
            // 条链路上的事实，对方可能也重连过（id 变了）。一次往返换掉
            // 一整类"帧投进虚空、要干等应答超时"的故障。
            peerDataIds.clear();
            negotiations.clear();
            negotiateWhy.clear();
            dataState = DataState::kIdle;
            // 先排重连再拆数据连接：数据连接一关就会回调 scheduleRecovery，
            // 而那时 suspended 已经置位，它会被挡回去——不这么排，一次断线
            // 会记成两次失败。
            scheduleReconnect(msg);
            suspendDataLink();
            return;
        }

        finish(false, userClosed ? "已断开" : "与中继的连接已断开：" + msg, std::move(why), true);
    }

    // ---------------------------------------------------------------------
    // 断线重连
    // ---------------------------------------------------------------------

    // 挂起当前的数据连接。不能 reset：本函数可能正跑在**这条链路自己的**
    // 回调栈上（Session 的 onClosed → 这里），最后一个 shared_ptr 一放，
    // 对象就在自己的成员函数里被销毁了。close() 不析构，够用。
    void suspendDataLink()
    {
        if (data) {
            data->close();
        }
    }

    // 等下一次重试的时间。指数退避：中继重启时所有客户端会同时掉线，
    // 固定间隔会让它们在同一刻撞回来。
    std::chrono::milliseconds backoffFor(int attempt) const
    {
        auto delay = config.reconnect.delay;
        for (int i = 1; i < attempt && delay < config.reconnect.maxDelay; ++i) {
            delay *= 2;
        }
        return delay < config.reconnect.maxDelay ? delay : config.reconnect.maxDelay;
    }

    // 断线恢复的**唯一入口**。两条链路各自可能断，处置不同：
    //   - 只是数据连接断了（控制连接还活着）：立刻重建那一条，不消耗重试
    //     次数。控制连接陪着再握手一次纯属浪费，而 PBKDF2 两万次迭代在
    //     低端机上是上百毫秒。
    //   - 控制连接也没了：走带退避的重连。
    void scheduleRecovery()
    {
        if (finished || destroying) {
            return;
        }
        if (!config.reconnect.enabled) {
            return;
        }
        if (control != nullptr && control->ready()) {
            dataState = DataState::kIdle;
            std::weak_ptr<char> token = alive;
            asio::post(ctx, [this, token] {
                if (token.expired() || finished) {
                    return;
                }
                // 这一步是"只有数据连接断了"的分支，但排进队列之后控制连接
                // 完全可能也断了（两条 TCP 的死讯本来就差不了几毫秒）：那时
                // 重连已经排上，恢复的接力棒该交给 onLinkRestored。
                //
                // 不查这一下会开一个很难看的窗口：这里把 suspended 清成
                // false，随后到达的"请求失败"回调就会以为"链路是好的、
                // 这条请求真的失败了"，直接结束整个会话——症状是断线后
                // 偶尔整个会话没了，而不是重连。
                if (reconnectPending || control == nullptr || !control->ready()) {
                    return;
                }
                // 恢复的接力棒交出去了：从这里开始是新链路自己的事。
                // 不清它的话空闲看门狗会永久停摆（"一直以为在重连"）。
                suspended = false;
                resumeSends();
            });
            return;
        }
        scheduleReconnect("数据连接与中继断开");
    }

    void scheduleReconnect(const std::string& why)
    {
        if (finished || destroying) {
            return;
        }
        // 已经在重连流程里了（等退避 / 新连接正在握手）。
        if (reconnectPending) {
            return;
        }
        if (config.reconnect.maxAttempts > 0 && reconnectAttempts >= config.reconnect.maxAttempts) {
            giveUpReconnect(why);
            return;
        }

        suspended = true;
        reconnectPending = true;
        ++reconnectAttempts;
        const auto delay = backoffFor(reconnectAttempts);

        if (config.onReconnecting) {
            config.onReconnecting(reconnectAttempts, delay);
        }

        reconnectTimer.cancel();
        reconnectTimer.expires_after(delay);
        std::weak_ptr<char> token = alive;
        reconnectTimer.async_wait([this, token](const std::error_code& ec) {
            if (ec || token.expired() || finished) {
                return;
            }
            awaitReconnectReady = true;
            startControlLink(/*first=*/false);
        });
    }

    // 重连次数用尽：把挂着的结论一次发清楚，别让界面停在"重连中"。
    //
    // 先给每个被挂起的发送一个"连接级失败"，再走 finish——finish 会清空
    // sends 但不会回调它们的 done，那些等待者就永远收不到结论了。
    void giveUpReconnect(const std::string& why)
    {
        suspended = false;
        reconnectPending = false;
        awaitReconnectReady = false;

        // 排队等数据连接的那批先唤醒：它们的回调里通常握着某一路发送的
        // done（"数据连接不可用"），不唤醒就永远没有结论。
        auto waiters = std::move(dataWaiters);
        dataWaiters.clear();
        for (auto& w : waiters) {
            w(false);
        }

        auto jobs = std::move(sends);
        sends.clear();
        linkToSend.clear();
        for (auto& [id, job] : jobs) {
            if (!job.done) {
                continue;
            }
            Outcome o;
            o.ok = false;
            o.summary = "与中继的连接已断开，重连失败：" + why;
            o.status = Status::Fail(ErrorCode::kTimeout, "reconnect exhausted");
            o.connectionLost = true;
            job.done(o);
        }

        finish(false, "与中继的连接已断开（重连 " + std::to_string(reconnectAttempts) + " 次未成功）：" + why,
               Status::Fail(ErrorCode::kTimeout, "reconnect exhausted"), true);
    }

    // 重连成功、身份已定。恢复链路与被中断的发送。
    void onLinkRestored()
    {
        suspended = false;
        reconnectPending = false;
        reconnectAttempts = 0;
        reconnectTimer.cancel();
        // 连接看门狗是**每次尝试**重新上弦的（见 startControlLink），所以
        // 成功之后必须撤掉这一次的。不撤的话它 15 秒后会以"这次重连没成功"
        // 为由再排一次重连——一次正常的恢复变成了一次假断线。
        connectTimer.cancel();

        // 上一条链路上的缓存全部作废（见 onControlClosed 的注释）。
        peerDataIds.clear();
        negotiations.clear();
        negotiateWhy.clear();
        claimWaitStarted = false;
        dataState = DataState::kIdle;

        if (config.onReconnected) {
            config.onReconnected();
        }

        // 先刷在线列表：对端可能在这段时间里换了 id，界面上那张表已经过期。
        if (action == Action::kReceive && config.askListOnStart) {
            requestPeerList();
        }

        resumeSends();
    }

    // 把被打断的发送重新挂上。接收侧只需要把 receiver 挂回去——文件在
    // 对方手上，得等它重新发起（本端能做的到此为止，别假装能"续收"）。
    void resumeSends()
    {
        if (finished) {
            return;
        }
        if (action == Action::kReceive || config.keepReceiving) {
            ensureDataLink([](bool) {});
        }

        // 先快照：resumeSend 可能同步失败并回调 done，从而 erase 掉某一项，
        // 直接遍历 map 会踩失效的迭代器。
        std::vector<std::uint64_t> ids;
        for (const auto& [id, job] : sends) {
            if (job.linkJobId == 0) {
                ids.push_back(id);
            }
        }
        for (const auto id : ids) {
            resumeSend(id);
        }
    }

    void resumeSend(std::uint64_t id)
    {
        auto it = sends.find(id);
        if (it == sends.end() || it->second.linkJobId != 0) {
            return;
        }
        ++it->second.attempts;

        ensureDataLink([this, id](bool ok) {
            auto it2 = sends.find(id);
            if (it2 == sends.end()) {
                return;
            }
            if (!ok) {
                concludeSend(id, "数据连接不可用（重连后仍无法建立）", Status::Fail(ErrorCode::kIoError, "data link failed"));
                return;
            }
            auto& job = it2->second;
            negotiateDataId(
                job.peerId,
                [this, id](bool ok2, std::string peerDataId) {
                    auto it3 = sends.find(id);
                    if (it3 == sends.end()) {
                        return;
                    }
                    if (!ok2) {
                        concludeSend(id, "对端不可达（重连后第 " + std::to_string(it3->second.attempts) + " 次续传失败）",
                                     Status::Fail(ErrorCode::kTimeout, "data channel negotiation failed"));
                        return;
                    }
                    it3->second.peerDataId = std::move(peerDataId);
                    attachSend(id);
                },
                kNegotiateMaxAttemptsAfterReconnect);
        });
    }

    // 给一路发送一个失败的结论并摘掉它。
    void concludeSend(std::uint64_t id, std::string summary, Status st)
    {
        auto it = sends.find(id);
        if (it == sends.end()) {
            return;
        }
        auto done = std::move(it->second.done);
        sends.erase(it);
        if (done) {
            Outcome o;
            o.ok = false;
            o.summary = std::move(summary);
            o.status = std::move(st);
            done(o);
        }
    }

    // 把一路已经登记好的发送真正挂到数据连接上。首次发送与重连后续发
    // 共用这里，两处各写一遍的话，"续发时漏了 linkToSend"这种错只会
    // 在断线之后才暴露。
    bool attachSend(std::uint64_t id)
    {
        auto it = sends.find(id);
        if (it == sends.end()) {
            return false;
        }
        auto& job = it->second;
        if (finished || data == nullptr || !data->ready() || job.peerDataId.empty()) {
            concludeSend(id, "数据连接不可用", Status::Fail(ErrorCode::kIoError, "data link not ready"));
            return false;
        }

        const auto linkId = data->sendFile(job.source, job.remoteName, job.peerDataId);
        if (linkId == 0) {
            concludeSend(id, "发送失败：源文件打不开，或同一文件已在发送中",
                         Status::Fail(ErrorCode::kIoError, "sendFile rejected"));
            return false;
        }
        job.linkJobId = linkId;
        linkToSend[linkId] = id;
        // 速率窗口从这一刻重新开始：重连续传时窗口不能跨过断线那段沉默，
        // 否则恢复后的第一秒显示的是"断线期间的平均"（接近 0）。
        job.meter.clear();
        return true;
    }

    // 数据通道协商失败时的措辞。
    //
    // 单独一个函数是因为它有多处调用，而且原因必须说清：全都写成"对端的
    // 数据连接不可用"，用户会去查对面——可问题可能在本机（自己的数据连接
    // 刚断），也可能只是对方还没握手完，甚至只是标识写错了。三种情况的
    // 处置完全不同。
    std::string negotiationFailed(const std::string& peerId) const
    {
        NegotiateWhy why = NegotiateWhy::kNoAnswer;
        if (const auto it = negotiateWhy.find(peerId); it != negotiateWhy.end()) {
            why = it->second;
        }

        const std::string who = peerId.empty() ? std::string("对端") : "对端「" + peerId + "」";
        std::string msg;
        switch (why) {
        case NegotiateWhy::kSelfNotReady:
            msg = "本机数据连接没准备好（可能刚断线或正在重连），稍后重试";
            break;
        case NegotiateWhy::kPeerNotReady:
            msg = who + "的数据连接还没建起来（对方刚连上或正在重连）";
            break;
        case NegotiateWhy::kProtocol:
            msg = who + "对数据连接协商的应答解不开（两端版本可能不一致）";
            break;
        case NegotiateWhy::kNoAnswer:
        case NegotiateWhy::kNone:
        default:
            msg = who + "没有回应（可能已离线，或标识不对）";
            break;
        }
        // 这一句只在"本端开了载荷加密"时才有意义：口令不一致的表现就是
        // "对端对我的请求毫无反应"（它解不开，只能把连接断掉），本端看到的
        // 却是一句笼统的"没回应"。不提的话，用户会去查网络、查版本，就是
        // 不会想到口令。
        if (cipher != nullptr) {
            msg += "；若两端都启用了载荷加密，请确认口令一致";
        }
        return msg;
    }

    // 控制类请求失败的统一出口。
    //
    // 断线时 ControlLink 先让所有挂起的请求失败（failAll），**然后**才回调
    // onClosed。也就是说这个失败回调跑的时候，"这次断开值不值得重连"还没
    // 定论。直接 finish 会让重连机制永远没机会启动——症状是"断一次线，
    // 整个会话没了"，而重连代码看起来毫无问题。
    //
    // 所以把结论往后推一拍：那时 onClosed 已经跑过，suspended / finished
    // 都有定论。真要重连就丢掉这条结论（这次请求随连接一起作废），否则
    // 照原样结束。
    void failRequest(std::string summary, Status st)
    {
        if (!config.reconnect.enabled) {
            finish(false, std::move(summary), std::move(st), true);
            return;
        }
        std::weak_ptr<char> token = alive;
        asio::post(ctx, [this, token, summary = std::move(summary), st = std::move(st)]() mutable {
            if (token.expired() || finished) {
                return;
            }
            // 还在重连周期里（或者连链路都没回来）：这条请求是那次断线的
            // 副产品，交给重连接管，别让它替用户做"会话结束"的决定。
            if (suspended || reconnectPending || control == nullptr || !control->ready()) {
                return;
            }
            finish(false, std::move(summary), std::move(st), true);
        });
    }

    // ---------------------------------------------------------------------
    // 数据连接
    // ---------------------------------------------------------------------

    // 建立（或确认已建立）数据连接。cb 在就绪/失败时调用恰好一次。
    void ensureDataLink(std::function<void(bool)> cb)
    {
        if (finished || control == nullptr) {
            cb(false);
            return;
        }
        if (dataState == DataState::kReady && data && data->ready()) {
            cb(true);
            return;
        }
        if (dataState == DataState::kFailed) {
            // 失败过的连接不自动重试：上一次多半是认证失败或端口不可达，
            // 悄悄重试只会把真实的错误藏起来。
            cb(false);
            return;
        }

        // 状态说"就绪"，链路自己说没有：`dataState` 与实物分离了。
        //
        // 这中间有一个真实的窗口：旧链路要死的时候，它的 `onClosed` 排在
        // 队列里还没跑，`ready_` 却已经是 false。此时下面的 return 会把
        // 调用方**永久挂起**（它以为连接正建着呢，其实没人会来叫醒它），
        // 症状是"点下载再也没反应"，而且日志里一个字都没有。
        //
        // 按实物为准退回 kIdle 重建。重建是幂等的，代价远小于永久挂起。
        if (dataState == DataState::kReady) {
            // 要不要重建，取决于这次会话有没有"自己把链路捡回来"的意思：
            // 常驻接收或开了重连才重建，否则如实报失败——一次性操作
            // （CLI 的 send/ls/op）重连只会让进程多活一会儿。
            if (!config.reconnect.enabled && !config.keepReceiving) {
                dataState = DataState::kFailed;
                cb(false);
                return;
            }
            dataState = DataState::kIdle;
        }

        dataWaiters.push_back(std::move(cb));
        if (dataState == DataState::kConnecting) {
            return;
        }
        // 身份还没定下来：数据连接的 id 是 `<控制连接 id>~d`，此刻建出来的
        // 会是 `~d` 这种垃圾名字（或者干脆退化成不声明）。等 onControlReady
        // 拿到最终 id 后再启动——它会再调一次 ensureDataLink。
        if (assignedId.empty()) {
            return;
        }
        startDataLink();
    }

    void startDataLink()
    {
        const std::uint64_t gen = ++dataGen;
        dataState = DataState::kConnecting;
        requestedDataId = dataIdFor(assignedId);
        dataId = requestedDataId;
        claimWaitStarted = false;

        TransferLink::Config dc;
        dc.host = config.host;
        dc.port = config.port;
        dc.password = config.password;
        dc.noAuth = config.serverAllowNoAuth;
        dc.payloadCipher = cipher;
        dc.compress = config.compress;
        dc.requestedId = dataId;
        dc.receiveDir = targetPath;
        dc.chunkSize = config.chunkSize;
        dc.overwriteExisting = config.overwriteExisting;
        dc.verifyDigest = config.verifyDigest;
        dc.idleTimeout = std::chrono::duration_cast<std::chrono::milliseconds>(config.idleTimeout);
        // 与 idleTimeout 解耦：它只管"请求帧发出后等 kAnswerSend"这一段。
        // 目标不在线时中继静默丢帧，用 60 秒的 idleTimeout 意味着"发错 id
        // 要干等一分钟"，而 AnswerSend 在对端在线时是毫秒级。
        dc.answerTimeout =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::min(config.idleTimeout, std::chrono::seconds(10)));
        // 只发不收的客户端不挂 receiver：否则任何知道本机数据连接 id 的
        // 对端都能往接收目录写文件，而纯发送方没理由接受这件事。
        dc.acceptIncoming = (action == Action::kReceive);

        TransferLink::Handler h;
        std::weak_ptr<char> token = alive;

        h.onReady = [this, token, gen](std::string id) {
            if (token.expired() || gen != dataGen) {
                return;   // 旧链路的回调：它已经不代表"现在这条"了
            }
            // **空 id 不算就绪**。Session 的第一次认证通知发生在"知道自己
            // 叫什么之前"，此时 id 为空，而 dataId 还停在 startDataLink 预设
            // 的猜测值（`<控制连接 id>~d`）——直接判就绪会让协商抢在 claim
            // 之前跑，把临时号发给对端。
            if (id.empty()) {
                return;
            }
            dataId = id;
            if (dataState == DataState::kReady) {
                return;
            }

            // **声明了名字时要等那个名字**。服务端在认证完成时先给一个临时
            // 号（client-N），claim 生效后才改名；而这两次通知之间，协商
            // 完全可能已经跑完了——那时告诉对端的是 client-N，等 claim 一
            // 改名，对端缓存的 id 立刻失效，它下一次发送就发进虚空（中继
            // 找不到目标，静默丢帧，发送方等满 answerTimeout）。
            //
            // 所以这里不把"拿到临时号"当作就绪：在真名到手之前，协商请求
            // 会被回 kNotReady，发起方 200ms 后重试——那条路径本来就有。
            if (!requestedDataId.empty() && dataId != requestedDataId) {
                if (!claimWaitStarted) {
                    claimWaitStarted = true;
                    claimWait.expires_after(std::chrono::seconds(3));
                    claimWait.async_wait([this, token](const std::error_code& ec) {
                        if (ec || token.expired() || dataState == DataState::kReady) {
                            return;
                        }
                        // claim 没成功（名字被占用）：用临时号也能工作。
                        // 3 秒是"一个人等得起、又不会掩盖问题"的折中。
                        markDataReady();
                    });
                }
                return;
            }
            claimWait.cancel();
            markDataReady();
        };
        h.onClosed = [this, token, gen](Status why) {
            if (token.expired() || gen != dataGen) {
                return;
            }
            // 数据连接断了不影响控制连接：列举、浏览、改名都还能用。
            // 只有正在跑的传输会失败（TransferLink 自己会逐个报出来）。
            claimWait.cancel();

            // 开着重连时，排队等数据连接的调用方**不能就地失败**：它们等的
            // 是同一条链路的重建，而下面马上就会去重建。留着等 markDataReady
            // 一起唤醒，否则一次断线会把正在排队的发送全判成"数据连接不可用"
            // ——重连机制反而制造失败。
            if (config.reconnect.enabled && !finished) {
                dataState = DataState::kIdle;
                // 控制连接还活着时它只重建这一条，顺手把被打断的发送续上。
                scheduleRecovery();
                return;
            }

            auto waiters = std::move(dataWaiters);
            dataWaiters.clear();
            for (auto& w : waiters) {
                w(false);
            }

            // 常驻会话（GUI 的接收端）必须自己把数据连接捡回来：没有它，
            // 之后的每一次发送都会失败，而用户看到的只是"发不出去"，
            // 没有任何线索指向"数据连接已经没了"。
            //
            // 一次性操作（CLI 的 send/ls/op）不重建：那条连接用完就退，
            // 重建只会让进程多活一会儿。
            if (config.keepReceiving && !finished) {
                dataState = DataState::kIdle;
                asio::post(ctx, [this, token] {
                    if (token.expired() || finished || dataState != DataState::kIdle) {
                        return;
                    }
                    startDataLink();
                });
                return;
            }
            dataState = DataState::kFailed;
            (void)why;
        };
        h.onProgress = [this, token](const TransferLink::JobInfo& job) {
            if (token.expired()) {
                return;
            }
            reportProgress(job);
        };
        h.onFinished = [this, token](const TransferLink::JobInfo& job, const transfer::TransferResult& r) {
            if (token.expired()) {
                return;
            }
            onJobFinished(job, r);
        };

        data = TransferLink::connect(ctx, std::move(dc), store, std::move(h));
    }

    // 数据连接可以用了：把排队的调用方全部唤醒。
    void markDataReady()
    {
        if (dataState == DataState::kReady) {
            return;
        }
        dataState = DataState::kReady;
        auto waiters = std::move(dataWaiters);
        dataWaiters.clear();
        for (auto& w : waiters) {
            w(true);
        }
    }

    // 换对端的数据连接 id。一次往返，结果缓存。
    //
    // maxAttempts 只对"对端回 kNotReady"生效（它还在握手）。默认 40 × 200ms
    // = 8 秒，覆盖 PBKDF2 在慢机器上的时间；重连之后的续发要用更长的预算，
    // 因为对端自己也在重连——它得先连上中继、再把自己的数据连接拿起来，
    // 才轮得到应答我们。8 秒在这个场景里偏紧，症状是"对端其实回来了，
    // 但发送方已经放弃了"。
    void negotiateDataId(std::string peerId, std::function<void(bool, std::string)> cb, int maxAttempts = kNegotiateMaxAttempts)
    {
        if (peerId.empty()) {
            cb(false, {});
            return;
        }
        if (const auto it = peerDataIds.find(peerId); it != peerDataIds.end()) {
            cb(true, it->second);
            return;
        }

        auto& n = negotiations[peerId];
        n.waiters.push_back(std::move(cb));
        if (n.inFlight) {
            return;
        }
        n.inFlight = true;
        askDataChannel(peerId, 1, maxAttempts);
    }

    void askDataChannel(const std::string& peerId, int attempt, int maxAttempts)
    {
        // 本机链路是不是真的能用，不能只看 `dataState`：它是个状态变量，
        // 而 `ready()` 是链路自己的答案。两者不一致时（旧链路正在死），
        // 照样发问只会白等 10 秒，最后把责任推给对端。
        if (finished || control == nullptr || dataState != DataState::kReady || !data || !data->ready()) {
            finishNegotiation(peerId, false, {}, NegotiateWhy::kSelfNotReady);
            return;
        }

        std::weak_ptr<char> token = alive;
        auto body = core::session::encodeAskDataChannel(dataId);
        const bool asked =
            control->ask(FrameType::kAskDataChannel, peerId, std::move(body),
                         [this, token, peerId, attempt, maxAttempts](const ControlLink::Answer& a) {
                             if (token.expired()) {
                                 return;
                             }
                             if (!a.ok) {
                                 // 请求本身没有应答：对端离线、标识不对，或者控制连接
                                 // 自己也断了。这是"对方一个字都没说"，不是"对方拒绝"。
                                 finishNegotiation(peerId, false, {}, NegotiateWhy::kNoAnswer);
                                 return;
                             }
                             core::session::DataChannelStatus status = core::session::DataChannelStatus::kRejected;
                             std::string peerDataId;
                             std::string err;
                             if (!core::session::decodeAnswerDataChannel(a.body, status, peerDataId, err)) {
                                 finishNegotiation(peerId, false, {}, NegotiateWhy::kProtocol);
                                 return;
                             }
                             if (status == core::session::DataChannelStatus::kOk && !peerDataId.empty()) {
                                 peerDataIds[peerId] = peerDataId;
                                 finishNegotiation(peerId, true, peerDataId, NegotiateWhy::kNone);
                                 return;
                             }
                             if (status == core::session::DataChannelStatus::kNotReady && attempt < maxAttempts) {
                                 // 对端的数据连接还在握手。等一会儿再问——这不是
                                 // 错误，协议里明写了它是"暂时建不起来"。
                                 auto timer = std::make_shared<asio::steady_timer>(ctx);
                                 timer->expires_after(kNegotiateRetryDelay);
                                 timer->async_wait([this, token, peerId, attempt, maxAttempts, timer](const std::error_code& ec) {
                                     if (ec || token.expired()) {
                                         return;
                                     }
                                     askDataChannel(peerId, attempt + 1, maxAttempts);
                                 });
                                 return;
                             }
                             finishNegotiation(peerId, false, {}, NegotiateWhy::kPeerNotReady);
                         });
        if (!asked) {
            finishNegotiation(peerId, false, {}, NegotiateWhy::kSelfNotReady);
        }
    }

    void finishNegotiation(const std::string& peerId, bool ok, std::string peerDataId, NegotiateWhy why)
    {
        const auto it = negotiations.find(peerId);
        if (it == negotiations.end()) {
            return;
        }
        if (!ok) {
            negotiateWhy[peerId] = why;
        } else {
            negotiateWhy.erase(peerId);
        }
        auto waiters = std::move(it->second.waiters);
        negotiations.erase(it);
        for (auto& w : waiters) {
            w(ok, peerDataId);
        }
    }

    // ---------------------------------------------------------------------
    // 接收侧：对端发来的请求
    // ---------------------------------------------------------------------

    // 返回 true = 认了这条请求，answer 里装的是应答（`to` 与 `index` 由
    // ControlLink 填）。返回 false = 不认识，对方会等满它自己的超时。
    // 返回 kAnswered = answer 里装的是应答（`to` 与 `index` 由 ControlLink
    // 填）；kDeferred = 慢活，已经交给工作线程，完成后用 reply 应答；
    // kUnknown = 不认识，对方会等满它自己的超时。
    ControlLink::Disposition serveRequest(const Frame& req, Frame& answer, ControlLink::Reply reply)
    {
        switch (req.type) {
        case FrameType::kAskFileList:
            serveFileList(req, answer);
            return ControlLink::Disposition::kAnswered;

        case FrameType::kAskPathMeta:
            servePathMeta(req, answer);
            return ControlLink::Disposition::kAnswered;

        case FrameType::kAskDataChannel:
            serveDataChannel(req, answer);
            return ControlLink::Disposition::kAnswered;

        case FrameType::kAskFilePull:
            return servePullRequest(req, answer, reply, false);

        case FrameType::kAskArchivePull:
            return servePullRequest(req, answer, reply, true);

        case FrameType::kAskSha256:
        case FrameType::kAskRename:
        case FrameType::kAskCreateDir:
        case FrameType::kAskDelete:
        case FrameType::kAskUnarchive:
            return serveFileOp(req, answer, reply);

        default:
            return ControlLink::Disposition::kUnknown;
        }
    }

    // 对端登记它的数据连接，同时得知我们的。
    //
    // 这一步不只是"告诉对方一个名字"：请求里带着对方的数据连接 id，我们
    // 存下来——之后对方来要文件（§11.9）时，我们得知道往哪儿发。
    void serveDataChannel(const Frame& req, Frame& answer)
    {
        std::string peerDataId;
        std::string err;
        if (core::session::decodeAskDataChannel(req.body, peerDataId, err) && !peerDataId.empty()) {
            peerDataIds[req.from] = peerDataId;
        }

        answer.type = FrameType::kAnswerDataChannel;
        const bool ready = (dataState == DataState::kReady && data && data->ready());
        core::session::DataChannelStatus status =
            ready ? core::session::DataChannelStatus::kOk : core::session::DataChannelStatus::kNotReady;
        (void)core::session::encodeAnswerDataChannel(status, ready ? dataId : std::string(), answer.body);
    }

    // 对端来问目录：按**绝对路径**列一层。
    //
    // 没有共享根（DESIGN.md §3.8）：本工具是单用户自用，v1 就是全路径访问，
    // 多一层"相对根"只会让"看 D:\照片"变成先配置再浏览两步。代价是任何能
    // 连上中继、知道本机 id 的人都能列举本机路径——这一点写在
    // PROTOCOL.md §11.8.1，不要在别处偷偷把它当安全边界。
    void serveFileList(const Frame& req, Frame& answer)
    {
        answer.type = FrameType::kAnswerFileList;

        std::vector<core::session::RemoteEntry> out;
        auto status = core::session::FileListStatus::kOk;
        bool isRootList = false;

        std::string path;
        std::string err;
        if (!core::session::decodeAskFileList(req.body, path, err)) {
            status = core::session::FileListStatus::kRejected;
        } else if (path.empty()) {
            // 空路径 = 要根列表：盘符 + 家目录。没有这一层，请求方在绝对
            // 路径模型下就没有起点，只能靠猜盘符。
            isRootList = true;
            const auto roots = store.roots();
            if (roots.empty()) {
                status = core::session::FileListStatus::kNotFound;
            } else {
                out.reserve(roots.size());
                for (const auto& r : roots) {
                    core::session::RemoteEntry e;
                    e.name = r;
                    e.isDir = true;
                    const auto st = store.stat(r);
                    if (st.exists) {
                        e.mtime = st.mtime;
                    }
                    out.push_back(std::move(e));
                }
            }
        } else {
            path = core::session::normalizePathText(path);
            const auto st = store.stat(path);
            if (!st.exists || !st.isDir) {
                status = core::session::FileListStatus::kNotFound;
            } else {
                std::vector<filestore::DirEntry> raw;
                if (!store.list(path, false, raw).ok()) {
                    status = core::session::FileListStatus::kNotFound;
                } else {
                    // 目录在前、同类型按名字排：列表是给人看的，顺序稳定
                    // 比"文件系统返回什么算什么"重要（也方便测试断言）。
                    std::sort(raw.begin(), raw.end(), [](const filestore::DirEntry& a, const filestore::DirEntry& b) {
                        if (a.isDir != b.isDir) {
                            return a.isDir;
                        }
                        return a.name < b.name;
                    });
                    if (raw.size() > core::session::kMaxListEntries) {
                        raw.resize(core::session::kMaxListEntries);
                        status = core::session::FileListStatus::kTruncated;
                    }
                    out.reserve(raw.size());
                    for (const auto& e : raw) {
                        core::session::RemoteEntry r;
                        r.name = e.name;
                        r.isDir = e.isDir;
                        r.size = e.size;
                        r.mtime = e.mtime;
                        out.push_back(std::move(r));
                    }
                }
            }
        }

        if (!core::session::encodeAnswerFileList(status, isRootList, out, answer.body).ok()) {
            answer.body.clear();
        }
    }

    // 对端来问"这几个绝对路径在不在、多大、什么时候改的、指纹是多少"。
    //
    // 一次 stat + 一次 quickFingerprint（只读前 64KB）逐条处理。指纹是给
    // 发送方的覆盖提示用的：拿本地文件的指纹一比就知道"内容是否一致"，
    // 不必再单独发一轮采样请求（v1 的 AskFileSamplesBatch 由此省掉）。
    void servePathMeta(const Frame& req, Frame& answer)
    {
        answer.type = FrameType::kAnswerPathMeta;

        std::vector<std::string> paths;
        std::string err;
        std::vector<core::session::RemoteMeta> metas;
        if (!core::session::decodeAskPathMeta(req.body, paths, err)) {
            // 请求结构坏了：回 0 条而不是不回。不发应答会让对端等到超时，
            // 那看起来像网络问题。
            (void)core::session::encodeAnswerPathMeta(metas, answer.body);
            return;
        }

        metas.reserve(paths.size());
        for (const auto& raw : paths) {
            // 绝对路径原样规范化；相对路径按**接收目录**还原，与发送落点
            // 同一条规则（DESIGN §3.8）。不这么做，"落到我的接收目录"这种
            // 最常见的发送，检查会去 stat 对方的进程工作目录，结论恒为
            // "不存在"——检查等于白做，用户以为对方没有那份文件。
            const auto p = fs.absoluteForPeer(raw);
            core::session::RemoteMeta m;
            const auto st = store.stat(p);
            if (st.exists) {
                m.exists = true;
                m.isDir = st.isDir;
                m.size = st.size;
                m.mtime = st.mtime;
                if (!st.isDir) {
                    // 指纹为空只表示"算不出来"（读失败/没权限），调用方
                    // 按"无法粗判"处理，不能让整批失败。
                    m.fingerprint = store.quickFingerprint(p);
                }
            }
            metas.push_back(std::move(m));
        }

        (void)core::session::encodeAnswerPathMeta(metas, answer.body);
    }

    // 对端来要文件 / 要目录（B 侧）：校验 → 回状态 → 在数据连接上推。
    //
    // 应答与文件的先后顺序在这里很要紧：
    //   - 取**文件**：先回"接受"，再推。反过来的话请求方会先收到一个陌生的
    //     传输请求，它甚至不知道该不该收。
    //   - 取**目录**：先打包，**打包成功之后**才回"接受"（§11.10.2）。打包
    //     会失败（磁盘满、权限、文件在压缩中被删）。先回 0 再失败，请求方
    //     只能看到"对方答应了但没来东西"，直到空闲超时——所有失败里最难查的
    //     一种。
    ControlLink::Disposition servePullRequest(const Frame& req, Frame& answer, ControlLink::Reply reply, bool archive)
    {
        using core::session::FilePullStatus;

        answer.type = FrameType::kAnswerFilePull;

        std::string path;
        std::string err;
        if (!core::session::decodeAskFileList(req.body, path, err) || path.empty()) {
            answer.body = core::session::encodeAnswerFilePull(FilePullStatus::kRejected);
            return ControlLink::Disposition::kAnswered;
        }

        path = core::session::normalizePathText(path);
        const auto st = store.stat(path);

        // 需要对方的数据连接 id 才能发。拿不到就明确拒绝——回"接受"然后
        // 静默发不出去，请求方会一直等到空闲超时。
        const auto it = peerDataIds.find(req.from);
        const bool canSend = it != peerDataIds.end() && !it->second.empty() && dataState == DataState::kReady;

        if (!archive) {
            // 单个文件：判定全是内存动作，同步回。
            if (!st.exists || st.isDir) {
                answer.body = core::session::encodeAnswerFilePull(FilePullStatus::kNotFound);
                return ControlLink::Disposition::kAnswered;
            }
            if (!canSend) {
                answer.body = core::session::encodeAnswerFilePull(FilePullStatus::kRejected);
                return ControlLink::Disposition::kAnswered;
            }
            answer.body = core::session::encodeAnswerFilePull(FilePullStatus::kAccepted);

            // ControlLink 在本函数返回后**同步**把应答放进写队列，所以这里排的
            // 任务一定排在应答之后——下面的顺序依赖这一点。
            const std::string peerDataId = it->second;
            const std::string peerId = req.from;   // 重连后重新协商要用
            const std::string sendName = fileNameOf(path);
            std::weak_ptr<char> token = alive;
            asio::post(ctx, [this, token, path, sendName, peerId, peerDataId] {
                if (token.expired() || finished) {
                    return;
                }
                startSend(path, sendName, peerId, peerDataId, {});
            });
            return ControlLink::Disposition::kAnswered;
        }

        // 目录：要打包成 tar.xz 再发。这一步是 O(大小) 的，必须离开 io 线程
        // （见 runHeavy 的说明）。
        if (!st.exists || !st.isDir) {
            answer.body = core::session::encodeAnswerFilePull(FilePullStatus::kNotFound);
            return ControlLink::Disposition::kAnswered;
        }
        if (!canSend) {
            answer.body = core::session::encodeAnswerFilePull(FilePullStatus::kRejected);
            return ControlLink::Disposition::kAnswered;
        }

        // 包名用目录最后一段，让对方一眼知道落到本地的是什么（§11.10.3）。
        // 绝对路径上分隔符可能是 `/` 也可能是 `\`，两个都要认——否则 C:\foo
        // 会被当成整串名字，包名变成 `C:\foo.tar.xz`（非法文件名）。
        const auto slash = path.find_last_of("/\\");
        const std::string dirName = (slash == std::string::npos) ? path : path.substr(slash + 1);
        const std::string sendName = dirName + ".tar.xz";
        const std::string peerDataId = it->second;
        const std::string peerId = req.from;
        std::weak_ptr<char> token = alive;

        const bool queued = runHeavy(
            // 工作线程：只碰 store（无状态）和 path 的副本。
            [this, path] {
                std::string packErr;
                return fs.packDirectory(path, packErr);
            },
            // io 线程：先回应答，再启传输。
            [this, token, reply, sendName, peerId, peerDataId](std::string packPath) mutable {
                Frame ans;
                ans.type = FrameType::kAnswerFilePull;
                if (packPath.empty()) {
                    // 打包失败（目录太大 / 磁盘满 / 文件在压缩中被删）。回
                    // 拒绝比回"接受"然后什么都不来强得多：后者请求方只能
                    // 等到空闲超时，是最难查的一种失败。
                    ans.body = core::session::encodeAnswerFilePull(FilePullStatus::kRejected);
                    reply.send(std::move(ans));
                    return;
                }

                ans.body = core::session::encodeAnswerFilePull(FilePullStatus::kAccepted);
                reply.send(std::move(ans));

                // 应答必须先到对端，否则它在自己的 TransferPeer 建起来之前
                // 收到数据帧会全部丢掉（那些帧看起来是"没有会话的传输"）。
                // reply.send 与本任务都投到同一个 io_context，FIFO 保证顺序。
                asio::post(ctx, [this, token, packPath, sendName, peerId, peerDataId] {
                    if (token.expired() || finished) {
                        std::error_code ec;
                        std::filesystem::remove(packPath, ec);
                        return;
                    }
                    startSend(packPath, sendName, peerId, peerDataId, [packPath](const Outcome&) {
                        // 传完（成功、失败、取消）都删：留着的临时包只会越积
                        // 越多，而它已经没用了。
                        std::error_code ec;
                        std::filesystem::remove(packPath, ec);
                    });
                });
            });

        if (!queued) {
            // 本地线程池队列满。没有上游可以暂停（这是对端的请求），只能
            // 明确拒绝，让它换个时间再要。
            answer.body = core::session::encodeAnswerFilePull(FilePullStatus::kRejected);
            return ControlLink::Disposition::kAnswered;
        }
        return ControlLink::Disposition::kDeferred;
    }

    // ---------------------------------------------------------------------
    // 远端文件操作（PROTOCOL.md §11.12）
    // ---------------------------------------------------------------------

    ControlLink::Disposition serveFileOp(const Frame& req, Frame& answer, ControlLink::Reply reply)
    {
        switch (req.type) {
        case FrameType::kAskSha256:
            // 整文件读一遍：慢，交工作线程。
            return serveSha256(req, answer, std::move(reply));
        case FrameType::kAskRename:
            serveRename(req, answer);
            return ControlLink::Disposition::kAnswered;
        case FrameType::kAskCreateDir:
            serveCreateDir(req, answer);
            return ControlLink::Disposition::kAnswered;
        case FrameType::kAskDelete:
            // 递归删一棵树：可能几万个文件，慢，交工作线程。
            return serveDelete(req, answer, std::move(reply));
        case FrameType::kAskUnarchive:
            // 解压：O(包大小)，交工作线程。
            return serveUnarchive(req, answer, std::move(reply));
        default:
            return ControlLink::Disposition::kUnknown;
        }
    }

    ControlLink::Disposition serveSha256(const Frame& req, Frame& answer, ControlLink::Reply reply)
    {
        using core::session::FileOpStatus;
        std::string path;
        std::string err;

        answer.type = FrameType::kAnswerSha256;

        auto answerNow = [&answer](FileOpStatus status, std::vector<char> digest) {
            answer.body.clear();
            (void)core::session::encodeAnswerSha256(status, digest, answer.body);
            return ControlLink::Disposition::kAnswered;
        };

        if (!core::session::decodeAskPath(req.body, path, err)) {
            return answerNow(FileOpStatus::kRejected, {});
        }

        path = fs.absoluteForPeer(std::move(path));
        const auto st = store.stat(path);
        if (!st.exists) {
            return answerNow(FileOpStatus::kNotFound, {});
        }
        if (st.isDir) {
            // 目录没有"内容的 SHA-256"。回 kRejected 而不是算一个空摘要
            // ——后者会让界面显示一串看起来正常的哈希。
            return answerNow(FileOpStatus::kRejected, {});
        }

        // 整文件读一遍算哈希，10GB 的文件在 io 线程上要十几秒，足够把心跳
        // 拖死（中继 20s + 10s 就判失联）。
        const bool queued = runHeavy(
            [this, path] {
                std::string readErr;
                return fs.sha256Of(path, readErr);
            },
            [reply](std::vector<char> digest) {
                Frame a;
                a.type = FrameType::kAnswerSha256;
                const auto status = digest.empty() ? core::session::FileOpStatus::kDenied : core::session::FileOpStatus::kOk;
                (void)core::session::encodeAnswerSha256(status, digest, a.body);
                reply.send(std::move(a));
            });

        return queued ? ControlLink::Disposition::kDeferred : answerNow(FileOpStatus::kDenied, {});
    }

    void serveRename(const Frame& req, Frame& answer)
    {
        using core::session::FileOpStatus;
        FileOpStatus status = FileOpStatus::kOk;
        std::string from;
        std::string to;
        std::string err;

        if (!core::session::decodeAskRename(req.body, from, to, err)) {
            status = FileOpStatus::kRejected;
        } else {
            from = fs.absoluteForPeer(std::move(from));
            to = fs.absoluteForPeer(std::move(to));
            const auto src = store.stat(from);
            if (!src.exists) {
                status = FileOpStatus::kNotFound;
            } else if (store.stat(to).exists) {
                // 不覆盖：改名撞上已有文件时覆盖等于"悄悄删掉别人的东西"，
                // 而且不可恢复。让用户自己先改名或先删。
                status = FileOpStatus::kExists;
            } else if (!store.atomicReplace(from, to).ok()) {
                status = FileOpStatus::kFailed;
            }
        }

        answer.type = FrameType::kAnswerRename;
        answer.body.clear();
        (void)core::session::encodeAnswerFileOp(status, answer.body);
    }

    void serveCreateDir(const Frame& req, Frame& answer)
    {
        using core::session::FileOpStatus;
        FileOpStatus status = FileOpStatus::kOk;
        std::string path;
        std::string err;

        if (!core::session::decodeAskPath(req.body, path, err)) {
            status = FileOpStatus::kRejected;
        } else {
            path = fs.absoluteForPeer(std::move(path));
            const auto st = store.stat(path);
            if (st.exists) {
                // 已经存在（目录或同名文件）：报 kExists 而不是"mkdirs 成功"。
                // 两种情形给的下一步动作相同（换个名字），所以统一一个状态。
                status = FileOpStatus::kExists;
            } else if (!store.mkdirs(path).ok()) {
                status = FileOpStatus::kFailed;
            }
        }

        answer.type = FrameType::kAnswerCreateDir;
        answer.body.clear();
        (void)core::session::encodeAnswerFileOp(status, answer.body);
    }

    ControlLink::Disposition serveDelete(const Frame& req, Frame& answer, ControlLink::Reply reply)
    {
        using core::session::FileOpStatus;
        std::vector<std::string> paths;
        std::string err;

        answer.type = FrameType::kAnswerDelete;

        auto answerNow = [&answer](FileOpStatus status, std::vector<std::string> failed) {
            answer.body.clear();
            (void)core::session::encodeAnswerDelete(status, failed, answer.body);
            return ControlLink::Disposition::kAnswered;
        };

        if (!core::session::decodeAskDelete(req.body, paths, err)) {
            return answerNow(FileOpStatus::kRejected, {});
        }

        // 绝对路径先在这里算好（在 io 线程上）。下面交给工作线程的只有
        // 已经定好的绝对路径，工作线程不再碰 targetPath——它在会话中途
        // 可以被 setReceiveDirOnSession 改掉，读它等于读一个正在被人写的
        // 字符串。
        std::vector<std::string> absPaths;
        absPaths.reserve(paths.size());
        for (const auto& raw : paths) {
            absPaths.push_back(fs.absoluteForPeer(raw));
        }

        // 递归删树可能是几万个文件，慢盘上要几十秒。
        const bool queued = runHeavy(
            [this, absPaths] {
                std::vector<std::string> failed;
                for (const auto& p : absPaths) {
                    std::string why;
                    if (!fs.removeRecursive(p, why)) {
                        failed.push_back(p);
                    }
                }
                return failed;
            },
            [reply](std::vector<std::string> failed) {
                Frame a;
                a.type = FrameType::kAnswerDelete;
                const auto status = failed.empty() ? core::session::FileOpStatus::kOk : core::session::FileOpStatus::kDenied;
                (void)core::session::encodeAnswerDelete(status, failed, a.body);
                reply.send(std::move(a));
            });

        return queued ? ControlLink::Disposition::kDeferred : answerNow(FileOpStatus::kDenied, absPaths);
    }

    ControlLink::Disposition serveUnarchive(const Frame& req, Frame& answer, ControlLink::Reply reply)
    {
        using core::session::FileOpStatus;
        std::string path;
        std::string err;

        answer.type = FrameType::kAnswerUnarchive;

        auto answerNow = [&answer](FileOpStatus status, std::string dir) {
            answer.body.clear();
            (void)core::session::encodeAnswerUnarchive(status, dir, answer.body);
            return ControlLink::Disposition::kAnswered;
        };

        if (!core::session::decodeAskPath(req.body, path, err)) {
            return answerNow(FileOpStatus::kRejected, {});
        }

        path = fs.absoluteForPeer(std::move(path));
        const auto st = store.stat(path);
        if (!st.exists || st.isDir) {
            return answerNow(FileOpStatus::kNotFound, {});
        }

        // 解压是 O(包大小) 的：一个 1GB 的包在 io 线程上要十几秒，足够让
        // 中继判失联。unpackArchive 是静态函数，不碰 this。
        const bool queued = runHeavy(
            [path] {
                // 与本地右键「解压缩」同一语义：解到 `<父目录>/<包名去后缀>/`，
                // 成功后删包。intoSubdir=true：本操作解的是对端自己的包，
                // 形状可能是"有顶层目录"也可能是"没有"，多套一层比散在父目录
                // 安全（散开会把内容混进用户自己的文件里）。
                std::string dir = Client::unpackArchive(path, true);
                if (dir.empty()) {
                    return dir;
                }
                // 统一成 `/` 分隔：std::filesystem 在 Windows 上拼出来是
                // 反斜杠，界面直接显示会与其它远端路径不一致。
                return std::string(core::session::normalizePathText(dir));
            },
            [reply](std::string dir) {
                Frame a;
                a.type = FrameType::kAnswerUnarchive;
                const auto status = dir.empty() ? core::session::FileOpStatus::kFailed : core::session::FileOpStatus::kOk;
                (void)core::session::encodeAnswerUnarchive(status, dir, a.body);
                reply.send(std::move(a));
            });

        return queued ? ControlLink::Disposition::kDeferred : answerNow(FileOpStatus::kFailed, {});
    }

    // ---------------------------------------------------------------------
    // 请求侧
    // ---------------------------------------------------------------------

    void requestPeerList()
    {
        if (control == nullptr || !control->ready()) {
            return;
        }
        std::weak_ptr<char> token = alive;
        const bool asked =
            control->ask(FrameType::kAskClientList, std::string(), {}, [this, token](const ControlLink::Answer& a) {
                if (token.expired()) {
                    return;
                }
                if (!a.ok) {
                    failRequest("取在线列表失败：" + a.status.message, a.status);
                    return;
                }
                std::string err;
                std::vector<core::session::PeerInfo> list;
                if (!core::session::decodeClientList(a.body, list, err)) {
                    finish(false, "在线列表解码失败：" + err, Status::Fail(ErrorCode::kProtocol, err));
                    return;
                }
                peers = std::move(list);

                if (action == Action::kList) {
                    // list 操作的契约输出：拼文本、结束。
                    std::string text = "在线对端 " + std::to_string(peers.size()) + " 个：";
                    for (const auto& p : peers) {
                        text += "\n  " + p.id + "  " + p.address;
                    }
                    finish(true, std::move(text));
                    return;
                }

                // 常驻会话上的刷新（refreshPeers）：报结构化列表
                // 就走，**不结束操作**——这条连接还要继续收文件。
                if (config.onPeerList) {
                    std::vector<PeerEntry> entries;
                    entries.reserve(peers.size());
                    for (const auto& p : peers) {
                        entries.push_back(PeerEntry{p.id, p.address});
                    }
                    config.onPeerList(entries);
                }
            });
        if (!asked) {
            finish(false, "在线列表请求没发出去（控制连接不可用）",
                   Status::Fail(ErrorCode::kCancelled, "control link not ready"));
        }
    }

    void requestFileList()
    {
        if (control == nullptr || !control->ready()) {
            finish(false, "控制连接不可用", Status::Fail(ErrorCode::kCancelled, "control link not ready"));
            return;
        }
        std::weak_ptr<char> token = alive;
        const bool asked =
            control->ask(FrameType::kAskFileList, browsePeerId, core::session::encodeAskFileList(browseRelPath),
                         [this, token](const ControlLink::Answer& a) {
                             if (token.expired()) {
                                 return;
                             }
                             if (!a.ok) {
                                 failRequest("对端没有响应（可能已离线）", a.status);
                                 return;
                             }
                             core::session::FileListStatus status = core::session::FileListStatus::kOk;
                             std::vector<core::session::RemoteEntry> entries;
                             bool roots = false;
                             std::string err;
                             if (!core::session::decodeAnswerFileList(a.body, status, roots, entries, err)) {
                                 finish(false, "远端列表解码失败：" + err, Status::Fail(ErrorCode::kProtocol, err));
                                 return;
                             }
                             listStatus = status;
                             rootListing = roots;
                             remoteEntries = std::move(entries);

                             switch (status) {
                             case core::session::FileListStatus::kOk:
                                 finish(true, "远端列表 " + std::to_string(remoteEntries.size()) + " 项");
                                 return;
                             case core::session::FileListStatus::kTruncated:
                                 finish(true, "远端列表已截断（只返回前 " + std::to_string(remoteEntries.size()) + " 项）");
                                 return;
                             case core::session::FileListStatus::kNotFound:
                                 finish(false, "对端没有这个目录", Status::Fail(ErrorCode::kNotFound, "remote path not found"));
                                 return;
                             case core::session::FileListStatus::kRejected:
                             default:
                                 finish(false, "对端拒绝列举（未开启共享，或路径越界）",
                                        Status::Fail(ErrorCode::kPermissionDenied, "remote list rejected"));
                                 return;
                             }
                         });
        if (!asked) {
            finish(false, "远端列举请求没发出去", Status::Fail(ErrorCode::kCancelled, "control link not ready"));
        }
    }

    // `op` 子命令：一条连接只做一件事，拿到应答就结束。
    void runFileOpOnce()
    {
        const bool started = startFileOp(config.fileOp, [this](const Outcome& o) { finish(o.ok, o.summary, o.status); });
        if (!started) {
            finish(false, "远端操作请求不合法（路径为空、条数超限）",
                   Status::Fail(ErrorCode::kProtocol, "file op request rejected"));
        }
    }

    // 发一次远端文件操作。**不再与其他请求互斥**——上一版靠"下一个应答
    // 就是我的"配对，所以列举/元信息/取回/操作四者只能挂一个；请求号配对
    // 之后这条限制不存在了。
    bool startFileOp(FileOpRequest req, std::function<void(const Outcome&)> done)
    {
        if (control == nullptr || !control->ready()) {
            return false;
        }

        FrameType askType = FrameType::kAskSha256;
        std::vector<char> body;
        switch (req.kind) {
        case FileOpKind::kSha256:
            askType = FrameType::kAskSha256;
            body = core::session::encodeAskPath(req.path);
            break;
        case FileOpKind::kCreateDir:
            askType = FrameType::kAskCreateDir;
            body = core::session::encodeAskPath(req.path);
            break;
        case FileOpKind::kUnarchive:
            askType = FrameType::kAskUnarchive;
            body = core::session::encodeAskPath(req.path);
            break;
        case FileOpKind::kRename:
            askType = FrameType::kAskRename;
            body = core::session::encodeAskRename(req.path, req.newPath);
            break;
        case FileOpKind::kDelete:
            askType = FrameType::kAskDelete;
            body = core::session::encodeAskDelete(req.paths);
            break;
        }
        if (body.empty()) {
            return false;   // 参数不合法（空路径/超长/条数超限）
        }

        opKind = req.kind;
        opSha256Hex.clear();
        opExtractedDir.clear();
        opFailedPaths.clear();

        // 慢活 = 服务端要交给工作线程的那几类（ControlLink::Disposition::
        // kDeferred）：解压、整文件哈希、递归删除。应答在对端干完之后才发，
        // 用默认 10 秒会把"正在算"报成"对端离线"——纯软件 SHA-256 大致
        // 几百 MB/s，遇到网络盘或大文件，十秒根本不够。
        //
        // 建目录与重命名是 O(1)，仍旧走默认时限：对端真没回应时能立刻报错。
        const bool slow =
            req.kind == FileOpKind::kUnarchive || req.kind == FileOpKind::kSha256 || req.kind == FileOpKind::kDelete;
        const auto timeout = slow ? kSlowAskTimeout : std::chrono::seconds(0);

        std::weak_ptr<char> token = alive;
        // opKind / 结果字段是**共享成员**：两个远端操作同时在飞时会互相覆盖。
        // 所以把这一次的 kind 与结果都按值捕获，不依赖成员。
        const FileOpKind kind = req.kind;
        return control->ask(
            askType, req.peerId, std::move(body),
            [this, token, kind, slow, done = std::move(done)](const ControlLink::Answer& a) {
                if (token.expired()) {
                    return;
                }
                Outcome o;
                if (!a.ok) {
                    o.ok = false;
                    // 慢活超时不是"离线"：断线由 failAll 报成连接已关闭，
                    // 能走到超时的只有"续满总时长上限还没算完"。
                    o.summary = slow ? "对端在时限内没有完成（已放弃等待）" : "对端没有响应（可能已离线）";
                    o.status = a.status;
                    done(o);
                    return;
                }
                parseFileOpAnswer(kind, a.body, o);
                done(o);
            },
            timeout, slow);
    }

    void parseFileOpAnswer(FileOpKind kind, const std::vector<char>& body, Outcome& o)
    {
        using core::session::FileOpStatus;
        std::string err;

        if (kind == FileOpKind::kSha256) {
            FileOpStatus status = FileOpStatus::kFailed;
            std::vector<char> digest;
            if (!core::session::decodeAnswerSha256(body, status, digest, err)) {
                o.summary = "SHA-256 应答解码失败：" + err;
                o.status = Status::Fail(ErrorCode::kProtocol, err);
                return;
            }
            if (status == FileOpStatus::kOk && digest.size() == 32) {
                crypto::Sha256::Digest d{};
                for (std::size_t i = 0; i < d.size(); ++i) {
                    d[i] = static_cast<std::uint8_t>(digest[i]);
                }
                opSha256Hex = crypto::Sha256::hex(d);
            }
            fillOpOutcome(status, "SHA-256", o);
            return;
        }

        if (kind == FileOpKind::kDelete) {
            FileOpStatus status = FileOpStatus::kFailed;
            std::vector<std::string> failed;
            if (!core::session::decodeAnswerDelete(body, status, failed, err)) {
                o.summary = "删除应答解码失败：" + err;
                o.status = Status::Fail(ErrorCode::kProtocol, err);
                return;
            }
            opFailedPaths = std::move(failed);
            if (status == FileOpStatus::kOk) {
                o.ok = true;
                o.summary = "删除完成";
                return;
            }
            // 部分失败是常态（目录里有个文件被别人占着）。结论里带上条数，
            // 界面再逐条列出来——"删失败了"这种话没法行动。
            o.ok = false;
            o.summary = "有 " + std::to_string(opFailedPaths.size()) + " 项没删掉";
            o.status = Status::Fail(ErrorCode::kIoError, "delete partially failed");
            o.failedPaths = opFailedPaths;
            return;
        }

        if (kind == FileOpKind::kUnarchive) {
            FileOpStatus status = FileOpStatus::kFailed;
            std::string dir;
            if (!core::session::decodeAnswerUnarchive(body, status, dir, err)) {
                o.summary = "解压应答解码失败：" + err;
                o.status = Status::Fail(ErrorCode::kProtocol, err);
                return;
            }
            opExtractedDir = std::move(dir);
            fillOpOutcome(status, "解压缩", o);
            return;
        }

        // 重命名 / 新建目录：只带状态。
        FileOpStatus status = FileOpStatus::kFailed;
        if (!core::session::decodeAnswerFileOp(body, status, err)) {
            o.summary = "应答解码失败：" + err;
            o.status = Status::Fail(ErrorCode::kProtocol, err);
            return;
        }
        fillOpOutcome(status, kind == FileOpKind::kRename ? "重命名" : "新建文件夹", o);
    }

    void fillOpOutcome(core::session::FileOpStatus status, const std::string& what, Outcome& o)
    {
        const bool ok = (status == core::session::FileOpStatus::kOk);
        o.ok = ok;
        o.summary = what + "：" + core::session::fileOpStatusText(status);
        if (!ok) {
            o.status = Status::Fail(ErrorCode::kIoError, core::session::fileOpStatusText(status));
        }
        o.sha256Hex = opSha256Hex;
        o.extractedDir = opExtractedDir;
        o.failedPaths = opFailedPaths;
    }

    // ---------------------------------------------------------------------
    // 发送
    // ---------------------------------------------------------------------

    // 发起一次发送。
    //
    // 两段式：这里只**登记**作业（重连之后还要按这份登记重发），真正挂到
    // 数据连接上是 attachSend 的事。分两段是为了让"被打断 → 续发"和"第一次
    // 发"走同一条代码路径——两份实现里迟早有一份忘了同步 linkToSend。
    void startSend(const std::string& source, const std::string& remoteName, const std::string& peerId,
                   const std::string& peerDataId, std::function<void(const Outcome&)> done = {},
                   std::function<void(const ProgressReport&)> progress = {})
    {
        if (finished || data == nullptr || !data->ready() || peerDataId.empty()) {
            if (done) {
                Outcome o;
                o.ok = false;
                o.summary = "数据连接不可用";
                o.status = Status::Fail(ErrorCode::kIoError, "data link not ready");
                done(o);
            }
            return;
        }

        // 落点名由这里定，不能交给下层：remoteName 为空表示"用源文件名"，
        // 而 TransferPeer 在那种情况下会拿**完整源路径**当落点名，对端的
        // resolveWithin 直接判越界（或落成 `<接收目录>/D:/...` 这种怪路径）。
        const std::string name = remoteName.empty() ? fileNameOf(source) : remoteName;

        SendJob job;
        job.id = nextSendId++;
        job.source = source;
        job.remoteName = name;
        job.peerId = peerId;
        job.peerDataId = peerDataId;
        job.done = std::move(done);
        job.progress = std::move(progress);

        const auto id = job.id;
        sends.emplace(id, std::move(job));
        // 失败时 attachSend 已经把结论发出去了（走 concludeSend，会 erase
        // 这一项），这里不需要再补一次。
        (void)attachSend(id);
    }

    // 一路传输的结论。发送与接收共用这个入口（job 的 sending 标志区分）。
    void onJobFinished(const TransferLink::JobInfo& job, const transfer::TransferResult& r)
    {
        // 这一路结束了。之后可能是"等下一个文件"（常驻接收），那段沉默
        // 不该被空闲看门狗当成故障。
        transferStarted = false;

        // 计数必须在这里取：job 一旦从 TransferLink 里摘掉就读不到了。
        // 它们进不了 Outcome 太可惜——诊断丢包（重传了几块）全靠这几个数。
        lastStats.chunksSent = job.chunksSent;
        lastStats.chunksReceived = job.chunksReceived;
        lastStats.chunksRetransmitted = job.chunksRetransmitted;
        lastStats.duplicateChunks = job.duplicateChunks;
        lastStats.acksSent = job.acksSent;
        lastStats.acksReceived = job.acksReceived;
        lastStats.payloadBytesSent = job.payloadBytesSent;

        if (job.sending) {
            // **被打断 ≠ 失败**：链路断了而已，作业还能接着发。
            //
            // 关键在于保住作业本身（source/remoteName/peerId），把它从
            // 数据连接上摘下来（linkJobId = 0），等重连后由 resumeSends
            // 重新挂上。对端那边的 `.relaypart` 还按块对齐躺着，续传会
            // 跳过已经落盘的块（PROTOCOL.md §9.5）。
            //
            // 这里不判 suspended：数据连接的 onClosed **晚于**各 job 的
            // 结论，那时 suspended 还没置位。判据只有"是本端链路断了"
            // 加上"开了重连"。
            if (job.interrupted && config.reconnect.enabled && !finished) {
                if (const auto it = linkToSend.find(job.id); it != linkToSend.end()) {
                    if (auto jt = sends.find(it->second); jt != sends.end()) {
                        jt->second.linkJobId = 0;
                    }
                    linkToSend.erase(it);
                }
                suspended = true;   // 空闲看门狗就此停手（见 checkIdle）
                return;
            }

            // 成功时补报一条 100%。
            //
            // 进度是 100ms 一次的快照，而"完成"是收尾握手这个**事件**：两者
            // 之间最后一条快照可能停在 9x%，而任务窗口收到结论之后就不再画
            // 进度了（tracker 也已经被丢掉），于是那一行永远停在 9x%——
            // 用户看到的是"文件明明传完了，进度停在 94%"。
            //
            // 接收侧一直有这个补报（见 onReceivedFile），发送侧漏了。
            // bytesTotal 取对端声明的总长而不是 lastBytes：进度百分比只是
            // 一个比值，但界面上还要显示"x / y"，分母必须是真实大小。
            if (r.outcome == transfer::TransferOutcome::kCompleted) {
                if (const auto it = linkToSend.find(job.id); it != linkToSend.end()) {
                    if (const auto jt = sends.find(it->second); jt != sends.end() && jt->second.progress) {
                        ProgressReport rep;
                        rep.bytesTotal = job.bytesTotal != 0 ? job.bytesTotal : jt->second.lastBytes;
                        rep.bytesDone = rep.bytesTotal;
                        rep.bytesPerSecond = jt->second.speed;
                        jt->second.progress(rep);
                    }
                }
            }

            std::function<void(const Outcome&)> done;
            if (const auto it = linkToSend.find(job.id); it != linkToSend.end()) {
                if (const auto jt = sends.find(it->second); jt != sends.end()) {
                    done = jt->second.done;
                    sends.erase(jt);
                }
                linkToSend.erase(it);
            }
            Outcome o;
            o.ok = (r.outcome == transfer::TransferOutcome::kCompleted);
            switch (r.outcome) {
            case transfer::TransferOutcome::kCompleted:
                o.summary = "发送完成";
                break;
            case transfer::TransferOutcome::kPeerCancelled:
                o.summary = "对端取消了传输";
                o.status = r.status;
                break;
            case transfer::TransferOutcome::kLocalCancelled:
                o.summary = "已取消";
                o.status = r.status;
                break;
            case transfer::TransferOutcome::kPeerGone:
                o.summary = "对端已断开（传输未完成）";
                o.status = r.status;
                o.connectionLost = true;
                break;
            case transfer::TransferOutcome::kFailed:
            default:
                o.summary = "传输失败：" + r.status.message;
                o.status = r.status;
                break;
            }

            if (done) {
                done(o);
                return;
            }
            // 没有等待者（对端来要文件时的推包）：CLI 的 send 动作要收尾，
            // 常驻接收会话则继续。
            if (action == Action::kSend && !finished) {
                finish(o.ok, o.summary, o.status, o.connectionLost);
            }
            return;
        }

        onReceivedFile(r, job.interrupted);
    }

    void onReceivedFile(const transfer::TransferResult& r, bool interrupted = false)
    {
        // 接收侧遇到链路断开：文件在对方手上，本端没法"续收"，但也不该
        // 就此结束——对方重连之后会重新发起，本端的 receiver 已经挂回去了。
        // 所以报一条失败（让日志说清楚发生了什么）然后继续等。
        if (interrupted && config.reconnect.enabled && !finished) {
            suspended = true;
            if (config.onReceiveFailed) {
                config.onReceiveFailed("连接中断，等待重连后由对端重新发起");
            }
            return;
        }

        if (r.outcome == transfer::TransferOutcome::kCompleted) {
            // 最终进度报一次满的。否则最后一行停在"99%"，用户会怀疑是不是
            // 没走完——虽然结论已经说了成功。
            if (onProgress) {
                ProgressReport rep;
                rep.bytesDone = lastBytes;
                rep.bytesTotal = lastBytes;
                rep.bytesPerSecond = lastSpeed;
                onProgress(rep);
            }

            std::string reported = r.targetPath;
            if (config.unpackArchives) {
                const auto dir = unpackArchive(r.targetPath);
                if (!dir.empty()) {
                    reported = dir;
                }
            }

            if (config.keepReceiving) {
                // 常驻接收：**不结束**。报完成回调后继续等下一个请求——
                // 服务端分配的 id 因此保持不变（见 ClientConfig::keepReceiving）。
                if (config.onFileReceived) {
                    config.onFileReceived(reported);
                }
                return;
            }
            finish(true, "接收完成：" + reported);
            return;
        }

        switch (r.outcome) {
        case transfer::TransferOutcome::kPeerCancelled:
        case transfer::TransferOutcome::kFailed:
            if (config.keepReceiving) {
                // 常驻接收下的**局部失败**：这一次没收到，但到中继的连接还
                // 活着（目标已存在、写盘失败、根校验不过、对端中途取消）。
                // 不能 finish——finish 意味着断开重连，本机 id 会变，发送方
                // 表格里的 id 立刻过期。正确动作：报失败，继续等下一个。
                if (config.onReceiveFailed) {
                    config.onReceiveFailed(r.outcome == transfer::TransferOutcome::kPeerCancelled
                                               ? "对端取消了传输：" + r.status.message
                                               : "传输失败：" + r.status.message);
                }
                return;
            }
            finish(false,
                   r.outcome == transfer::TransferOutcome::kPeerCancelled ? "对端取消了传输" : "传输失败：" + r.status.message,
                   r.status);
            return;

        case transfer::TransferOutcome::kLocalCancelled:
            finish(false, "已取消", r.status);
            return;

        case transfer::TransferOutcome::kPeerGone:
            // kill 测试里必然走到的分支：发送端进程消失，接收端在空闲超时后
            // 得到这个结论。目标文件是否完好由调用方断言，这里的措辞不该
            // 暗示"文件坏了"。
            finish(false, "对端已断开（传输未完成）", r.status, true);
            return;

        default:
            finish(false, "传输失败：" + r.status.message, r.status);
            return;
        }
    }

    // ---------------------------------------------------------------------
    // 进度
    // ---------------------------------------------------------------------

    void reportProgress(const TransferLink::JobInfo& job)
    {
        // "传输真的开始了"要看 TransferPeer::started()，**不是**看
        // bytesTotal > 0。
        //
        // bytesTotal 在 open() 成功那一刻就有值——那还早得很：发送方在等
        // 对端应答（对端可能在扫几 GB 的残片算续传点），接收方在等请求帧。
        // 上一版拿 bytesTotal 判，于是这段准备期被当成"对端沉默"，60 秒
        // 一到就报"对端长时间无响应（peer idle）"，而真正发生的事是
        // "本端还没开始发"。用户实跑时就撞在这上面（DESIGN §6）。
        if (job.started) {
            transferStarted = true;
        }

        const auto now = std::chrono::steady_clock::now();

        // 发送中的一路：这条进度只属于它，直接交给它的回调。
        //
        // 两级查表：TransferLink 给的是它自己的 job id，重连后会变；稳定
        // 编号才是这一路在界面上那一行的身份。
        if (const auto link = linkToSend.find(job.id); link != linkToSend.end()) {
            if (const auto it = sends.find(link->second); it != sends.end()) {
                auto& e = it->second;
                // 速率由 SpeedMeter 在 1 秒窗口上算（见它的注释）：100ms
                // 的裸增量会把块级抖动放大成界面上乱跳的数字。
                e.speed = e.meter.update(job.bytesDone, now);
                e.lastBytes = job.bytesDone;
                lastBytes = job.bytesDone;   // 空闲看门狗也用这个
                if (e.progress) {
                    ProgressReport r;
                    r.bytesDone = job.bytesDone;
                    r.bytesTotal = job.bytesTotal;
                    r.bytesPerSecond = e.speed;
                    e.progress(r);
                }
                return;
            }
        }

        // 接收（唯一一路）：走全局回调，与旧行为一致。
        if (!onProgress) {
            return;
        }
        lastSpeed = rxMeter.update(job.bytesDone, now);
        lastBytes = job.bytesDone;

        ProgressReport r;
        r.bytesDone = job.bytesDone;
        r.bytesTotal = job.bytesTotal;
        r.bytesPerSecond = lastSpeed;
        onProgress(r);
    }

    // ---------------------------------------------------------------------
    // 常驻会话上的操作（GUI）
    // ---------------------------------------------------------------------

    // 这些方法在上一版里之所以叫 "OnSession"、之所以要判"有没有常驻会话"，
    // 是因为新开连接会顶掉常驻接收会话、把本机 id 换掉。双连接模型下控制
    // 连接本来就是常驻的，"新开一条连接"这件事不再存在——所以这里只剩
    // "控制连接是否可用"一个前提。名字保持不变，免得调用方一起改。
    bool canOperate() const noexcept
    {
        return !finished && control != nullptr && control->ready();
    }

    // 取回：先把数据连接与协商做完，再发请求。
    //
    // 为什么不能直接发请求：对端收到 §11.9 的请求后要**把文件发给我们的
    // 数据连接**，而它得先知道那个连接叫什么。协商就是在交换这个名字。
    void maybeStartPull()
    {
        if (pullStarted || config.pullFrom.empty()) {
            return;
        }
        pullStarted = true;

        const bool archive = config.pullAsArchive;
        ensureDataLink([this, archive](bool ok) {
            if (!ok) {
                finish(false, "无法建立数据连接", Status::Fail(ErrorCode::kIoError, "data link failed"));
                return;
            }
            negotiateDataId(config.pullFrom, [this, archive](bool ok2, std::string) {
                if (!ok2) {
                    finish(false, negotiationFailed(config.pullFrom),
                           Status::Fail(ErrorCode::kTimeout, "data channel negotiation failed"));
                    return;
                }
                doPull(archive);
            });
        });
    }

    void doPull(bool archive)
    {
        std::weak_ptr<char> token = alive;
        const bool asked = control->ask(
            archive ? FrameType::kAskArchivePull : FrameType::kAskFilePull, config.pullFrom,
            core::session::encodeAskFileList(config.pullPath),
            [this, token, archive](const ControlLink::Answer& a) {
                if (token.expired()) {
                    return;
                }
                if (!a.ok) {
                    failRequest("取回请求没有响应（对端可能已离线）", a.status);
                    return;
                }
                core::session::FilePullStatus status = core::session::FilePullStatus::kRejected;
                std::string err;
                if (!core::session::decodeAnswerFilePull(a.body, status, err)) {
                    finish(false, "取回应答解码失败：" + err, Status::Fail(ErrorCode::kProtocol, err));
                    return;
                }
                // 契约输出：e2e 靠这一行区分"对方答应了但文件慢"
                // 和"对方根本没答应"。格式固定，不做本地化。
                std::printf("PULL %s\n", (status == core::session::FilePullStatus::kAccepted) ? "accepted" : "failed");
                std::fflush(stdout);

                switch (status) {
                case core::session::FilePullStatus::kAccepted:
                    // 只是"对方接受了"。文件随后由数据连接收下，
                    // 那一步的结论走正常的接收路径。
                    return;
                case core::session::FilePullStatus::kNotFound:
                    finish(false, archive ? "对端没有这个目录（或它不是目录）" : "对端没有这个文件（或它是目录）",
                           Status::Fail(ErrorCode::kNotFound, "remote path not found"));
                    return;
                case core::session::FilePullStatus::kRejected:
                default:
                    finish(false, "对端拒绝取回（未开启共享、路径越界或正忙）",
                           Status::Fail(ErrorCode::kPermissionDenied, "remote pull rejected"));
                    return;
                }
            },
            archive ? kSlowAskTimeout : std::chrono::seconds(0), archive);
        if (!asked) {
            finish(false, "取回请求没发出去", Status::Fail(ErrorCode::kCancelled, "control link not ready"));
        }
    }

    // 在控制连接上列举对端的一个目录。结论只回调一次，操作不结束。
    void browseNow(std::string peerId, std::string relPath, std::function<void(const Outcome&)> done)
    {
        std::weak_ptr<char> token = alive;
        const bool asked = control->ask(
            FrameType::kAskFileList, std::move(peerId), core::session::encodeAskFileList(std::move(relPath)),
            [token, done = std::move(done)](const ControlLink::Answer& a) {
                if (token.expired()) {
                    return;
                }
                Outcome o;
                if (!a.ok) {
                    o.ok = false;
                    o.summary = "对端没有响应（可能已离线）";
                    o.status = a.status;
                    done(o);
                    return;
                }
                core::session::FileListStatus status = core::session::FileListStatus::kOk;
                std::vector<core::session::RemoteEntry> entries;
                bool roots = false;
                std::string err;
                if (!core::session::decodeAnswerFileList(a.body, status, roots, entries, err)) {
                    o.ok = false;
                    o.summary = "远端列表解码失败：" + err;
                    o.status = Status::Fail(ErrorCode::kProtocol, err);
                    done(o);
                    return;
                }
                o.remoteEntries = std::move(entries);
                o.listStatus = status;
                o.rootListing = roots;
                o.ok = (status == core::session::FileListStatus::kOk || status == core::session::FileListStatus::kTruncated);
                o.summary = o.ok
                                ? ("远端列表 " + std::to_string(o.remoteEntries.size()) + " 项")
                                : (status == core::session::FileListStatus::kNotFound ? "对端没有这个目录"
                                                                                      : "对端拒绝列举（未开启共享，或路径越界）");
                if (!o.ok) {
                    o.status = Status::Fail(status == core::session::FileListStatus::kNotFound ? ErrorCode::kNotFound
                                                                                               : ErrorCode::kPermissionDenied,
                                            "remote list failed");
                }
                done(o);
            });
        if (!asked) {
            Outcome o;
            o.ok = false;
            o.summary = "控制连接不可用";
            o.status = Status::Fail(ErrorCode::kCancelled, "control link not ready");
            done(o);
        }
    }

    // 在控制连接上问一次在线列表（GUI 的"刷新"）。结果走 onPeerList，
    // 操作不结束。
    void refreshPeers()
    {
        if (!canOperate()) {
            return;
        }
        requestPeerList();
    }

    // ---- 本地重活的执行器 ----

    // 把一段 O(文件大小) 的活丢给工作线程，完成后在 io 线程上执行 done。
    //
    // 为什么需要它：打包目录、解压、算整文件哈希、递归删树都不该在 io 线程
    // 上做。实测打包 80 MiB 内容不可压的目录要 60 秒（xz 在这种数据上只有
    // 1.3 MiB/s），而心跳是 20s 空闲 + 10s 等 ping——中继那边会先判本端
    // 失联并掐连接，请求方等到 120 秒的慢请求超时才失败，报的是"对端可能
    // 已离线"，与真实原因（本端在闷头压缩）完全对不上。
    //
    // 三个调用点各写一遍"提交 → 判是否接受 → 投回 io 线程 → 判 token"太
    // 啰嗦，漏判一处就是崩溃，所以收在这里。
    //
    // 契约：
    //   - job 在**工作线程**上跑，只能碰 const 的成员（store 是无状态的
    //     且方法全 const，可以；config 构造后不再改，也可以）；
    //   - done 在 io 线程上跑，token 已经判过，可以放心碰 Impl；
    //   - 返回 false = 池子队列满，job 没跑，done 也不会被调用。调用方应当
    //     直接回一个"拒绝"——这里没有上游可以暂停，反向背压不成立。
    template <typename Job, typename Done> bool runHeavy(Job job, Done done)
    {
        auto tokenOf = std::weak_ptr<char>(alive);
        const auto accepted = localPool.submit([this, tokenOf, job = std::move(job), done = std::move(done)]() mutable {
            auto result = job();
            // 结果回 io 线程。Impl 已经没了就丢掉——没有任何人能接收它。
            if (tokenOf.expired()) {
                return;
            }
            asio::post(ctx, [tokenOf, done = std::move(done), result = std::move(result)]() mutable {
                if (tokenOf.expired()) {
                    return;
                }
                done(std::move(result));
            });
        });
        return accepted;
    }

    // 本地重活专用线程池（打包 / 解压 / 整文件哈希 / 递归删除）。
    //
    // 为什么不复用传输用的池：那个池归 TransferLink 所有，而且是有界队列 +
    // 背压语义（满了要暂停收数据）。本地重活挤进去会让"打包占满队列"变成
    // "收不了数据"。两个池各管一件事，代价是两三个空闲线程。
    //
    // **必须声明在成员列表的最后**：C++ 按声明逆序析构，排最后 = 最先析构，
    // 于是"等待正在跑的任务"发生在其他成员还都活着的时候。写在前面的话，
    // 一个还在打包的工作线程会踩到已经销毁的 store。
    core::transfer::WorkerPool localPool{2, 8};
};

// ---------------------------------------------------------------------------
// 门面
// ---------------------------------------------------------------------------

Client::Client(asio::io_context& ctx, ClientConfig config, std::function<void(const ProgressReport&)> onProgress,
               std::function<void(const Outcome&)> onDone)
    : impl_(std::make_unique<Impl>(ctx, std::move(config), std::move(onProgress), std::move(onDone)))
{
}

Client::~Client()
{
    if (!impl_) {
        return;
    }
    impl_->destroying = true;
    impl_->alive.reset();

    // 只有在 **io 线程**上才走 close 链。close() 会进 TransferPeer::cancel
    // → TransferSender::cancelAll，那条路径假定自己在 io 线程上（它要碰
    // Session 的写队列和发送窗口）；在别的线程上跑就是段错误（Release 实测
    // 100% 崩，Debug 因内存布局不同恰好不崩）。
    //
    // 而**不 close 会漏连接**：Session 的读循环是 async_read 链，handler
    // 持有 shared_ptr<Session>，socket 不关就永远等下去，Session 永不析构
    // ——中继那边这条连接与它占的 id（`<ctrl>~d`）也就永不释放。下一次
    // 连上来 claim 同一个名字会被拒，表现是"数据连接被关，每次接收都报
    // session is closed"。
    //
    // 所以两头都要：io 线程上关（正常路径，靠析构或 shutdown()），
    // 非 io 线程上不碰（交给 socket 析构，进程退出的场景够用）。
    if (impl_->ctx.get_executor().running_in_this_thread()) {
        if (impl_->data) {
            impl_->data->close();
        }
        if (impl_->control) {
            impl_->control->close();
        }
    }
    impl_->finished = true;
}

void Client::shutdown()
{
    if (!impl_) {
        return;
    }
    // 与析构同一套动作，但**由调用方保证在 io 线程上**（CoreService 的重连
    // 路径就是这样用的）。先让回调失效，再关连接：关闭会同步触发 onClosed，
    // 那时上层的 token 检查必须已经失效，否则会往一个正在拆的对象里回调。
    impl_->destroying = true;
    impl_->finished = true;
    impl_->alive.reset();
    if (impl_->data) {
        impl_->data->close();
    }
    if (impl_->control) {
        impl_->control->close();
    }
}

void Client::sendFile(std::string sourcePath, std::string remoteName, std::string toPeerId)
{
    impl_->action = Action::kSend;
    impl_->peerPathSource = std::move(sourcePath);
    impl_->peerPathRemoteName = remoteName.empty() ? fileNameOf(impl_->peerPathSource) : std::move(remoteName);
    impl_->toPeerId = std::move(toPeerId);
    impl_->connect();
}

void Client::receiveFile(std::string targetPath)
{
    impl_->action = Action::kReceive;
    impl_->targetPath = std::move(targetPath);
    impl_->connect();
}

void Client::listPeers()
{
    impl_->action = Action::kList;
    impl_->connect();
}

void Client::browsePeer(std::string peerId, std::string relPath)
{
    impl_->action = Action::kBrowse;
    impl_->browsePeerId = std::move(peerId);
    impl_->browseRelPath = std::move(relPath);
    impl_->connect();
}

void Client::runFileOp(FileOpRequest req)
{
    impl_->action = Action::kFileOp;
    impl_->config.fileOp = std::move(req);
    impl_->connect();
}

void Client::refreshPeers()
{
    impl_->refreshPeers();
}

bool Client::sendOnSession(std::string sourcePath, std::string remoteName, std::string toPeerId,
                           std::function<void(const Outcome&)> done, std::function<void(const ProgressReport&)> progress)
{
    if (!impl_->canOperate()) {
        return false;
    }
    Impl* p = impl_.get();
    std::weak_ptr<char> token = impl_->alive;
    p->ensureDataLink(
        [p, token, sourcePath, remoteName, toPeerId, done = std::move(done), progress = std::move(progress)](bool ok) mutable {
            if (token.expired()) {
                return;
            }
            if (!ok) {
                if (done) {
                    Outcome o;
                    o.ok = false;
                    o.summary = "数据连接不可用";
                    o.status = Status::Fail(ErrorCode::kIoError, "data link failed");
                    done(o);
                }
                return;
            }
            p->negotiateDataId(toPeerId, [p, token, sourcePath, remoteName, toPeerId, done,
                                          progress = std::move(progress)](bool ok2, std::string peerDataId) mutable {
                if (token.expired()) {
                    return;
                }
                if (!ok2) {
                    if (done) {
                        Outcome o;
                        o.ok = false;
                        o.summary = "对端的数据连接不可用";
                        o.status = Status::Fail(ErrorCode::kTimeout, "data channel negotiation failed");
                        done(o);
                    }
                    return;
                }
                p->startSend(sourcePath, remoteName, toPeerId, peerDataId, done, std::move(progress));
            });
        });
    return true;
}

bool Client::browseOnSession(std::string peerId, std::string relPath, std::function<void(const Outcome&)> done)
{
    if (!impl_->canOperate()) {
        return false;
    }
    impl_->browseNow(std::move(peerId), std::move(relPath), std::move(done));
    return true;
}

bool Client::askPathMetaOnSession(std::string peerId, std::vector<std::string> absPaths, std::function<void(const Outcome&)> done,
                                  std::chrono::seconds timeout)
{
    if (!impl_->canOperate() || absPaths.empty()) {
        return false;
    }
    auto body = core::session::encodeAskPathMeta(absPaths);
    if (body.empty()) {
        return false;
    }

    std::weak_ptr<char> token = impl_->alive;
    const auto requested = absPaths.size();
    return impl_->control->ask(
        FrameType::kAskPathMeta, std::move(peerId), std::move(body),
        [token, requested, done = std::move(done)](const ControlLink::Answer& a) {
            if (token.expired()) {
                return;
            }
            Outcome o;
            if (!a.ok) {
                o.ok = false;
                o.summary = "对端没有响应（可能已离线）";
                o.status = a.status;
                done(o);
                return;
            }
            std::vector<core::session::RemoteMeta> metas;
            std::string err;
            if (!core::session::decodeAnswerPathMeta(a.body, metas, err)) {
                o.ok = false;
                o.summary = "路径元信息解码失败：" + err;
                o.status = Status::Fail(ErrorCode::kProtocol, err);
                done(o);
                return;
            }
            // 条数必须与请求一致：按下标对回路径，条数不对就是整体错位，
            // 错位的覆盖提示会让用户点到别的文件上去。
            if (metas.size() != requested) {
                o.ok = false;
                o.summary = "对端返回的条数与请求不一致";
                o.status = Status::Fail(ErrorCode::kProtocol, "path meta count mismatch");
                done(o);
                return;
            }
            o.ok = true;
            o.summary = "路径元信息 " + std::to_string(metas.size()) + " 项";
            o.remoteMetas = std::move(metas);
            done(o);
        },
        timeout);
}

bool Client::fileOpOnSession(FileOpRequest req, std::function<void(const Outcome&)> done)
{
    if (!impl_->canOperate()) {
        return false;
    }
    return impl_->startFileOp(std::move(req), std::move(done));
}

bool Client::pullOnSession(std::string peerId, std::string relPath, bool archive, std::function<void(const Outcome&)> done)
{
    if (!impl_->canOperate()) {
        return false;
    }

    Impl* p = impl_.get();
    std::weak_ptr<char> token = impl_->alive;

    // 两步：让对端知道我们的数据连接（协商），再发取回请求。
    // done 只看"对方接不接受"，文件随后由数据连接收下、走接收回调。
    p->ensureDataLink([p, token, peerId, relPath, archive, done = std::move(done)](bool ok) {
        if (token.expired()) {
            return;
        }
        if (!ok) {
            Outcome o;
            o.ok = false;
            o.summary = "数据连接不可用";
            o.status = Status::Fail(ErrorCode::kIoError, "data link failed");
            done(o);
            return;
        }
        p->negotiateDataId(peerId, [p, token, peerId, relPath, archive, done](bool ok2, std::string) {
            if (token.expired()) {
                return;
            }
            if (!ok2) {
                Outcome o;
                o.ok = false;
                o.summary = p->negotiationFailed(peerId);
                o.status = Status::Fail(ErrorCode::kTimeout, "data channel negotiation failed");
                done(o);
                return;
            }
            const bool asked = p->control->ask(
                archive ? FrameType::kAskArchivePull : FrameType::kAskFilePull, peerId, core::session::encodeAskFileList(relPath),
                [token, archive, done](const ControlLink::Answer& a) {
                    if (token.expired()) {
                        return;
                    }
                    Outcome o;
                    if (!a.ok) {
                        o.ok = false;
                        o.summary = "取回请求没有响应（对端可能已离线）";
                        o.status = a.status;
                        done(o);
                        return;
                    }
                    core::session::FilePullStatus status = core::session::FilePullStatus::kRejected;
                    std::string err;
                    if (!core::session::decodeAnswerFilePull(a.body, status, err)) {
                        o.ok = false;
                        o.summary = "取回应答解码失败：" + err;
                        o.status = Status::Fail(ErrorCode::kProtocol, err);
                        done(o);
                        return;
                    }
                    switch (status) {
                    case core::session::FilePullStatus::kAccepted:
                        o.ok = true;
                        o.summary = "对端已开始发送";
                        done(o);
                        return;
                    case core::session::FilePullStatus::kNotFound:
                        o.ok = false;
                        o.summary = archive ? "对端没有这个目录（或它不是目录）" : "对端没有这个文件（或它是目录）";
                        o.status = Status::Fail(ErrorCode::kNotFound, "remote path not found");
                        done(o);
                        return;
                    case core::session::FilePullStatus::kRejected:
                    default:
                        o.ok = false;
                        o.summary = "对端拒绝取回（未开启共享、路径越界或正忙）";
                        o.status = Status::Fail(ErrorCode::kPermissionDenied, "remote pull rejected");
                        done(o);
                        return;
                    }
                },
                archive ? kSlowAskTimeout : std::chrono::seconds(0), archive);
            if (!asked) {
                Outcome o;
                o.ok = false;
                o.summary = "取回请求发送失败（控制连接不可用）";
                o.status = Status::Fail(ErrorCode::kCancelled, "control link not ready");
                done(o);
            }
        });
    });
    return true;
}

bool Client::setReceiveDirOnSession(std::string targetPath)
{
    if (impl_->action != Action::kReceive || impl_->finished) {
        return false;
    }
    // 只改内存里的落点，**不重连**（重连会换 id，那正是常驻要避免的事）。
    impl_->targetPath = std::move(targetPath);
    if (impl_->data) {
        impl_->data->setReceiveDir(impl_->targetPath);
    }
    return true;
}

void Client::cancelSend()
{
    // 先拷出 id 再取消：cancel 会同步触发 onFinished，而那个回调会 erase
    // sends 里的项——直接遍历 map 会踩失效的迭代器。
    //
    // 只取**当前挂在链路上**的那些：被打断、等着续发的作业没有可取消的
    // 对象，它们会在 resumeSends 时被重新挂上。
    std::vector<std::uint64_t> ids;
    ids.reserve(impl_->sends.size());
    for (const auto& [id, job] : impl_->sends) {
        (void)id;
        if (job.linkJobId != 0) {
            ids.push_back(job.linkJobId);
        }
    }
    for (const auto id : ids) {
        if (impl_->data) {
            (void)impl_->data->cancel(id, "cancelled by user");
        }
    }
}

void Client::abort()
{
    if (!impl_ || impl_->finished) {
        return;
    }
    impl_->finished = true;
    impl_->watchdog.cancel();
    impl_->reconnectTimer.cancel();
    impl_->sends.clear();
    impl_->linkToSend.clear();
    if (impl_->data) {
        impl_->data->close();
    }
    if (impl_->control) {
        impl_->control->close();
    }
    if (impl_->onDone) {
        Outcome o;
        o.ok = false;
        o.summary = "中止";
        o.status = Status::Fail(ErrorCode::kCancelled, "aborted");
        auto cb = std::move(impl_->onDone);
        impl_->onDone = nullptr;
        cb(o);
    }
}

const std::string& Client::assignedId() const noexcept
{
    return impl_->assignedId;
}

// ---------------------------------------------------------------------------
// 本地归档（不联网）
// ---------------------------------------------------------------------------

bool Client::createArchive(const std::vector<std::string>& sources, const std::string& archivePath, std::string& err)
{
    filestore::StdFileStore store;
    std::vector<filestore::ArchiveItem> items;
    for (const auto& src : sources) {
        std::error_code ec;
        const std::filesystem::path p(src);
        const auto name = p.filename().string();
        if (name.empty()) {
            continue;
        }

        // 目录要展开成条目：archiver 只认 (sourcePath, entryName) 列表。
        // 包内路径相对**各源的父目录**，所以包里有顶层目录——与"取回目录"
        // 那种无顶层的包形状相反，解压时要配 unpackArchive(path, false)。
        if (std::filesystem::is_directory(p, ec)) {
            filestore::ArchiveItem dirItem;
            dirItem.sourcePath = src;
            dirItem.entryName = name + "/";
            items.push_back(std::move(dirItem));

            std::function<void(const std::string&, const std::string&)> walk = [&](const std::string& absDir,
                                                                                   const std::string& prefix) {
                std::vector<filestore::DirEntry> sub;
                if (!store.list(absDir, false, sub).ok()) {
                    return;
                }
                for (const auto& e : sub) {
                    const std::string childAbs = store.join(absDir, e.name);
                    const std::string childRel = prefix + "/" + e.name;
                    if (e.isDir) {
                        filestore::ArchiveItem d;
                        d.sourcePath = childAbs;
                        d.entryName = childRel + "/";
                        items.push_back(std::move(d));
                        walk(childAbs, childRel);
                        continue;
                    }
                    filestore::ArchiveItem f;
                    f.sourcePath = childAbs;
                    f.entryName = childRel;
                    items.push_back(std::move(f));
                }
            };
            walk(src, name);
            continue;
        }

        filestore::ArchiveItem item;
        item.sourcePath = src;
        item.entryName = name;
        items.push_back(std::move(item));
    }

    if (items.empty()) {
        err = "没有可压缩的条目";
        return false;
    }

    filestore::TarXzArchiver archiver(store);
    filestore::ArchiveOptions options;
    std::vector<std::string> skipped;
    const auto st = archiver.create(archivePath, items, options, skipped);
    if (!st.ok()) {
        err = st.message;
        return false;
    }
    return true;
}

std::string Client::unpackArchive(const std::string& archivePath, bool intoSubdir)
{
    static const std::string kSuffix = ".tar.xz";
    if (archivePath.size() <= kSuffix.size() ||
        archivePath.compare(archivePath.size() - kSuffix.size(), kSuffix.size(), kSuffix) != 0) {
        return {};
    }

    filestore::StdFileStore store;
    const std::filesystem::path pack(archivePath);
    const std::string name = pack.filename().string();
    const std::string dirName = name.substr(0, name.size() - kSuffix.size());
    const auto dest = intoSubdir ? (pack.parent_path() / dirName) : pack.parent_path();

    filestore::TarXzArchiver archiver(store);
    filestore::ArchiveOptions options;
    std::vector<std::string> extracted;
    std::vector<std::string> skipped;
    if (!archiver.extract(archivePath, dest.string(), options, extracted, skipped).ok()) {
        return {};
    }
    std::error_code ec;
    std::filesystem::remove(archivePath, ec);   // 包已经用完，留着只会越积越多
    return dest.string();
}

}   // namespace relayer::cli
