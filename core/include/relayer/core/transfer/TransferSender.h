#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "relayer/common/Status.h"
#include "relayer/core/transfer/SendWindow.h"
#include "relayer/core/transfer/TransferPayload.h"
#include "relayer/core/transfer/TransferPipeline.h"
#include "relayer/core/transfer/WorkerPool.h"
#include "relayer/filestore/IFileStore.h"

// 发送侧传输引擎（PROTOCOL.md §9.4 - §9.8）。
//
// 职责边界：**只管"哪一块该在什么时候被读出来"**，不碰 socket、不碰帧。
// 帧的编码与发送由上层（Session / app）做——它才知道帧头该填什么 sessionId、
// 走哪条连接、要不要加密。
//
// 这样切的好处是：这一层的所有状态都能用"一个内存文件 + 手动驱动"来测。
// 真正难测的部分（网络时序、重连、半开连接）留在上层，而那一层本来就该用
// 集成测试覆盖。
//
// 流水线形态（异步三阶段）：
//
//   调度（strand 上）        读盘（WorkerPool）           上层发帧
//   ─────────────────        ──────────────────           ─────────
//   pump()            ──►    read at offset       ──►     takeReadyChunks()
//   applyAck() 腾窗口  ◄──   onChunkReady()               编码 + 发送
//
// 关键点：**读盘不占 strand**。一次 256 KiB 的 read 在慢盘上也要几毫秒，
// 而 strand 串行执行——占着它会把心跳、收帧、超时判定全部卡住（见 WorkerPool.h）。

namespace relayer::core::transfer {

// 一块读出来的数据，连同它的块号。
//
// chunkIndex 必须跟着缓冲区走：读盘是异步的，完成顺序和提交顺序无关。
// 只传 buffer 的话，完成回调里根本不知道这是第几块——而这个信息猜不出来。
struct ReadChunk {
    std::uint32_t chunkIndex = 0;
    std::vector<char> data;

    // 这一块的 `data` 是**压缩过**的（zlib 流），不是原文。
    //
    // 压缩在读盘线程上做完（见 TransferSender），不在 io 线程上：deflate
    // 一块 256 KiB 是毫秒级的 CPU 活，压在 io 线程上会让心跳和 ACK 一起
    // 停摆——那正是"传输期间界面像死了一样"的老毛病。
    bool compressed = false;
};

// PostFn（投递函数）定义在 TransferPipeline.h——它与接收侧共用，
// 不该由本文件拥有，否则 TransferReceiver 要用它就得引入整个发送侧。

// 默认在飞字节配额。
//
// 12 MiB 的依据：它是"一个 RTT 内能被填满、又不至于吃太多内存"的折中，
// 同时必须明显小于接收端的 kDefaultMaxBufferedChunks（64 块 × 256 KiB =
// 16 MiB）。两边贴边时，接收端刚收完一个窗口缓冲就满了，紧接着到的块会被
// acceptChunk 判 kBusy 而丢弃（那边不回 ACK），只能等重传超时——实测窗口
// 64 块时 1GB 出现 21 次重传、吞吐掉到 212；改成 48 块后零重传、227。
//
// **写成具名常量而不是直接塞进结构体默认值**：注释里到处要引用"48 块"
// "12 MiB"这些推算结果，数字散在注释里必然漂移（这个文件就漂过一轮，
// 值改成 12 MiB 之后注释还写着 4 MiB）。有了名字，注释可以写常量名，
// 换算关系由 TransferDefaultsTest 钉住。
inline constexpr std::size_t kDefaultWindowBytes = 12u * 1024 * 1024;

// 同时在读盘的任务上限。它与窗口是两个独立约束：
// 窗口管"允许多少块没被确认"，这里管"允许多少块同时在磁盘上排队"。
//
// 分开是因为两者瓶颈不同：网络慢时窗口先满，磁盘慢时这里先满。
// 合成一个数的话，慢盘场景下窗口会被读盘任务占满，而窗口本该描述网络在飞量。
//
// 16 与默认窗口 48 块匹配：两三批就能填满一个窗口。
inline constexpr std::uint32_t kDefaultMaxReadInFlight = 16;

class TransferSender
{
public:
    struct Config {
        // 发送方切块大小。接收方从描述里读，本字段对它无意义。
        //
        // 默认 256 KiB（见 kDefaultChunkSize 的说明）：块的大小直接决定
        // "一帧数据要占住 TCP 写队列多久"，也就决定了控制帧（取消/收尾）
        // 最坏要排多久。大块只在小文件、低延迟场景下略有优势，代价是
        // 取消变钝和内存峰值，不值得做默认值。
        //
        // 测试与小文件场景仍可调小——256 KiB 意味着 2 MB 的文件有 8 块，
        // 刚好够测乱序、续传、背压；要更细就显式给 1 KiB。
        std::uint32_t chunkSize = kDefaultChunkSize;

        // 分块重传的超时。超过这么久没收到某块的 ACK，就当它丢了。
        //
        // 默认块在慢链路上可能真要几秒才传完，所以不能设得太短；
        // 但太长又会让丢包恢复变钝。3 秒是个经验值。
        std::chrono::milliseconds retransmitTimeout{3000};

        // 发出 kFileRequestSend 后等对端应答的上限。
        //
        // 没有这个上限时，对端进程没起、请求帧丢了、或者对端压根不理这条
        // 会话，发送方会永远停在"等应答"上——重传超时管不到（此时一块都
        // 没发过），用户看到的是一个永远 0% 的进度条。
        //
        // 30 秒是给"对端正在校验旧残片"留的余量：接收方 open() 里可能要
        // 扫一遍残片算续传点，大文件上不算快。
        std::chrono::milliseconds answerTimeout{30000};

        // 收尾握手的超时。对端算 Merkle 根可能较慢（要整读一遍文件）。
        std::chrono::milliseconds finalizeTimeout{60000};

        // 接收方覆盖策略：目标已存在时先删掉再收（而不是拒绝）。
        //
        // 为什么默认关：TransferReceiver::open 拒绝覆盖是刻意的——"要不要
        // 覆盖用户的文件"是上层策略，本层默认只做不会错的事。但默认拒绝
        // 在"反复把同一个文件发到对方同一个目录"这个核心场景下会变成
        // 死局：第二次发送永远失败，除非用户手动清落点目录。
        //
        // 所以开关交到调用方手上：CLI 用 --overwrite 显式给，GUI 由界面
        // 开关决定。打开之后"先删目标"是**调用方授权过的显式动作**，
        // 与"传输过程中的静默副作用"是两回事；删除失败（文件被占用等）
        // 照常报 kNotWritable，不会吞错误。
        bool overwriteExisting = false;

        // 在飞数据的字节配额。窗口的块数由它在 open() 时换算：
        // windowChunks = max(1, windowBytes / chunkSize)。
        //
        // 为什么按字节而不是按块数：吞吐取决于"管道里有多少字节"，
        // 而取消延迟取决于"最后一帧什么时候能发出去"，后者由块大小决定。
        // 把这两件事分开，才能既保持吞吐又缩短控制帧的等待——块从 4 MiB
        // 降到 256 KiB 时，同样是 12 MiB 在飞，块数自动从 3 变成 48。
        //
        // 取值与约束见 kDefaultWindowBytes 的说明（默认 256 KiB 块下是 48 块）。
        std::size_t windowBytes = kDefaultWindowBytes;

        // 显式指定窗口块数。非 0 时**覆盖** windowBytes 的换算结果。
        //
        // 测试需要精确控制"同时有几块在飞"（比如验证背压、乱序、续传），
        // 按字节换算会让块数随 chunkSize 漂移，用例就不可复现了。
        std::uint32_t windowChunks = 0;

        // 同时在读盘的任务数。它决定"一次 tick 最多能备出多少块"。
        // 太小会让每批发不满窗口，太大只是把内存里未发的块堆高。
        // 取值理由见 kDefaultMaxReadInFlight。
        std::uint32_t maxReadInFlight = kDefaultMaxReadInFlight;

        // 压缩块载荷（PROTOCOL.md §9.4.2）。默认关。
        //
        // 关着的时候多出来的只是一个 if：不做压缩、不置标志位、帧格式与
        // 老版本完全一致。
        //
        // 打开之后**只影响线上字节数**：分块、窗口、ACK、Merkle 校验全都
        // 按原文算——根是对原始内容建的，压缩只是为了少占带宽。这也是它
        // 能随手开关的原因。
        bool compress = false;

        // 复用读流时，隔多久确认一次"源文件还是那个文件"。
        //
        // 读盘任务**按线程复用一条已打开的流**（见 StreamEntry 的说明）：每块
        // open 一次实测 0.21ms，而复用只需 0.002ms 的 seek。复用要防着"传输
        // 期间文件被换成同名的另一个"，校验靠 stat——但 Windows 上一次 stat
        // 要 0.9ms（内部四次元数据查询），比 open 还贵。所以校验节流：默认
        // 500ms 一次，文件被换掉后最多半秒内发现。
        //
        // 0 表示每块都校验。给测试用：它把"读着读着文件没了/被换了"变成
        // 确定性行为，生产里不必这么保守。
        std::chrono::milliseconds streamRecheck{500};
    };

    // 不拥有任何东西；store 与 pool 的生命周期必须覆盖本对象。
    //
    // 分成两个重载而不是 `Config config = {}`：后者在 GCC 上对"带默认成员
    // 初始化器的聚合类型"会推导失败（could not convert from init-list）。
    TransferSender(filestore::IFileStore& store, WorkerPool& pool);
    TransferSender(filestore::IFileStore& store, WorkerPool& pool, Config config);

    ~TransferSender();

    TransferSender(const TransferSender&) = delete;
    TransferSender& operator=(const TransferSender&) = delete;

    // 打开源文件并计算块数。
    //
    // 这里**不**计算整文件 SHA-256 或 Merkle 根：那是 O(文件大小) 的活，
    // 见 computeDigest()。在 open() 里同步算的话，一个 10GB 的文件会让
    // 构造过程假死。
    [[nodiscard]] Status open(std::string_view sourcePath, std::uint32_t chunkSize);

    [[nodiscard]] std::uint32_t totalChunks() const noexcept;
    [[nodiscard]] std::uint32_t chunkSize() const noexcept;
    [[nodiscard]] std::uint64_t totalSize() const noexcept;

    // 把窗口里能发的块都提交去读盘，读完通过 post 投回。
    //
    // 返回本次提交的任务数。为 0 有三种可能，调用方不该用它判断"是否该等"：
    //   - 窗口满了（等 ACK）
    //   - 没有待发的块（全在飞或全已确认）
    //   - 读盘队列满了（WorkerPool 背压）
    // 该等的时候用 hasWork() 判断。
    //
    // 读完的块进入内部队列，由 takeReadyChunks() 取走。
    std::uint32_t pump(const PostFn& post);

    // 取走已读好、还没交给上层的块。
    //
    // 之所以要"取走"这一步而不是在读盘完成时直接回调上层：上层发帧是异步的
    // （async_write 也可能排队），直接回调会让它的节奏被读盘节奏牵着走。
    // 给一个队列，上层可以按自己的节奏消费。
    [[nodiscard]] std::vector<ReadChunk> takeReadyChunks();

    // 读盘完成的内部入口（由 pump 提交的任务通过 PostFn 投回后调用）。
    //
    // public 是因为投递的是裸回调，测试需要手动驱动它来避免依赖线程时序。
    // 正常使用中不该直接调用。
    void onChunkReady(ReadChunk chunk);

    // 是否还有活要干：有块待发、有块在读，或有块读好了没被取走。
    [[nodiscard]] bool hasWork() const;

    // 读盘在飞的任务数。**仅用于诊断**（吞吐剖面），不要用它做调度决策
    // ——需要判断"该不该等"用 hasWork()。
    [[nodiscard]] std::size_t pendingReads() const;

    // 窗口块数。只用于诊断：它决定"一轮窗口能装多少"，
    // 而吞吐 ≈ 窗口块数 ÷ ACK 往返周期。块大小看 chunkSize()（已有）。
    [[nodiscard]] std::uint32_t windowChunks() const noexcept;

    // 已读好、等待发出的块数。诊断用。
    [[nodiscard]] std::size_t readyCount() const;

    // 收到 ACK。
    void applyAck(const ChunkAck& ack);

    // 所有**在飞**的块号（升序）。用于"过一遍重传定时器"。
    //
    // "在飞"按链路上的事实定义：数据**已经交给上层去发**。窗口里的 kInflight
    // 比这个宽——takeNextBatch 提交读盘时就把块标上了，那时数据还在磁盘上。
    // 这一层比调用方更清楚区别（reading_ / ready_ 在它手里），所以差额在这里
    // 扣掉，而不是让调用方去猜。不扣会让重传定时器把"正在重新读盘的重传块"
    // 当成"又超时了"，同一个块被反复入队重发。
    //
    // 转发到 SendWindow 的同名方法取候选，本层不再重新定义窗口语义。之所以
    // 不直接把 window_ 暴露出去，是因为窗口里还有 pending / acked 那些状态，
    // 上层不该看见——它只该知道"哪些块我已经发出去在等回音"。
    [[nodiscard]] std::vector<std::uint32_t> outstandingChunks() const;

    // 把在飞超时的块标记为待重传。返回被标记的块数。
    //
    // 时间判定在上层：SendWindow 刻意不认识时间，而"多久算超时"取决于
    // 链路质量，那是上层才知道的事。
    std::uint32_t markRetransmit(const std::vector<std::uint32_t>& chunks);

    // 取消：把所有在读和在飞的块归还窗口，清空就绪队列。取消后不可复用。
    void cancelAll();

    // 全部块已确认。
    [[nodiscard]] bool done() const noexcept;

    [[nodiscard]] std::uint32_t ackedChunks() const noexcept;

    // 累计取出用于重传的块次。转发 SendWindow 的同名计数。
    //
    // 丢包场景下它应当约等于"真正丢掉的块数"。若它约等于总块数，说明重传
    // 退化成了全量重发——那时内容仍然正确，只有这个数字能看出来。
    [[nodiscard]] std::uint32_t retransmittedChunks() const noexcept;

    // 读盘失败时记住的错误。非 Ok 时调用方应当取消整个传输。
    // 返回副本而不是引用：内部有锁，返回引用会让调用方拿到一个随时
    // 可能被 worker 改写的对象。
    [[nodiscard]] Status readError() const;

    // ---- 完成握手需要的信息 ----

    struct DigestResult {
        std::string merkleRootHex;   // 空表示失败
        std::string sha256Hex;
        Status status;
    };

    // 异步计算 Merkle 根与整文件 SHA-256（单遍读，两个摘要一起算）。
    //
    // 完成回调在 WorkerPool 线程上执行，**调用方负责投回 strand**——本类
    // 不知道 io_context 在哪，乱投会把回调扔到没有同步保护的地方。
    [[nodiscard]] Status computeDigest(std::function<void(DigestResult)> onDone);

    // 同步算一遍摘要，仅用于测试与小文件。大文件请走 computeDigest。
    [[nodiscard]] DigestResult computeDigestSync();

private:
    [[nodiscard]] std::uint64_t offsetOf(std::uint32_t chunkIndex) const noexcept;
    [[nodiscard]] std::uint32_t lengthOf(std::uint32_t chunkIndex) const noexcept;

    // 读盘失败时，把这一块从 reading_ 摘掉并归还窗口。
    void onChunkReadyInternalFailure(std::uint32_t chunkIndex);

    filestore::IFileStore& store_;
    WorkerPool& pool_;
    Config config_;

    std::string sourcePath_;
    std::uint32_t chunkSize_ = 0;
    std::uint64_t totalSize_ = 0;
    std::uint32_t totalChunks_ = 0;

    std::unique_ptr<SendWindow> window_;

    // ---- 跨线程共享的部分 ----
    //
    // worker 线程上跑的任务会碰这几个成员，所以它们必须加锁：
    //
    //   mu_         保护下面全部字段
    //   reading_    提交出去、还没回来的块
    //   ready_      读好了、还没被取走的块
    //   readError_  第一个读盘错误（worker 写、strand 读）
    //
    // 早先这里没锁，症状是偶发堆损坏：worker 在 push_back 时另一个线程
    // 正在 swap，vector 的内部指针被写坏。而它只在"传输正好跑到一半"
    // 时出现，单跑某条用例几乎撞不到。
    mutable std::mutex mu_;
    std::vector<std::uint32_t> reading_;
    std::vector<ReadChunk> ready_;
    Status readError_;

    // readError_ 的**无锁镜像**，只放错误码不放消息。
    //
    // pump() / hasWork() 每次 tick 都要问"还能不能继续"，而 readError_ 是带
    // std::string 的 Status——不进锁读它就是数据竞争（worker 正在赋值时读到
    // 半个 std::string 是 UB）。但为此进一次锁也不划算。
    //
    // 所以错误码单独放一个原子：热路径只 load 它，真要拿消息（上层报错）
    // 才进锁读 readError_。写入顺序是"先写消息、再发错误码"，这样看到非
    // kOk 的读者进锁后一定能读到已经填好的消息。
    std::atomic<ErrorCode> readErrorCode_{ErrorCode::kOk};

    // 还在执行（或排队等待执行）的任务数。
    //
    // 析构时必须等它归零：任务体里捕获了 this，越过本对象生命周期之后就
    // 是 use-after-free。这与 WorkerPool 的"等正在跑的、丢排队的"语义
    // 叠加，才能保证安全——池子保证不等排队任务，所以这里只等已经开始的。
    //
    // 归零的等待用 doneMu_ + doneCv_ 而不是自旋：早先是
    // `for(;;) { if (n == 0) break; std::this_thread::yield(); }`，在慢盘上
    // 转满一个核，工作线程卡住（网络盘掉线）时还会永久挂住——而它跑在
    // io 线程上，挂住的是整条事件循环。
    //
    // 减计数在 doneMu_ 里做、notify 放在锁外：先锁内减、再唤醒，能保证
    // "谓词判假 → 阻塞"与"减到 0 → 唤醒"之间不会丢唤醒。
    mutable std::mutex doneMu_;
    std::condition_variable doneCv_;
    std::atomic<std::uint32_t> runningTasks_{0};

    // 投递出去、还没执行的完成回调的"对象还在吗"闸门（见 TransferPipeline.h）。
    //
    // 与上面那组计数解决的不是同一件事：runningTasks_ 只覆盖**任务体**，
    // 而任务把回调 post 出去之后就把自己算完了。析构返回时队列里可能还躺着
    // 一个捕获 this 的闭包，它执行时对象已经没了——实测就是这么崩的。
    std::shared_ptr<LifetimeGate> gate_ = std::make_shared<LifetimeGate>();

    // ---- 每线程复用一条读流 ----
    //
    // 每块都 openRead 一次，实测 open 占 0.21ms / 一次读盘任务 0.55ms，而
    // seek 只要 0.002ms——也就是说四成的时间花在"把文件重新打开一遍"上，
    // 真正读数据反而更便宜。文件在一次传输里不该变，所以按线程缓存一条流，
    // 任务之间只 seek 不 open。
    //
    // 为什么按线程而不是共享一条：流的位置是共享状态，多线程各自 seek+read
    // 会互相踩——读到的是别人的数据、长度还对，只有最终哈希能发现。每条线程
    // 一条流就不需要任何锁。
    //
    // 为什么还要校验"还是那个文件"：同一个路径可能在传输期间被换成同名的新
    // 文件。校验用 stat（比大小与 mtime），但**节流到每 500ms 一次**——实测
    // Windows 上一次 stat 要 0.9ms（内部是四次元数据查询），比原来每块 open
    // 的 0.2ms 还贵，每块都做等于把省下的开销加倍还回去。所以校验是个兜底：
    // 文件被替换后最多半秒内发现。
    //
    // 句柄的寿命：传输对象活着期间源文件会一直被本进程只读打开（Windows 上
    // 这会挡住删除/改名）。**只有析构一处关**——cancelAll 不能关，因为取消
    // 拦不住已经在跑的那个读盘任务，它手里还握着裸指针。
    struct StreamEntry {
        std::thread::id thread;
        std::uint64_t size = 0;
        std::int64_t mtime = 0;
        std::unique_ptr<filestore::IReadStream> stream;
        // 上一次确认"文件还是那个文件"的时刻。校验要花钱（见下），不能每块都做。
        std::chrono::steady_clock::time_point checkedAt;
    };

    // 取本线程可用的读流：命中缓存直接复用（**调用方负责 seek 到目标偏移**），
    // 否则新建一条。返回裸指针，所有权在缓存里，统一由 closeCachedStreams 关。
    // 失败返回 nullptr 并置 st。
    [[nodiscard]] filestore::IReadStream* acquireReadStream(Status& st, bool& reused);

    // 关掉所有缓存的流。只在析构里调用（取消时不能关：见上面句柄寿命那段）。
    void closeCachedStreams();

    std::mutex streamsMu_;
    std::vector<StreamEntry> streams_;

    bool opened_ = false;
};

}   // namespace relayer::core::transfer
