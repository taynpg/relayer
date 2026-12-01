#include "relayer/core/transfer/TransferSender.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>

#include "relayer/common/compress/Deflate.h"
#include "relayer/common/crypto/Sha256.h"
#include "relayer/core/transfer/MerkleTree.h"

namespace relayer::core::transfer {

namespace {

// 读盘任务的分段计时（临时，RELAYER_PROF=1 打开）。与 TransferPeer.cpp 里
// 那份同源：这里只量"一块数据从提交到就绪"的三段，用来回答"每块 4ms 到底
// 花在 open、seek 还是 read 上"。
using ReadClock = std::chrono::steady_clock;

struct ReadProf {
    bool on = std::getenv("RELAYER_PROF") != nullptr;
    std::uint64_t tasks = 0;
    std::uint64_t openNs = 0;
    std::uint64_t seekNs = 0;
    std::uint64_t readNs = 0;
    // 从任务开始到结束的墙钟（含锁竞争），用来和上面三段之和对比。
    std::uint64_t totalNs = 0;
    // 复用了线程缓存流 / 新开了一条流的次数。两者之比就是缓存省下的
    // open 次数——全是 0 说明缓存在真实链路上没生效。
    std::uint64_t reusedStreams = 0;
    std::uint64_t openedStreams = 0;

    ~ReadProf()
    {
        if (!on || tasks == 0) {
            return;
        }
        const double n = static_cast<double>(tasks);
        std::fprintf(
            stderr, "[prof] read: tasks=%.0f 每块均 open=%.3fms seek=%.3fms read=%.3fms total=%.3fms 复用/新开=%.0f/%.0f\n", n,
            static_cast<double>(openNs) / 1e6 / n, static_cast<double>(seekNs) / 1e6 / n, static_cast<double>(readNs) / 1e6 / n,
            static_cast<double>(totalNs) / 1e6 / n, static_cast<double>(reusedStreams), static_cast<double>(openedStreams));
        std::fflush(stderr);
    }
};

ReadProf& readProf()
{
    static ReadProf p;
    return p;
}

std::uint64_t since(ReadClock::time_point t0)
{
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(ReadClock::now() - t0).count());
}

}   // namespace

filestore::IReadStream* TransferSender::acquireReadStream(Status& st, bool& reused)
{
    reused = false;
    const auto tid = std::this_thread::get_id();
    const auto now = ReadClock::now();

    // 文件有没有被换掉的确认间隔。0 表示每块都确认（测试用）。
    const auto recheckInterval = config_.streamRecheck;

    // 命中判断：本线程上次用的那条流还在，且（刚确认过或这次确认仍然）是同
    // 一个文件，就直接复用。不校验等于假设"传输期间源文件不会被替换"——
    // 用户完全可能在发送过程中把文件删了重下，那时接着读旧句柄会读到已经
    // 不存在的旧内容。
    {
        std::lock_guard<std::mutex> lock(streamsMu_);
        for (auto& e : streams_) {
            if (e.thread != tid) {
                continue;
            }
            if (e.stream) {
                if (now - e.checkedAt < recheckInterval) {
                    reused = true;
                    st = Status::Ok();
                    return e.stream.get();
                }
                const auto fs = store_.stat(sourcePath_);
                if (fs.exists && !fs.isDir && fs.size == e.size && fs.mtime == e.mtime) {
                    e.checkedAt = now;
                    reused = true;
                    st = Status::Ok();
                    return e.stream.get();
                }
                // 文件变了：关掉旧句柄，走下面的重建。
                e.stream.reset();
            }
            break;
        }
    }

    // open 放在锁外：它要百微秒，持锁会让所有读盘线程排队。
    auto stream = store_.openRead(sourcePath_, st);
    if (!stream) {
        return nullptr;
    }

    // stat 放在 open 之后：拿它当"这一版文件"的标记。取在 open 之前的话，
    // 恰好在两者之间被替换的文件会带着旧标记进缓存，下一次命中判断就认错了。
    const auto fs = store_.stat(sourcePath_);

    std::lock_guard<std::mutex> lock(streamsMu_);
    for (auto& e : streams_) {
        if (e.thread == tid) {
            e.size = fs.size;
            e.mtime = fs.mtime;
            e.stream = std::move(stream);
            e.checkedAt = now;
            return e.stream.get();
        }
    }

    StreamEntry entry;
    entry.thread = tid;
    entry.size = fs.size;
    entry.mtime = fs.mtime;
    entry.stream = std::move(stream);
    entry.checkedAt = now;
    streams_.push_back(std::move(entry));
    return streams_.back().stream.get();
}

void TransferSender::closeCachedStreams()
{
    std::lock_guard<std::mutex> lock(streamsMu_);
    streams_.clear();
}

TransferSender::TransferSender(filestore::IFileStore& store, WorkerPool& pool) : TransferSender(store, pool, Config{})
{
}

TransferSender::TransferSender(filestore::IFileStore& store, WorkerPool& pool, Config config)
    : store_(store), pool_(pool), config_(config)
{
    // 窗口块数在 open() 里按 windowBytes 换算（那一刻才知道 chunkSize），
    // 这里只保证读盘上限至少为 1：0 会让 pump 一块也提交不出去。
    if (config_.maxReadInFlight == 0) {
        config_.maxReadInFlight = 1;
    }
}

TransferSender::~TransferSender()
{
    // 第一步：关上回调闸门（见 TransferPipeline.h 的 LifetimeGate）。
    //
    // 顺序不能反。析构只等得住"在跑的任务"，等不住"已经 post 出去、还没执行
    // 的回调"——那些闭包躺在 io 队列里，不属于任何线程。先把闸门关上，
    // 之后执行的闭包只会看到"已关"然后返回，一次也不碰 this。
    //
    // 如果此刻正有一个回调持着这把锁在跑 onChunkReady，这里会等它跑完
    // （它持锁期间我们进不来），所以不存在"边析构边改成员"的交叠。
    {
        const std::lock_guard<std::mutex> gateLock(gate_->mu);
        gate_->open = false;
    }

    // 再等任务体退出：任务体里直接捕获了 this（读写 readError_、mu_），
    // 越过本对象生命周期就是 use-after-free。
    //
    // 只等"已经开始"的（runningTasks_ 在任务体入口才加），不等还排在池子
    // 队列里的——那些由 WorkerPool 的 stop() 丢弃，符合"取消时不该再写盘"
    // 的语义。两个契约叠起来才既不悬空、又不拖时间。
    //
    // 注意这里不能先 stop() 整个池子：池子是调用方的，可能还在服务别的
    // 传输（多任务并行是设计目标）。本类只有"别让我的任务活着越过我"
    // 这一项责任。
    std::unique_lock<std::mutex> lock(doneMu_);
    doneCv_.wait(lock, [this] { return runningTasks_.load(std::memory_order_acquire) == 0; });

    // 关掉线程缓存的读流。到这里已经没有任务在跑了（上面刚等到 0），所以
    // 不会有人还握着那条流的裸指针。放在析构里而不是 cancelAll：取消时
    // 在跑的那个任务拦不住，它手里的指针会悬空。
    //
    // 不关的代价是 Windows 上源文件一直被本进程占着（挡删除/改名），
    // 而传输对象的寿命就是一次传输，析构即释放。
    closeCachedStreams();
}

Status TransferSender::open(std::string_view sourcePath, std::uint32_t chunkSize)
{
    if (opened_) {
        return Status::Fail(ErrorCode::kInvalidPath, "sender already open");
    }

    // 块大小的合法性在这里判一次。validateDesc 里也有同样的规则，但那是给
    // "收到的描述"用的；这里是"自己构造描述"，两处规则必须一致——所以直接
    // 复用常量，不复制魔法数字。
    if (chunkSize < kMinChunkSize || chunkSize > kMaxChunkSize || chunkSize % kChunkSizeAlignment != 0) {
        return Status::Fail(ErrorCode::kInvalidPath, "chunk size out of range or misaligned");
    }

    const auto st = store_.stat(sourcePath);
    if (!st.exists) {
        return Status::Fail(ErrorCode::kNotFound, "source file does not exist");
    }
    if (st.isDir) {
        // 目录要由上层先打包。传输层只认单个文件，不在这里偷偷处理目录树。
        return Status::Fail(ErrorCode::kInvalidPath, "source is a directory, archive it first");
    }
    if (!st.readable) {
        return Status::Fail(ErrorCode::kPermissionDenied, "source file is not readable");
    }

    sourcePath_ = std::string(sourcePath);
    chunkSize_ = chunkSize;
    totalSize_ = st.size;
    totalChunks_ = chunkCountFor(totalSize_, chunkSize_);

    // 窗口块数：显式指定的优先，否则按字节配额换算。
    //
    // 换算放在这里而不是构造函数里：构造函数还不知道 chunkSize，而"4 MiB
    // 在飞"要在知道块大小之后才能落成块数。
    //
    // 上限 65536 是防御性的：windowBytes 是可配置的，块又能小到 1 KiB，
    // 两者相乘会让窗口大得毫无意义（并让 SendWindow 的位图失控）。
    std::uint32_t effectiveWindowChunks = config_.windowChunks;
    if (effectiveWindowChunks == 0) {
        const std::size_t byBytes = config_.windowBytes / chunkSize;
        const std::size_t clamped = std::min<std::size_t>(std::max<std::size_t>(byBytes, 1), 65536);
        effectiveWindowChunks = static_cast<std::uint32_t>(clamped);
    }

    window_ = std::make_unique<SendWindow>(totalChunks_, effectiveWindowChunks);
    opened_ = true;

    return Status::Ok();
}

std::uint32_t TransferSender::totalChunks() const noexcept
{
    return totalChunks_;
}

std::uint64_t TransferSender::totalSize() const noexcept
{
    return totalSize_;
}

std::uint64_t TransferSender::offsetOf(std::uint32_t chunkIndex) const noexcept
{
    return static_cast<std::uint64_t>(chunkIndex) * chunkSize_;
}

std::uint32_t TransferSender::lengthOf(std::uint32_t chunkIndex) const noexcept
{
    // 一堆块的长度上限就是 chunkSize（≤ 4 MiB），所以收窄到 u32 是安全的。
    // 但 chunkIndex 越界时 chunkLengthAt 会返回 0，这个也要保住——不能
    // 因为收窄把"越界"变成一个奇怪的巨大长度。
    return static_cast<std::uint32_t>(chunkLengthAt(chunkIndex, totalSize_, chunkSize_));
}

TransferSender::DigestResult TransferSender::computeDigestSync()
{
    // 分段并行算叶子哈希，再用同一份 computeRoot 建树。
    //
    // **为什么值得并行**：这个函数要整读一遍文件。实测 256MB 单线程
    // 837ms，占端到端时间的 1/3；而叶子哈希之间毫无依赖——第 i 块的哈希
    // 只取决于第 i 块的内容。分成 n 段各读各的顺序区间，8 线程下就是 8 倍。
    //
    // 为什么按"连续区间"分而不是"抢块号"：连续区间让每个线程只 seek 一次、
    // 之后顺序读，磁盘预读能生效；抢块号会让四个线程在同一片区域里随机
    // 跳，反而更慢。
    //
    // 为什么用 std::thread 而不是 WorkerPool：本函数自己就跑在池里的一个
    // 线程上，再往同一个池提交 n 个子任务并等它们回来是嵌套等待——池小的时候
    // 直接死锁（注释见 computeDigestSync 的老版本）。独立线程没有这个耦合。
    DigestResult out;

    if (!opened_) {
        out.status = Status::Fail(ErrorCode::kUnknown, "computeDigestSync before open");
        return out;
    }

    const std::uint32_t chunks = chunkCountFor(totalSize_, chunkSize_);
    if (chunks == 0) {
        out.merkleRootHex = toHex(emptyRoot());
        out.status = Status::Ok();
        return out;
    }

    std::vector<crypto::Sha256::Digest> leaves(chunks);

    unsigned hw = std::thread::hardware_concurrency();
    if (hw == 0) {
        hw = 2;
    }
    // 上限 8：再多的收益被内存带宽吃掉，而且本进程里还有传输线程在跑。
    unsigned workers = std::min<unsigned>(hw, 8u);
    if (workers > chunks) {
        workers = chunks;
    }

    std::atomic<bool> failed{false};
    Status firstError;
    std::mutex errMu;

    auto recordFailure = [&failed, &firstError, &errMu](Status st) {
        std::lock_guard<std::mutex> lock(errMu);
        if (!failed.load(std::memory_order_relaxed)) {
            firstError = std::move(st);
            failed.store(true, std::memory_order_relaxed);
        }
    };

    auto runRange = [this, &leaves, &failed, &recordFailure](std::uint32_t begin, std::uint32_t end) {
        Status openStatus;
        auto in = store_.openRead(sourcePath_, openStatus);
        if (!in) {
            recordFailure(openStatus.ok() ? Status::Fail(ErrorCode::kIoError, "open source for digest failed") : openStatus);
            return;
        }
        if (auto st = in->seek(static_cast<std::uint64_t>(begin) * chunkSize_); !st.ok()) {
            recordFailure(std::move(st));
            return;
        }

        std::vector<char> buf(chunkSize_);
        for (std::uint32_t i = begin; i < end; ++i) {
            if (failed.load(std::memory_order_relaxed)) {
                return;
            }
            const auto len = static_cast<std::size_t>(chunkLengthAt(i, totalSize_, chunkSize_));
            std::size_t got = 0;
            while (got < len) {
                Status st;
                const auto n = in->read(buf.data() + got, len - got, st);
                if (!st.ok()) {
                    recordFailure(std::move(st));
                    return;
                }
                if (n == 0) {
                    // 文件在算摘要期间变短了。这是真错误：继续算出来的根
                    // 与描述里声明的不一致，只会更难查。
                    recordFailure(Status::Fail(ErrorCode::kIoError, "source file shrank during digest"));
                    return;
                }
                got += n;
            }
            leaves[i] = leafHash(buf.data(), len, chunkSize_);
        }
    };

    if (workers <= 1) {
        runRange(0, chunks);
    } else {
        std::vector<std::thread> threads;
        threads.reserve(workers);
        for (unsigned t = 0; t < workers; ++t) {
            const auto begin = static_cast<std::uint32_t>(static_cast<std::uint64_t>(chunks) * t / workers);
            const auto end = static_cast<std::uint32_t>(static_cast<std::uint64_t>(chunks) * (t + 1) / workers);
            threads.emplace_back(runRange, begin, end);
        }
        for (auto& th : threads) {
            th.join();
        }
    }

    if (failed.load(std::memory_order_relaxed)) {
        out.status = std::move(firstError);
        return out;
    }

    out.merkleRootHex = toHex(computeRoot(leaves));
    out.status = Status::Ok();
    return out;
}

Status TransferSender::computeDigest(std::function<void(DigestResult)> onDone)
{
    if (!opened_) {
        return Status::Fail(ErrorCode::kUnknown, "computeDigest before open");
    }
    if (!onDone) {
        return Status::Fail(ErrorCode::kInvalidPath, "computeDigest needs a callback");
    }

    // 摘要计算要整读一遍文件，绝不能跑在 strand 上。它和读盘共用线程池，
    // 所以会在几个块之内和读盘任务交错——那没问题，两者都只读不写。
    const bool accepted = pool_.submit([this, onDone = std::move(onDone)] { onDone(computeDigestSync()); });

    if (!accepted) {
        // 队列满不是"摘要算不出来"，而是"现在排不上"。调用方可以稍后重试。
        return Status::Fail(ErrorCode::kBusy, "worker pool is full, retry computeDigest later");
    }

    return Status::Ok();
}

std::uint32_t TransferSender::pump(const PostFn& post)
{
    if (!opened_ || !window_ || readErrorCode_.load(std::memory_order_acquire) != ErrorCode::kOk) {
        return 0;
    }

    // 读盘在飞的任务数上限。超过它就不该再提交——那会把"磁盘排队"
    // 转成"内存里堆满未读的块"。
    //
    // 必须加锁读：reading_ 同时被 worker 线程（onChunkReady）改写，裸读是
    // 数据竞争，而竞争在 Debug 下真的会读到不存在的长度。
    std::size_t readingCount = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        readingCount = reading_.size();
    }
    if (readingCount >= config_.maxReadInFlight) {
        return 0;
    }

    const auto budget = config_.maxReadInFlight - static_cast<std::uint32_t>(readingCount);
    auto batch = window_->takeNextBatch(budget);

    if (batch.empty()) {
        return 0;
    }

    std::uint32_t submitted = 0;

    for (auto idx : batch) {
        // 计数在**提交前**加：任务可能被另一个线程立刻取走开跑，
        // 提交后再加会让析构看到一个偏小的值。
        runningTasks_.fetch_add(1, std::memory_order_acq_rel);

        // 登记 reading_ 也必须**早于** submit。
        //
        // 反过来的写法（先 submit、返回后再 push）有个真实的丢块窗口：
        // 任务可能在这个线程执行到 push 之前就跑完、并把完成回调执行掉
        // （PostFn 是同步的时候是必然，生产里 io_context 已在别的线程空转
        // 时也够快）。那时 onChunkReady 在 reading_ 里找不到这一块，按
        // "取消后回来的块"丢掉——然后这里再把它 push 进去，它就永远留在
        // reading_ 里：读盘名额被一个不会回来的任务占着，块也永远不会
        // 被取走重发。实测症状是 10 块里只到 8-9 块、然后一直等。
        {
            std::lock_guard<std::mutex> lock(mu_);
            reading_.push_back(idx);
        }

        const auto accepted = pool_.submit([this, idx, post]() {
            auto& rp = readProf();
            const auto tTask = ReadClock::now();
            if (rp.on) {
                ++rp.tasks;
            }

            // 任务体退出时把计数还回去。用 RAII 而不是在每个 return 前
            // 手动减：这条函数里有五个出口，漏一个就是永久等待。
            //
            // 减到 0 时要唤醒析构里的 doneCv_。减计数放在 doneMu_ 里做：
            // 析构那边是"持锁判谓词 → 释放锁并阻塞"，两边都碰这把锁，
            // 就不存在"刚判完 0 不为真、还没阻塞就被唤醒"的空档。
            struct RunningGuard {
                std::atomic<std::uint32_t>& n;
                std::mutex& mu;
                std::condition_variable& cv;
                ~RunningGuard()
                {
                    {
                        std::lock_guard<std::mutex> lk(mu);
                        n.fetch_sub(1, std::memory_order_acq_rel);
                    }
                    cv.notify_all();
                }
            } guard{runningTasks_, doneMu_, doneCv_};

            ReadChunk chunk;
            chunk.chunkIndex = idx;
            chunk.data.resize(lengthOf(idx));

            // 失败路径统一走这里：记错误 + 归还窗口 + 通知上层。
            auto fail = [this, idx, &post](Status st) {
                {
                    std::lock_guard<std::mutex> lock(mu_);
                    if (readError_.ok()) {
                        readError_ = std::move(st);
                        // 消息先落地，再发错误码。顺序反过来的话，pump() 可能
                        // 看到非 kOk 就进锁读消息，读到的却还是空的。
                        readErrorCode_.store(readError_.code, std::memory_order_release);
                    }
                }
                if (post) {
                    // 闸门按值捕进闭包：闭包因此不依赖本对象的寿命，晚到只是
                    // 看到"已关"然后什么也不做。
                    auto gate = gate_;
                    post([this, gate, idx] {
                        if (LifetimeGuard g(gate); g.open()) {
                            onChunkReadyInternalFailure(idx);
                        }
                    });
                }
            };

            Status openStatus;
            const auto tOpen = ReadClock::now();
            bool reused = false;
            auto* in = acquireReadStream(openStatus, reused);
            if (rp.on) {
                rp.openNs += since(tOpen);
                if (reused) {
                    ++rp.reusedStreams;
                } else {
                    ++rp.openedStreams;
                }
            }
            if (in == nullptr) {
                // 读完的块不投递，只把错误记到 readError_。上层在
                // takeReadyChunks 之后检查 readError()。
                fail(openStatus.ok() ? Status::Fail(ErrorCode::kIoError, "open source for read failed") : openStatus);
                return;
            }

            // 每次都要 seek。即便复用的是本线程专属的流，它的位置也停在上一块
            // 的末尾而不是这一块的起点；而多个线程各有一条流，所以这里不存在
            // 互相踩位置的问题（共用一条流就会：读到别人的数据、长度还对，
            // 只有最终哈希能发现）。
            const auto tSeek = ReadClock::now();
            std::uint64_t seekSpent = 0;
            const auto seekStatus = in->seek(offsetOf(idx));
            if (rp.on) {
                seekSpent = since(tSeek);
                rp.seekNs += seekSpent;
            }
            (void)seekSpent;
            if (auto st = seekStatus; !st.ok()) {
                fail(std::move(st));
                return;
            }

            const auto tRead = ReadClock::now();
            std::size_t got = 0;
            while (got < chunk.data.size()) {
                Status st;
                const auto n = in->read(chunk.data.data() + got, chunk.data.size() - got, st);
                if (!st.ok()) {
                    fail(std::move(st));
                    return;
                }
                if (n == 0) {
                    fail(Status::Fail(ErrorCode::kIoError, "source file shrank while reading chunk " + std::to_string(idx)));
                    return;
                }
                got += n;
            }

            if (rp.on) {
                rp.readNs += since(tRead);
                rp.totalNs += since(tTask);
            }

            // 压缩就在这个线程上做——它已经是工作线程了。
            //
            // deflate 一块 256 KiB 是毫秒级；放到 io 线程上会让心跳、ACK、
            // 写队列一起排队，吞吐反而崩。读盘任务本来就有 16 个并发，
            // 压缩天然摊到这 16 个线程上。
            //
            // deflateBlock 对"压不动"的数据返回空，这里就按原样发：多一层
            // 压缩标志却只省几字节，是净亏损。
            if (config_.compress) {
                auto packed = compression::deflateBlock(chunk.data.data(), chunk.data.size());
                if (!packed.empty()) {
                    chunk.data = std::move(packed);
                    chunk.compressed = true;
                }
            }

            if (post) {
                // 同上：闭包必须自带闸门。这条是主路径，读盘完成就把块交给
                // 上层；对象已经析构时这块数据直接丢掉（上层已经不关心）。
                auto gate = gate_;
                post([this, gate, c = std::move(chunk)]() mutable {
                    if (LifetimeGuard g(gate); g.open()) {
                        onChunkReady(std::move(c));
                    }
                });
            }
        });

        if (!accepted) {
            // 提交失败，这个任务不会执行，计数要还回去。
            {
                std::lock_guard<std::mutex> lk(doneMu_);
                runningTasks_.fetch_sub(1, std::memory_order_acq_rel);
            }
            doneCv_.notify_all();

            // 刚才登记的那一项要撤掉。任务没被接受就绝不会跑，所以此刻
            // 不可能有它的完成回调在路上——撤除是安全的。
            {
                std::lock_guard<std::mutex> lock(mu_);
                const auto it = std::find(reading_.begin(), reading_.end(), idx);
                if (it != reading_.end()) {
                    reading_.erase(it);
                }
            }

            // 队列满：把**从这一块起**还没提交的都归还窗口，然后停手。
            //
            // 按顺序处理很重要：batch 是升序的，已经提交成功的前缀保持在
            // 在飞状态，失败位置及其之后全部退回待发。继续提交后面的块
            // 通常也会失败，白折腾一遍。
            std::vector<std::uint32_t> rest;
            for (std::size_t i = submitted; i < batch.size(); ++i) {
                rest.push_back(batch[i]);
            }
            window_->release(rest);
            break;
        }

        ++submitted;
    }

    return submitted;
}

void TransferSender::onChunkReady(ReadChunk chunk)
{
    std::lock_guard<std::mutex> lock(mu_);

    // 从 reading_ 里摘掉。找不到的只有一种情况：cancelAll 已经把它归还过了，
    // 那次取消之后回来的块直接丢弃——上层已经不关心它了。
    //
    // 注意这里**不能**再出现第二种"找不到"：pump 会先把块登记进 reading_
    // 再提交任务（见那里的长注释）。若哪天改回"提交后再登记"，这里就会
    // 把结果当成取消后回来的块丢掉，而那块任务已经跑完，永远不会再回来。
    const auto it = std::find(reading_.begin(), reading_.end(), chunk.chunkIndex);
    if (it == reading_.end()) {
        return;
    }
    reading_.erase(it);

    ready_.push_back(std::move(chunk));
}

void TransferSender::onChunkReadyInternalFailure(std::uint32_t chunkIndex)
{
    {
        std::lock_guard<std::mutex> lock(mu_);
        const auto it = std::find(reading_.begin(), reading_.end(), chunkIndex);
        if (it != reading_.end()) {
            reading_.erase(it);
        }
    }

    // 读失败的块退回待发状态。不退回的话它永远占着窗口，而窗口满之后
    // pump 什么也提交不了 —— 表现为"传输无声停住"，比直接失败更难查。
    //
    // window_ 只在 strand 上被访问，本函数也跑在 strand 上，所以不必加锁。
    if (window_ && window_->stateOf(chunkIndex) == ChunkState::kInflight) {
        window_->release({chunkIndex});
    }
}

std::vector<ReadChunk> TransferSender::takeReadyChunks()
{
    std::vector<ReadChunk> out;
    {
        std::lock_guard<std::mutex> lock(mu_);
        out.swap(ready_);
    }

    // 排序再交出去：读盘完成顺序和块号顺序无关，而上层发帧时按块号递增
    // 发送能让对端的 SACK 位图更早连成一片（连续前缀推进更快，窗口更早
    // 腾出来）。这是一个廉价但有效的优化，代价只是一次排序。
    std::sort(out.begin(), out.end(), [](const ReadChunk& a, const ReadChunk& b) { return a.chunkIndex < b.chunkIndex; });
    return out;
}

std::uint32_t TransferSender::chunkSize() const noexcept
{
    return chunkSize_;
}

std::uint32_t TransferSender::windowChunks() const noexcept
{
    return window_ ? window_->windowChunks() : 0;
}

std::size_t TransferSender::readyCount() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return ready_.size();
}

std::size_t TransferSender::pendingReads() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return reading_.size();
}

bool TransferSender::hasWork() const
{
    if (!opened_ || !window_) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!readError_.ok()) {
            return false;
        }
        if (!reading_.empty() || !ready_.empty()) {
            return true;
        }
    }

    if (window_->done()) {
        return false;
    }
    return window_->freeSlots() > 0;
}

void TransferSender::applyAck(const ChunkAck& ack)
{
    if (window_) {
        (void)window_->applyAck(ack);
    }
}

std::vector<std::uint32_t> TransferSender::outstandingChunks() const
{
    if (!window_) {
        return {};
    }

    auto out = window_->outstanding();
    if (out.empty()) {
        return out;
    }

    // 扣掉"数据还没到手"的那部分。
    //
    // 窗口把块标成 kInflight 的时刻是 takeNextBatch——**提交读盘之前**，
    // 那时一字节都还没上线。真正的"在飞"要等上层把 takeReadyChunks() 拿到
    // 的数据发出去。两者之间的差就是 reading_（读盘在跑）与 ready_（读好了
    // 还没被取走）。
    //
    // 不扣的后果（2026-11-29 实测）：调用方拿这个列表去过重传定时器，而
    // 重传块的 chunkSentAt_ 还停在**上一次**发送的时刻——于是它一进重传
    // 队列就被判成"又超时了"，同一个块被反复入队、反复重发。Debug 构建下
    // 丢 2 块实际重传了 4-5 块，e2e 的 drop-chunks 直接红；Release 下只是
    // 因为读盘快、窗口极短才侥幸没撞上（那是时序运气，不是正确性）。
    std::lock_guard<std::mutex> lock(mu_);
    const auto notYetSent = [this](std::uint32_t idx) {
        if (std::find(reading_.begin(), reading_.end(), idx) != reading_.end()) {
            return true;
        }
        return std::any_of(ready_.begin(), ready_.end(), [idx](const ReadChunk& c) { return c.chunkIndex == idx; });
    };
    out.erase(std::remove_if(out.begin(), out.end(), notYetSent), out.end());
    return out;
}

std::uint32_t TransferSender::markRetransmit(const std::vector<std::uint32_t>& chunks)
{
    return window_ ? window_->markRetransmit(chunks) : 0;
}

void TransferSender::cancelAll()
{
    if (!window_) {
        return;
    }

    // 在读和在飞的都归还。已在 worker 里跑的那个拦不住，它完成时
    // onChunkReady 找不到对应的 reading_ 项，会自行丢弃。
    std::vector<std::uint32_t> toRelease;
    {
        std::lock_guard<std::mutex> lock(mu_);
        toRelease.reserve(reading_.size() + ready_.size());
        for (auto idx : reading_) {
            toRelease.push_back(idx);
        }
        for (const auto& c : ready_) {
            toRelease.push_back(c.chunkIndex);
        }
        reading_.clear();
        ready_.clear();
    }

    window_->release(toRelease);
}

bool TransferSender::done() const noexcept
{
    return window_ && window_->done();
}

std::uint32_t TransferSender::ackedChunks() const noexcept
{
    return window_ ? window_->acked() : 0;
}

std::uint32_t TransferSender::retransmittedChunks() const noexcept
{
    return window_ ? window_->retransmitted() : 0;
}

Status TransferSender::readError() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return readError_;
}

}   // namespace relayer::core::transfer
