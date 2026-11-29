#include "relayer/core/transport/FrameReader.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace relayer::core::transport {

namespace {

// 小端读 u32。Frame.cpp 里有同名实现，但它在匿名 namespace 里、不对外——
// 协议层刻意只暴露 unpackFrame 这一个入口，不让"直接摸帧头"变成公共 API。
// 这里只需要读两个字段（magic 和帧长），复制六行比扩大协议层的接口面划算。
//
// 偏移量与 Frame.cpp 必须一致：magic 在 0，帧长在 28。改协议布局时这两处
// 会一起被 header_crc 测试抓到（那组测试会真的 pack 一帧再 unpack）。
inline std::uint32_t readU32LE(const char* p) noexcept
{
    return static_cast<std::uint32_t>(static_cast<unsigned char>(p[0])) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(p[1])) << 8) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(p[2])) << 16) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(p[3])) << 24);
}

constexpr std::size_t kMagicOffset = 0;
constexpr std::size_t kFrameLenOffset = 28;

}   // namespace

bool BufferBudget::tryAcquire(std::size_t n) noexcept
{
    // 先挡掉"比总预算还大"的申请：否则下面的 cur + n 会无符号回绕成一个
    // 小数，判断通过、分配照做——上限被绕过。
    if (n > limit_.load(std::memory_order_relaxed)) {
        return false;
    }

    std::size_t cur = used_.load(std::memory_order_relaxed);
    for (;;) {
        if (cur + n > limit_.load(std::memory_order_relaxed)) {
            return false;
        }
        // 用 CAS 完成 check-and-add。先 load 再 fetch_add 的话，两个线程会
        // 同时看到"还够"然后各自加上去，上限被突破 n 字节——而恰好是并发
        // append 最密集的时候。
        if (used_.compare_exchange_weak(cur, cur + n, std::memory_order_relaxed)) {
            return true;
        }
        // 失败时 cur 已被更新成别人写的值，直接重试即可。
    }
}

void BufferBudget::release(std::size_t n) noexcept
{
    if (n == 0) {
        return;
    }
    const std::size_t before = used_.fetch_sub(n, std::memory_order_relaxed);
    // 多退（n > before）说明记账有 bug。这里不抛不崩——那是生产路径上
    // 最不能出事的地方——但要把计数夹回 0，否则下溢后的天文数字会让
    // 之后每一次 tryAcquire 都失败，表现为"所有新连接一上来就被断开"。
    if (before < n) {
        used_.store(0, std::memory_order_relaxed);
    }
}

BufferBudget& BufferBudget::global()
{
    // 函数内静态：第一次用到时构造，且 C++11 之后保证线程安全。
    // 不用全局变量是为了避开静态初始化顺序问题——CoreService、服务端、
    // 测试各自可能在任意时点拉起第一条连接。
    static BufferBudget instance;
    return instance;
}

FrameReader::~FrameReader()
{
    BufferBudget::global().release(charged_);
    charged_ = 0;
}

void FrameReader::reconcileBudget() noexcept
{
    const std::size_t size = buffer_.size();
    if (size > charged_) {
        // 逻辑上不该走到这里：append 是"先预留、后插入"，两者永远同步。
        // 真发生了说明有人绕过 append 直接改了 buffer_。这时预留失败也没有
        // 回退的余地（字节已经在容器里了），只能照样记账——**宁可多算**，
        // 因为少算会让预算变成一个假的宽松值，而多算最多让之后的申请失败。
        const bool reserved = BufferBudget::global().tryAcquire(size - charged_);
        (void)reserved;
        charged_ = size;
        return;
    }
    if (size < charged_) {
        BufferBudget::global().release(charged_ - size);
        charged_ = size;
    }
}

Status FrameReader::append(const char* data, std::size_t len)
{
    if (len == 0) {
        return Status::Ok();
    }
    if (data == nullptr) {
        // 长度非 0 却给了空指针，是调用方的编程错误，不是对端的错。
        // 用 kUnknown 而不是 kProtocol：不能把自己的 bug 记成"对方协议坏了"。
        return Status::Fail(ErrorCode::kUnknown, "FrameReader::append: null data with non-zero length");
    }

    // 先检查上限再插入：如果直接插进去再判断，超大输入已经占用了内存，
    // 检查就失去意义了。
    //
    // 配额按**未消费**字节算，不是容器大小：容器尾部可能还留着已消费的
    // 前缀等着压缩（见 consume），把它们算进来会让"连续收几千个小帧"
    // 误判成溢出。
    if (available() + len > kMaxBufferedBytes) {
        return Status::Fail(ErrorCode::kProtocol, "frame reader buffer overflow: peer is not sending valid frames");
    }

    // 进程级预算。这条与单连接上限是两道独立的闸：前者防"一条连接吃光"，
    // 后者防"很多条连接合起来吃光"。
    //
    // 记账放在 insert 之前（原子预留），插入抛 bad_alloc 时把预留退回去。
    // 真在 OOM 路径上，但退对了账才能让同一进程里别的连接继续正常关闭。
    if (!BufferBudget::global().tryAcquire(len)) {
        return Status::Fail(ErrorCode::kProtocol, "frame reader budget exhausted: process-wide frame buffering is at its limit");
    }
    try {
        buffer_.insert(buffer_.end(), data, data + len);
    } catch (...) {
        BufferBudget::global().release(len);
        throw;
    }
    charged_ += len;
    return Status::Ok();
}

Status FrameReader::append(const std::vector<char>& data)
{
    return append(data.data(), data.size());
}

bool FrameReader::next(protocol::Frame& frame, Status& status)
{
    status = Status::Ok();

    // 内循环，直到"解出一帧"或"确实需要更多数据"为止。
    //
    // 为什么必须循环：unpackFrame 在丢掉前导垃圾时返回 kNeedMoreData，
    // 此时 consumed 非零但帧其实就在后面——只是还没被解析。如果这里
    // 直接返回 false，调用方会以为"还差字节"，而实际上字节已经够了，
    // 要等到下一次 socket 读才可能解出来。对端若之后不再发数据（比如
    // 它正好发完最后一帧），这一帧就永远卡在缓冲里。
    //
    // 循环的终止条件很明确：consumed == 0 的 kNeedMoreData 表示真的缺字节。
    while (!buffer_.empty()) {
        // ------------------------------------------------------------------
        // 第一步：只看固定头，判断整帧还要等多少字节。
        //
        // 为什么不能像早先那样"直接把整个缓冲拷成 vector 交给 unpackFrame"：
        // 那是 O(n²)，而且 n 是帧大小。实测在 1MB 块 + 4KB 读缓冲下会直接
        // 把两个进程的 CPU 各吃到 7% 而吞吐掉到 1MB/s：
        //
        //   1MB 的帧需要 256 次 4KB 读才凑齐。每读一次，next() 就把"已累积
        //   的全部字节"完整拷一遍——平均 512KB。单帧就是 256 × 512KB ≈ 130MB
        //   的纯拷贝，乘上窗口里并发的几块，CPU 全花在 memcpy 上。更糟的是
        //   接收端一旦落后（窗口一压），累积缓冲变大，拷贝量按平方增长，
        //   于是"越慢越慢"，最后表现为传输卡死 + CPU 空转。
        //
        // 现在只在两种情况下拷贝：找 magic 时最多 4 字节，以及整帧确实收齐
        //   之后拷一次。每次 read 的常态开销降到几十字节。
        // ------------------------------------------------------------------
        const std::size_t avail = available();

        // 不足一个固定头：连帧长都读不出来，等下一次 append。
        if (avail < protocol::frame::kFixedHeaderSize) {
            return false;
        }

        // 拷出固定头。36 字节，一次 memcpy，与缓冲大小无关。
        char head[protocol::frame::kFixedHeaderSize];
        std::memcpy(head, readPtr(), sizeof(head));

        // 先找 magic。magic 不在开头说明前面是垃圾（连接中段混入的字节，
        // 或者上一条流没排干净）。逐字节丢掉，直到 magic 落在开头。
        //
        // 这里仍然只在 36 字节的栈缓冲上判断，不碰主缓冲。
        std::size_t skip = 0;
        while (skip + 4 <= sizeof(head) && readU32LE(head + skip + kMagicOffset) != protocol::frame::kMagic) {
            ++skip;
        }

        if (skip + 4 > sizeof(head)) {
            // 整个头里都没有 magic。留最后 3 字节（可能是半个 magic），
            // 其余全部当垃圾丢掉。
            skip = (avail > 3) ? (avail - 3) : 0;
            if (skip > 0) {
                garbageBytes_ += skip;
                consume(skip);
            }
            return false;
        }

        if (skip > 0) {
            garbageBytes_ += skip;
            consume(skip);
            // 丢掉垃圾之后缓冲可能已经不足一个固定头了，重新判断。
            continue;
        }

        // 现在 magic 在开头。读帧长（偏移 28，小端 u32）。
        const std::uint32_t frameLen = readU32LE(head + kFrameLenOffset);

        // 帧长非法：不可能是真帧，跳过这 1 字节继续找下一个 magic。
        //
        // 不做这一步的后果是灾难性的：body 里出现 'RFM1' 相当常见（压缩数据、
        // 随机二进制都会有），把它当成帧头就会按一个荒谬的长度去等，白等到
        // 缓冲上限然后断连。跳过 1 字节是最便宜的正确做法。
        if (frameLen < protocol::frame::kMinFrameSize || frameLen > protocol::frame::kMaxFrameSize) {
            garbageBytes_ += 1;
            consume(1);
            continue;
        }

        // 整帧还没收全：**不拷贝**，直接等下一批字节。
        //
        // 这是本次修的关键一行。早先的实现走到这里时已经把整个缓冲拷过一遍了，
        // 而大帧恰恰会在这里反复命中——每来 4KB 就白白拷一次几百 KB 到几 MB。
        if (avail < frameLen) {
            return false;
        }

        // ------------------------------------------------------------------
        // 第二步：整帧收齐了，拷这一次交给 unpackFrame 做完整校验与解析。
        // ------------------------------------------------------------------
        // 一次 memcpy 把整帧摊平。scratch_ 复用（只增不减），避免每帧一次
        // 分配——这条路径每 256 KiB 就走一次。
        scratch_.resize(frameLen);
        std::memcpy(scratch_.data(), readPtr(), frameLen);

        std::size_t consumed = 0;
        const auto result = protocol::unpackFrame(scratch_.data(), scratch_.size(), frame, consumed);

        switch (result) {
        case protocol::UnPackResult::kOk:
            consume(consumed);
            ++framesRead_;
            return true;

        case protocol::UnPackResult::kNeedMoreData:
            if (consumed > 0) {
                // 头看起来对、但 unpackFrame 进一步校验（头部 CRC、路由字段）
                // 否掉了它，于是只跳过 consumed 字节继续找。这与上面的帧长
                // 检查是两层过滤：前者便宜但粗，后者完整但需要整帧。
                garbageBytes_ += consumed;
                consume(consumed);
                continue;
            }
            // consumed == 0：整帧都拷出来了却说缺字节，只能继续等。
            // 正常不会发生（上面已经用 avail >= frameLen 拦过），保留出口。
            return false;

        case protocol::UnPackResult::kProtocolError:
            status = Status::Fail(ErrorCode::kProtocol, "frame reader: unrecoverable stream error");
            // 出错后清空缓冲：这条连接已经作废，留着字节只会在下一次 next()
            // 时被重新解析一遍，产生一堆重复的错误日志。
            //
            // clear() 会同步退还进程级预算——这条连接马上要被断开，但它
            // 占的额度不能等到 FrameReader 析构才放（析构可能因为 shared_ptr
            // 环、回调在飞而拖很久）。
            clear();
            return false;
        }
    }

    return false;
}

void FrameReader::clear() noexcept
{
    buffer_.clear();
    readPos_ = 0;
    // buffer_.clear() 不释放容量，但容量不是"缓冲中的字节"，继续占着它
    // 没有意义——预算要跟着**逻辑字节**走，否则一条刚清空的大缓冲会一直
    // 挂着几十 MB 额度，而它下一帧也许只有几百字节。
    reconcileBudget();
}

void FrameReader::consume(std::size_t n) noexcept
{
    readPos_ += n;
    if (readPos_ > buffer_.size()) {
        // 调用方多消费了。不该发生；夹住比让 readPos_ 越界安全——
        // 越界之后 available() 会下溢成一个巨大的数，表现为"永远等不够"。
        readPos_ = buffer_.size();
    }

    // 压缩：读指针过半时把已消费的前缀搬掉。
    //
    // 两个条件缺一不可——
    //   阈值（readPos_ >= 64 KiB）：小帧场景下别每帧搬一次；
    //   过半（readPos_ * 2 >= size）：保证摊销 O(1)，否则"消费一点搬一点"
    //   会退化成 O(n²)。
    constexpr std::size_t kCompactThreshold = 64u * 1024;
    if (readPos_ >= kCompactThreshold && readPos_ * 2 >= buffer_.size()) {
        buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(readPos_));
        readPos_ = 0;
        // 容器小了，把多占的进程级额度退回去。不在这里退的话，预算只在
        // append 时增长、永不下落，跑一阵就"配额耗尽"——症状是所有新连接
        // 都连不上，而 used() 看起来还远没到上限。
        reconcileBudget();
    }
}

}   // namespace relayer::core::transport
