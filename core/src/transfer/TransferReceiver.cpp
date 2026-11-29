#include "relayer/core/transfer/TransferReceiver.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include "relayer/common/compress/Deflate.h"
#include "relayer/core/transfer/MerkleTree.h"

namespace relayer::core::transfer {

namespace {

// 压缩块的线上长度下限：zlib 头（2）+ 至少一个空块的 deflate 块 + adler32（4）。
// 比这还短的东西不可能是我们发出来的，当作协议错而不是"解压失败"。
constexpr std::size_t kMinCompressedChunk = 8;

}   // namespace

namespace {

// 写盘任务的分段计时（临时，RELAYER_PROF=1）。要回答的是"每块 6ms 花在
// 等锁、seek、write 还是 flush 上"。
using WClock = std::chrono::steady_clock;

struct WriteProf {
    bool on = std::getenv("RELAYER_PROF") != nullptr;
    std::uint64_t tasks = 0;
    std::uint64_t lockNs = 0;
    std::uint64_t seekNs = 0;
    std::uint64_t writeNs = 0;
    std::uint64_t flushNs = 0;

    ~WriteProf()
    {
        if (!on || tasks == 0) {
            return;
        }
        const double n = static_cast<double>(tasks);
        std::fprintf(stderr, "[prof] write: tasks=%.0f 每块均 等锁=%.3fms seek=%.3fms write=%.3fms flush=%.3fms\n", n,
                     static_cast<double>(lockNs) / 1e6 / n, static_cast<double>(seekNs) / 1e6 / n,
                     static_cast<double>(writeNs) / 1e6 / n, static_cast<double>(flushNs) / 1e6 / n);
        std::fflush(stderr);
    }
};

WriteProf& writeProf()
{
    static WriteProf p;
    return p;
}

std::uint64_t sinceW(WClock::time_point t0)
{
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(WClock::now() - t0).count());
}

}   // namespace

namespace {

// 残片后缀。单独一个常量而不是各处拼字符串：上层要判断"这个文件是不是
// 未完成的残片"时得用同一个值。
constexpr const char* kPartSuffix = ".relaypart";

}   // namespace

TransferReceiver::TransferReceiver(filestore::IFileStore& store, WorkerPool& pool) : TransferReceiver(store, pool, Config{})
{
}

TransferReceiver::TransferReceiver(filestore::IFileStore& store, WorkerPool& pool, Config config)
    : store_(store), pool_(pool), config_(config)
{
    // 上限为 0 会让 acceptChunk 恒返回 kBusy——传输一动不动，且不报错。
    // 这里夹到至少 1，与 TransferSender 对 windowChunks 的处理一致。
    if (config_.maxBufferedChunks == 0) {
        config_.maxBufferedChunks = 1;
    }
    if (config_.maxBufferedChunks == 0) {
        config_.maxBufferedChunks = 1;
    }
}

TransferReceiver::~TransferReceiver()
{
    // 与 TransferSender 同一条理由：写盘任务体捕获了 this，越过本对象
    // 生命周期就是 use-after-free。而且这里更严重——写盘任务还在往文件
    // 里写，对象没了之后连"写到哪了"都没人知道。
    //
    // 第一步先关回调闸门：写盘任务把回调 post 出去之后就算结束，析构等
    // 不到它（见 TransferPipeline.h 的 LifetimeGate）。晚到的回调看到
    // "已关"直接返回，不会去碰一个已经析构的对象。
    {
        const std::lock_guard<std::mutex> gateLock(gate_->mu);
        gate_->open = false;
    }

    // 再等已开始的任务。排队中的由 WorkerPool::stop() 丢弃，符合"取消时
    // 不该再写盘"的语义。
    //
    // 用条件变量而不是自旋：早先是 `for(;;) { if (n==0) break; yield(); }`，
    // 在慢盘上会转满一个核；而它跑在 io 线程上，网络盘掉线时还会把整条
    // 事件循环挂在那里。
    std::unique_lock<std::mutex> lock(doneMu_);
    doneCv_.wait(lock, [this] { return runningTasks_.load(std::memory_order_acquire) == 0; });
}

Status TransferReceiver::open(const TransferDesc& desc, std::string_view targetPath, std::uint32_t& resumeFrom)
{
    if (opened_) {
        return Status::Fail(ErrorCode::kUnknown, "receiver already open");
    }

    if (auto st = validateDesc(desc); !st.ok()) {
        return st;
    }

    if (targetPath.empty()) {
        return Status::Fail(ErrorCode::kInvalidPath, "empty target path");
    }

    desc_ = desc;
    targetPath_ = store_.normalize(targetPath);
    partPath_ = targetPath_ + kPartSuffix;
    chunkSize_ = desc.chunkSize;
    totalSize_ = desc.totalSize;
    totalChunks_ = chunkCountFor(totalSize_, chunkSize_);

    {
        std::lock_guard<std::mutex> lock(mu_);
        written_.assign(totalChunks_, false);
        received_.assign(totalChunks_, false);
        leafHashes_.assign(totalChunks_, crypto::Sha256::Digest{});
        leafReady_.assign(totalChunks_, false);
    }

    // 目标已存在：一律拒绝，不按大小放宽。
    //
    // 早先这里写成"存在且大小相同就报 kAlreadyExists，大小不同就继续"，
    // 结果是**大小不同时静默覆盖掉用户已有的文件**。大小相同才报错、
    // 不同反而覆盖，这个行为没有任何用户可以预期，而代价是用户数据。
    //
    // 判断"是不是同一个文件"该用描述里的 fingerprint / sha256，但那是
    // 上层的策略（要不要"内容一样就跳过"），不是这一层的默认。本层只做
    // 一件不会错的事：不覆盖。
    //
    // 调用方要覆盖时应当先删目标 —— 那是一个显式的、能写进日志和 UI 的
    // 动作，而不是传输过程里的副作用。
    const auto targetStat = store_.stat(targetPath_);
    if (targetStat.exists && !targetStat.isDir) {
        return Status::Fail(ErrorCode::kAlreadyExists, "target already exists: " + targetPath_);
    }

    // 残片：存在就尽量续传，不存在就建一个空的。
    //
    // 注意这里用 stat 而不是"直接 openWrite 试试"：openWrite(truncate=false)
    // 在文件不存在时会失败，而那个失败和"权限不足"混在一起，分不清。
    const auto partStat = store_.stat(partPath_);
    if (!partStat.exists) {
        Status st;
        // truncate=true 建新文件；写完立刻关掉，这一步只是占位。
        auto out = store_.openWrite(partPath_, true, st);
        if (!out) {
            return st.ok() ? Status::Fail(ErrorCode::kIoError, "create part file failed: " + partPath_) : st;
        }
        if (auto fs = out->flush(); !fs.ok()) {
            return fs;
        }
    } else if (partStat.isDir) {
        // 同名的目录挡在残片路径上。不处理的话后面每次 openWrite 都失败，
        // 报的还是 kIsADirectory——但错误位置离根因很远。
        return Status::Fail(ErrorCode::kIsADirectory, "part path is a directory: " + partPath_);
    }

    opened_ = true;
    resumeFrom = scanResumePoint();

    // 打开写流并保留到传输结束。见头文件里 writeStream_ 的说明。
    //
    // 放在 scanResumePoint() 之后：它可能调用 resize() 截断残片，那会另开
    // 一个流。先开这里的话，截断虽然不影响流的可用性，但会让"谁负责关闭"
    // 出现两条路径。
    {
        std::lock_guard<std::mutex> lock(writeMu_);
        Status openSt;
        writeStream_ = store_.openWrite(partPath_, false, openSt);
        if (!writeStream_) {
            // 回滚 opened_：不然后续无法重试，而且析构时看起来像"开过"。
            opened_ = false;
            return openSt.ok() ? Status::Fail(ErrorCode::kIoError, "reopen part file failed: " + partPath_) : openSt;
        }
    }

    return Status::Ok();
}

void TransferReceiver::closeWriteStream() noexcept
{
    // 这里可能抛（析构函数里 vector 释放、FILE 关闭失败等），但调用点都在
    // "已经要收尾了"的路上，异常逃出去会让上层看到一个与根因无关的崩溃。
    try {
        std::lock_guard<std::mutex> lock(writeMu_);
        writeStream_.reset();
    } catch (...) {
        // 关闭失败不影响后续：finalize 会重读残片，abort 会删文件。
    }
}

std::uint32_t TransferReceiver::scanResumePoint() const
{
    const auto st = store_.stat(partPath_);
    if (!st.exists || st.size == 0) {
        return 0;
    }

    // 只按长度算续传点，把残片截到整块边界。
    //
    // 为什么要截：残片可能停在半块上（比如写到 1.5 块时断电）。从 1.5 块
    // 之后继续的话，第 1 块永远缺后半截，而长度看起来"接近完整"。
    // 截到 1 块之后，第 1 块会被重新传一遍——代价是一块，换来的是
    // "残片长度始终是块大小的整数倍"这条不变量。
    const auto aligned = (st.size / chunkSize_) * chunkSize_;

    // 已经够整个文件长了：说明残片比目标还大，那它不可能是这次的产物
    // （块大小或文件改过）。直接从头来，别在垃圾上续传。
    if (aligned >= totalSize_) {
        return 0;
    }

    if (aligned != st.size) {
        // 截断失败不致命：多传一块总比传错强。上层会在最终校验时发现
        // 长度不符。这里静默继续，让"截断不了"变成"多传一块"。
        (void)store_.resize(partPath_, aligned);
    }

    // 块数必须封顶到 totalChunks_：aligned < totalSize_ 保证了这一点，
    // 但取整方式写错就会越界一格，这里显式夹一次。
    const auto chunks = static_cast<std::uint32_t>(aligned / chunkSize_);
    return std::min(chunks, totalChunks_);
}

std::uint32_t TransferReceiver::totalChunks() const noexcept
{
    return totalChunks_;
}

std::uint32_t TransferReceiver::chunkSize() const noexcept
{
    return chunkSize_;
}

std::uint64_t TransferReceiver::totalSize() const noexcept
{
    return totalSize_;
}

const std::string& TransferReceiver::partPath() const noexcept
{
    return partPath_;
}

const std::string& TransferReceiver::targetPath() const noexcept
{
    return targetPath_;
}

std::uint64_t TransferReceiver::offsetOf(std::uint32_t chunkIndex) const noexcept
{
    return static_cast<std::uint64_t>(chunkIndex) * chunkSize_;
}

std::uint32_t TransferReceiver::lengthOf(std::uint32_t chunkIndex) const noexcept
{
    return static_cast<std::uint32_t>(chunkLengthAt(chunkIndex, totalSize_, chunkSize_));
}

bool TransferReceiver::hasChunk(std::uint32_t chunkIndex) const
{
    std::lock_guard<std::mutex> lock(mu_);
    if (chunkIndex >= written_.size()) {
        return false;
    }
    return written_[chunkIndex];
}

bool TransferReceiver::hasCapacity() const
{
    std::lock_guard<std::mutex> lock(mu_);

    // 判"在飞"而不是"received_ 里有多少 true"：received_ 是判重用的，
    // 一块写完之后它仍然留着（下次重传要能被判重），所以它的 true 数
    // 只增不减，拿来做容量判断会让上限永久占满。
    return inFlight_ < config_.maxBufferedChunks;
}

Status TransferReceiver::acceptChunk(std::uint32_t chunkIndex, const void* data, std::size_t len, const PostFn& post,
                                     bool compressed)
{
    if (!opened_) {
        return Status::Fail(ErrorCode::kUnknown, "acceptChunk before open");
    }

    {
        std::lock_guard<std::mutex> lock(mu_);
        if (aborted_) {
            return Status::Fail(ErrorCode::kCancelled, "receiver aborted");
        }
        if (!writeError_.ok()) {
            return writeError_;
        }
    }

    if (chunkIndex >= totalChunks_) {
        return Status::Fail(ErrorCode::kProtocol, "chunk index out of range: " + std::to_string(chunkIndex));
    }

    // 长度必须与描述算出来的完全一致。多给的字节表示对端对块大小的理解
    // 与描述不符，少给的表示它对最后一块的处理不对——两者都会让最终根
    // 对不上，但"对不上"远不如"当场指出哪一块不对"好查。
    //
    // 压缩过的块例外：线上的长度是**压缩后**长度，与 want 没关系。那一层
    // 校验挪到解压时（容量就是 want，解出来必须正好 want 字节），在这里
    // 只能做一个下限检查——zlib 流至少 2 字节头 + 4 字节 adler32 再加内容。
    const auto want = lengthOf(chunkIndex);
    if (compressed) {
        if (len < kMinCompressedChunk) {
            return Status::Fail(ErrorCode::kProtocol,
                                "chunk " + std::to_string(chunkIndex) + " compressed payload too short: " + std::to_string(len));
        }
    } else if (len != want) {
        return Status::Fail(ErrorCode::kProtocol, "chunk " + std::to_string(chunkIndex) + " length " + std::to_string(len) +
                                                      " != expected " + std::to_string(want));
    }

    {
        std::lock_guard<std::mutex> lock(mu_);

        // 已落盘的重传块直接丢弃。这是重传场景下的**正常路径**：
        // 对端没收到我们的 ACK 就会重发，我们的回应就是"再 ACK 一次"。
        if (written_[chunkIndex]) {
            return Status::Fail(ErrorCode::kAlreadyExists, "chunk " + std::to_string(chunkIndex) + " already written");
        }

        // 已在写：同样丢弃。同时收到同一块两次说明对端把"重传"和"新发"
        // 搞混了，或者我们自己的 ACK 丢了。两种情况都不该写两遍。
        if (received_[chunkIndex]) {
            return Status::Fail(ErrorCode::kAlreadyExists, "chunk " + std::to_string(chunkIndex) + " already in flight");
        }

        if (inFlight_ >= config_.maxBufferedChunks) {
            return Status::Fail(ErrorCode::kBusy, "receiver buffer full, pause reading");
        }

        received_[chunkIndex] = true;
        ++inFlight_;
    }

    ReceivedChunk chunk;
    chunk.chunkIndex = chunkIndex;
    // 拷一份。上层那块网络缓冲在返回后立刻可能被复用于下一次读，
    // 而写盘是异步的——不拷就会出现"写进去的是下一块的数据"。
    //
    // vector<char> 没有 assign(ptr, count) 的重载（只有迭代器版），
    // resize + memcpy 是这里最直接的写法：一次分配 + 一次拷贝，
    // 中间不经过临时 string。
    chunk.compressed = compressed;
    chunk.data.resize(compressed ? len : want);
    if (!chunk.data.empty()) {
        std::memcpy(chunk.data.data(), data, chunk.data.size());
    }

    runningTasks_.fetch_add(1, std::memory_order_acq_rel);

    const auto accepted = pool_.submit([this, c = std::move(chunk), post]() mutable {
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

        const auto idx = c.chunkIndex;

        auto fail = [this, idx, &post](Status st) {
            {
                std::lock_guard<std::mutex> lock(mu_);
                if (writeError_.ok()) {
                    writeError_ = st;   // 留一份，writeError() 给上层查
                }
            }
            if (post) {
                // 传的是这一次的具体错误，不是 writeError_ ——后者可能是
                // 更早一次失败留下来的旧值，用来描述"这一块怎么了"会误导。
                //
                // 闸门按值捕进闭包（见 TransferPipeline.h 的 LifetimeGate）：
                // 写盘任务把回调 post 出去之后就算结束，析构等不到它。
                auto gate = gate_;
                post([this, gate, idx, e = std::move(st)]() mutable {
                    if (LifetimeGuard g(gate); g.open()) {
                        onChunkWriteFailed(idx, std::move(e));
                    }
                });
            }
        };

        // 压缩的块先解压。**在工作线程上做**，不在 io 线程上：
        // inflate 一块 256 KiB 是毫秒级，压在 io 线程上会让 ACK 与心跳
        // 一起排队，而 ACK 是发送方腾窗口的唯一来源。
        //
        // 容量写死成 lengthOf(idx)：这既是长度校验（必须正好解出这么多），
        // 也是压缩炸弹的边界——小输入解不出大输出。
        std::vector<char> plain;
        if (c.compressed) {
            const auto expected = lengthOf(idx);
            if (!compression::inflateBlock(c.data.data(), c.data.size(), expected, plain)) {
                fail(Status::Fail(ErrorCode::kProtocol,
                                  "chunk " + std::to_string(idx) + " inflate failed (corrupted, truncated, or wrong length)"));
                return;
            }
        }
        const char* payload = c.compressed ? plain.data() : c.data.data();
        const auto payloadLen = c.compressed ? plain.size() : c.data.size();

        // 整段 seek/write/flush/sync 必须在同一把锁里：流的读写位置是
        // 流内状态，两个线程交错 seek 会把这一块写到别的块的偏移上。
        //
        // 这不再是"每块重新 open"——那样每次还要多付一次 CreateFile
        // 的代价（实测 9ms/块），正是它让 256 KiB 分块看起来比 4 MiB
        // 慢三倍。见 writeStream_ 的说明。
        Status ws;
        auto& wp = writeProf();
        if (wp.on) {
            ++wp.tasks;
        }
        const auto tLock = WClock::now();
        {
            std::lock_guard<std::mutex> lock(writeMu_);
            if (wp.on) {
                wp.lockNs += sinceW(tLock);
            }
            if (!writeStream_) {
                // 流已经被 finalize / abort 关掉了，而这一块还没写完。
                // 正常收尾顺序不该出现；如实报错，别静默丢块。
                ws = Status::Fail(ErrorCode::kIoError, "part file closed before chunk write: " + partPath_);
            } else {
                const auto t1 = WClock::now();
                ws = writeStream_->seek(offsetOf(idx));
                if (wp.on) {
                    wp.seekNs += sinceW(t1);
                }
                if (ws.ok()) {
                    const auto t2 = WClock::now();
                    ws = writeStream_->write(payload, payloadLen);
                    if (wp.on) {
                        wp.writeNs += sinceW(t2);
                    }
                }
                // flush 是**必须**的，sync 是可选的。
                //
                // 必须 flush 的理由不在"数据安全"，而在 flush 会把用户态
                // 缓冲交给操作系统——不做这一步，write 成功只意味着"进了
                // 本进程的缓冲区"。而下一行就要告诉对端"这块我收好了"。
                // ACK 的语义是"已经到文件里了"，不是"已经到我的内存里了"。
                if (ws.ok()) {
                    const auto t3 = WClock::now();
                    ws = writeStream_->flush();
                    if (wp.on) {
                        wp.flushNs += sinceW(t3);
                    }
                }
                if (ws.ok() && config_.syncOnWrite) {
                    ws = writeStream_->sync();
                }
            }
        }

        if (!ws.ok()) {
            fail(std::move(ws));
            return;
        }

        // 顺手把叶子哈希算掉：内容此刻就在手上，再读一遍纯属浪费。
        // 在写盘线程上算，天然摊到多个并发任务里。
        crypto::Sha256::Digest leaf{};
        if (ws.ok()) {
            // 叶子哈希必须算**原文**：Merkle 根是发送方对原始内容建的，
            // 压缩只是线上表示。这里用的是解压后的 payload，不是 c.data。
            leaf = leafHash(payload, payloadLen, chunkSize_);
        }

        if (ws.ok()) {
            std::lock_guard<std::mutex> lock(mu_);
            if (c.chunkIndex < leafHashes_.size()) {
                leafHashes_[c.chunkIndex] = leaf;
                leafReady_[c.chunkIndex] = true;
            }
        }

        if (post) {
            auto gate = gate_;
            post([this, gate, cc = std::move(c)]() mutable {
                if (LifetimeGuard g(gate); g.open()) {
                    onChunkWritten(std::move(cc));
                }
            });
        }
    });

    if (!accepted) {
        // 队列满：任务不会执行，计数与位图都要还回去。
        //
        // 与任务体里的 RunningGuard 同一条规矩：减计数在 doneMu_ 里做、
        // 减完 notify。少这个 notify，析构那边就可能"判到非零 → 去睡"
        // 与"这边减到 0"错开，然后一直睡下去。
        {
            const std::lock_guard<std::mutex> doneLock(doneMu_);
            runningTasks_.fetch_sub(1, std::memory_order_acq_rel);
        }
        doneCv_.notify_all();

        std::lock_guard<std::mutex> lock(mu_);
        received_[chunkIndex] = false;
        --inFlight_;

        // 回到"没收到"的状态而不是报错：调用方看到 kBusy 会暂停读连接，
        // 稍后重试时这一块还能被正常接收。
        return Status::Fail(ErrorCode::kBusy, "worker pool full, retry chunk " + std::to_string(chunkIndex));
    }

    return Status::Ok();
}

void TransferReceiver::onChunkWritten(ReceivedChunk chunk)
{
    std::lock_guard<std::mutex> lock(mu_);

    if (chunk.chunkIndex < written_.size()) {
        // written_ 是"可以告诉了对方"的唯一依据。received_ 保持 true：
        // 下次对端重传这一块时，acceptChunk 靠它判重（走到 written_ 那条
        // 分支也一样，两条都返回 kAlreadyExists，留着不影响正确性，
        // 但留着的成本只是 1 bit）。
        written_[chunk.chunkIndex] = true;
    }

    if (inFlight_ > 0) {
        --inFlight_;
    }
}

void TransferReceiver::onChunkWriteFailed(std::uint32_t chunkIndex, Status error)
{
    {
        std::lock_guard<std::mutex> lock(mu_);

        // 写失败：把 received_ 清掉，让重传还能进来。
        //
        // 不清的话这一块会被判为"在写"，对端重传时返回 kAlreadyExists，
        // 于是永远没有人写它——而发送方会因为收不到 ACK 一直重传，
        // 表现为"卡住不动且不报错"。
        if (chunkIndex < received_.size() && !(chunkIndex < written_.size() && written_[chunkIndex])) {
            received_[chunkIndex] = false;
        }

        if (inFlight_ > 0) {
            --inFlight_;
        }

        if (writeError_.ok()) {
            writeError_ = std::move(error);
        }
    }
}

ChunkAck TransferReceiver::buildCurrentAck() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return buildAck(written_, totalChunks_);
}

bool TransferReceiver::allChunksReceived() const
{
    std::lock_guard<std::mutex> lock(mu_);
    if (totalChunks_ == 0) {
        // 空文件：协议上算"全部收到"。chunkCountFor 对 0 字节返回 0 块，
        // 而空文件的 Merkle 根是 SHA256("")，finalize 会照常走一遍。
        return true;
    }
    return std::all_of(written_.begin(), written_.end(), [](bool b) { return b; });
}

std::uint32_t TransferReceiver::writtenChunks() const
{
    // 不加 noexcept：里面要加锁，lock_guard 在极端情况下会抛
    // （std::system_error）。标了 noexcept 就变成直接 terminate，
    // 而这个函数只是"报个数"，不值得为它冒终止进程的风险。
    std::lock_guard<std::mutex> lock(mu_);
    return static_cast<std::uint32_t>(std::count(written_.begin(), written_.end(), true));
}

Status TransferReceiver::writeError() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return writeError_;
}

bool TransferReceiver::hasPendingWrites() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return inFlight_ > 0;
}

TransferReceiver::FinalizeResult TransferReceiver::finalize(std::string_view expectedRootHex)
{
    FinalizeResult out;

    if (!opened_) {
        out.status = CompleteStatus::kShapeMismatch;
        out.error = Status::Fail(ErrorCode::kUnknown, "finalize before open");
        return out;
    }

    // 还有块在写：现在读残片会读到半截数据，算出来的根必然不对，而那个
    // "根不对"会把排查引向"数据传错了"——完全错误的方向。
    if (hasPendingWrites()) {
        out.status = CompleteStatus::kWriteFailed;
        out.error = Status::Fail(ErrorCode::kBusy, "finalize while writes are still in flight");
        return out;
    }

    // 已经没有在写的块了，写流必须先关掉：
    //   1. Windows 上 atomicReplace 无法重命名一个仍被打开的文件
    //      （sharing violation），残片会原地留着，用户看到一个"传完了但
    //      名字还是 .relaypart"的文件；
    //   2. 下面要重读残片算根，写句柄留着只是多一份可能不一致的状态。
    closeWriteStream();

    if (auto st = writeError(); !st.ok()) {
        out.status = CompleteStatus::kWriteFailed;
        out.error = std::move(st);
        return out;
    }

    // 形状自检：残片长度必须正好等于声明的总长。不等就是缺块或多块，
    // 这时候算根没有意义（MerkleBuilder 也会因为最后一块长度不对而拒绝）。
    const auto st = store_.stat(partPath_);
    if (!st.exists) {
        out.status = CompleteStatus::kWriteFailed;
        out.error = Status::Fail(ErrorCode::kNotFound, "part file disappeared: " + partPath_);
        return out;
    }
    if (st.size != totalSize_) {
        out.status = CompleteStatus::kShapeMismatch;
        out.error = Status::Fail(ErrorCode::kIoError,
                                 "part file size " + std::to_string(st.size) + " != declared " + std::to_string(totalSize_));
        return out;
    }

    // 发送方没做整文件校验（根为空）：跳过建树与比对，直接落盘。
    //
    // 空根是协议允许的取值（见 encodeCompleteRequest 的校验），调用方只在
    // TransferPeer::Config::verifyDigest 打开时才给值。这里跳过的不只是
    // "比对"：树本身也不建——建树要把所有叶子过一遍，而结果没人会比。
    //
    // 丢掉的是什么，写清楚（DESIGN §6）：伪造残片——"前一半对、后一半是
    // 垃圾"的 .relaypart 会被当成续传点接着收，最后得到一个大小正确、
    // 内容错误的文件。该场景要求对方已经能写本机接收目录，那时他直接写
    // 目标文件就够了，所以不是新增的攻击面。日常校验请用粗校验
    // （IFileStore::quickFingerprint：大小 + 首尾各 64 KiB），它不需要预读。
    if (expectedRootHex.empty()) {
        // 顺序仍然是"先校验（这里只剩形状与写错误，已在上面查过）后改名"，
        // 与有根时一致：先改名会留下名字正确、内容可疑的文件。
        if (auto rs = store_.atomicReplace(partPath_, targetPath_); !rs.ok()) {
            out.status = CompleteStatus::kWriteFailed;
            out.error = std::move(rs);
            return out;
        }
        out.status = CompleteStatus::kOk;
        return out;
    }

    // 用**写盘时攒下的叶子哈希**建树，不再重读残片。
    //
    // 原先这里 openRead + 顺序读一遍 + 每块算 leafHash，在 io 线程上串行
    // 跑：256MB 实测 800ms，是端到端时间里仅次于"发送前建根"的一块。
    // 而每一块的哈希在写盘那一刻就已经能算了——内容就在手上。
    //
    // 内存代价是 chunkCount × 32 字节（1GB / 256KB = 128KB），并且这一份
    // 数据本来就要按块号索引，与"是否留一份完整文件"完全无关。
    std::vector<crypto::Sha256::Digest> leaves;
    bool allReady = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        leaves = leafHashes_;
        allReady = leaves.size() == totalChunks_ && leafReady_.size() == totalChunks_ &&
                   std::all_of(leafReady_.begin(), leafReady_.end(), [](bool b) { return b; });
    }

    if (allReady) {
        out.actualRootHex = toHex(computeRoot(leaves));
    } else {
        // 有块没算过（续传：残片里已有的块不走写盘路径），回退到重读。
        //
        // 这条路径只续传时才走，且只在这时才有意义——新传输全部块都经过
        // 写盘，叶子哈希是齐的。回退保持正确性优先：多读一遍是几百毫秒，
        // 而拿默认值拼出来的根会让整个校验失败、残片被删。
        Status readStatus;
        auto in = store_.openRead(partPath_, readStatus);
        if (!in) {
            out.status = CompleteStatus::kWriteFailed;
            out.error = readStatus.ok() ? Status::Fail(ErrorCode::kIoError, "open part file for verify failed") : readStatus;
            return out;
        }

        MerkleBuilder builder(chunkSize_);
        std::vector<char> buf(chunkSize_);
        std::uint64_t remaining = totalSize_;
        while (remaining > 0) {
            const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, buf.size()));
            std::size_t got = 0;
            while (got < want) {
                Status rs;
                const auto n = in->read(buf.data() + got, want - got, rs);
                if (!rs.ok()) {
                    out.status = CompleteStatus::kWriteFailed;
                    out.error = std::move(rs);
                    return out;
                }
                if (n == 0) {
                    out.status = CompleteStatus::kWriteFailed;
                    out.error = Status::Fail(ErrorCode::kIoError, "part file shrank during verify");
                    return out;
                }
                got += n;
            }
            if (auto bs = builder.addChunk(buf.data(), want); !bs.ok()) {
                out.status = CompleteStatus::kShapeMismatch;
                out.error = std::move(bs);
                return out;
            }
            remaining -= want;
        }

        // 读流必须在这里关掉：Windows 上 MoveFileEx 对"仍有打开句柄的源文件"
        // 会失败（ERROR_SHARING_VIOLATION），而下面紧接着就是 atomicReplace。
        in.reset();
        out.actualRootHex = toHex(builder.root());
    }

    // 根比对。大小写不敏感：十六进制在描述里规定是小写，但对方实现
    // 若给了大写，拒绝它没有意义——那是同一份内容。
    if (out.actualRootHex != expectedRootHex) {
        // 校验不过的残片**必须删掉**。
        //
        // 这是"伪造残片"场景（docs/DESIGN.md §3.5）真正的落点。续传点只按
        // 残片长度算（见 scanResumePoint），所以一份"前一半对、后一半是垃圾"
        // 的残片会被当成"已经下了一半"，从中间接着收。最终根自然对不上——
        // 但如果把这份残片留在盘上，**下一次传输会再次在它上面续传，于是永远
        // 失败**，且症状完全相同：每次都传满 100%，每次都报根不匹配。
        //
        // 在协议层面没法在 open() 阶段识破它：描述里只有整文件 sha256 和
        // 一个覆盖前 64KB 的 fingerprint，而伪造残片的前 64KB 恰好是对的。
        // 唯一能发现它的地方就是这里——算完真实根的那一刻。所以这里不仅
        // 要报错，还要把污染源清掉，让下一次传输自愈。
        (void)store_.remove(partPath_);

        out.status = CompleteStatus::kRootMismatch;
        out.error =
            Status::Fail(ErrorCode::kProtocol, "merkle root mismatch: expected " + std::string(expectedRootHex) + ", got " +
                                                   out.actualRootHex + " (partial file discarded, retry from scratch)");
        return out;
    }

    // 校验通过才改名。顺序反过来（先改名再校验）会在校验失败时留下一个
    // 名字正确、内容错误的文件——那比传输失败严重得多。
    if (auto rs = store_.atomicReplace(partPath_, targetPath_); !rs.ok()) {
        out.status = CompleteStatus::kWriteFailed;
        out.error = std::move(rs);
        return out;
    }

    out.status = CompleteStatus::kOk;
    return out;
}

void TransferReceiver::abort(bool keepPartial)
{
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (aborted_) {
            return;
        }
        aborted_ = true;
    }

    // 删除残片。这里的顺序不能换：先置 aborted_（让新块进不来），再删文件。
    // 反过来的话，一个正在 acceptChunk 的调用方可能刚通过检查、正要提交
    // 写盘任务，而残片已经没了——那个任务会在 open 时失败，报一个莫名其妙的
    // 错误。虽然结果也是"没写进去"，但错误信息离根因很远。
    //
    // 已经在写的任务拦不住，它们会往刚被删掉（或已不存在的）文件里写。
    // MemFileStore 上这会重建出一个新节点，StdFileStore 上会失败——两种都
    // 无害，因为 aborted_ 之后没人再看这块数据。

    // 删之前先关写流：Windows 上删除一个仍被打开的文件会失败，残片就永远
    // 留在用户目录里，而界面上已经显示"已取消"——没人会把两者联系起来。
    closeWriteStream();
    if (keepPartial) {
        // 连接断了不是用户的选择：残片留着，下次能续传。
        //
        // 但**先截到连续写完的前缀**。写盘是乱序的（每块 seek 到自己的
        // 偏移，见 acceptChunk），文件长度因此不等于有效内容长度：末尾
        // 那一批里可能还有没落盘的空洞，而长度已经越过了连续区。下次续传
        // 的续传点只能从**长度**推（新进程没有位图），那些空洞就会被当成
        // "已有数据"跳过——最终 Merkle 根对不上，整块残片作废。
        //
        // 截断之后"残片长度 = 已确认的连续字节数"成为跨进程的不变量。
        // 硬杀（进程被 TerminateProcess）拦不住，那种情况只能靠最终校验
        // 兜底——但断线重连这条路上不能再把残片赌坏。
        const auto keepBytes = contiguousWrittenBytes();
        const auto st = store_.stat(partPath_);
        if (std::getenv("RELAYER_PROF") != nullptr) {
            std::fprintf(stderr, "[prof] abort(keepPartial): size=%llu keepBytes=%llu\n",
                         static_cast<unsigned long long>(st.size), static_cast<unsigned long long>(keepBytes));
            std::fflush(stderr);
        }
        if (st.exists && st.size > keepBytes) {
            (void)store_.resize(partPath_, keepBytes);
        }
        return;
    }
    (void)store_.remove(partPath_);
}

std::uint64_t TransferReceiver::contiguousWrittenBytes() const
{
    std::lock_guard<std::mutex> lock(mu_);
    std::uint32_t n = 0;
    while (n < totalChunks_ && n < written_.size() && written_[n]) {
        ++n;
    }
    if (n == 0) {
        return 0;
    }
    if (n >= totalChunks_) {
        return totalSize_;
    }
    return static_cast<std::uint64_t>(n) * chunkSize_;
}

}   // namespace relayer::core::transfer
