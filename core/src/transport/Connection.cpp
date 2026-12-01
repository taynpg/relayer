#include "relayer/core/transport/Connection.h"

#include <asio/bind_executor.hpp>
#include <asio/connect.hpp>
#include <asio/post.hpp>
#include <asio/write.hpp>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace relayer::core::transport {

std::string_view toString(ConnectionState s) noexcept
{
    switch (s) {
    case ConnectionState::kConnecting:
        return "connecting";
    case ConnectionState::kOpen:
        return "open";
    case ConnectionState::kClosing:
        return "closing";
    case ConnectionState::kClosed:
        return "closed";
    }
    return "unknown";
}

namespace {

// ---------------------------------------------------------------------------
// 链路吞吐探针（临时诊断，RELAYER_PROF=1 打开）
// ---------------------------------------------------------------------------
//
// 要回答的问题只有一个：链路上每 256 KiB 的 12 ms 到底花在哪一侧。
// 拆成四段量：
//   - 每次读拿到多少字节（是大缓冲被 RCVBUF 切成小段，还是真的一次 256K）
//   - arm → 完成 的时长（内核里等数据的时间）
//   - 相邻两次完成之间的间隔（应用层重新 arm 的间隙）
//   - 写的完成间隔（发送端推得快不快）
using IoClock = std::chrono::steady_clock;

struct IoProf {
    bool on = std::getenv("RELAYER_PROF") != nullptr;
    std::uint64_t reads = 0;
    std::uint64_t readBytes = 0;
    std::uint64_t smallReads = 0;   // 单次读小于 128 KiB 的次数
    std::uint64_t tinyReads = 0;    // 单次读小于 32 KiB 的次数
    std::uint64_t readWaitNs = 0;   // arm → 完成
    std::uint64_t readGapNs = 0;    // 相邻完成间隔
    std::uint64_t readGapCount = 0;
    std::uint64_t writes = 0;
    std::uint64_t writeBytes = 0;
    std::uint64_t writeGapNs = 0;
    std::uint64_t writeGapCount = 0;
    IoClock::time_point armed{};
    IoClock::time_point lastReadDone{};
    IoClock::time_point lastWriteDone{};

    ~IoProf()
    {
        if (!on || (reads == 0 && writes == 0)) {
            return;
        }
        const double n = static_cast<double>(reads == 0 ? 1 : reads);
        std::fprintf(stderr, "[prof] conn 读: 次数=%.0f 均字节=%.0f 小读(<128K)=%.0f 极小(<32K)=%.0f\n",
                     static_cast<double>(reads), static_cast<double>(readBytes) / n, static_cast<double>(smallReads),
                     static_cast<double>(tinyReads));
        std::fprintf(stderr, "[prof] conn 读: arm→完成均=%.3fms 相邻完成间隔均=%.3fms\n",
                     static_cast<double>(readWaitNs) / 1e6 / n,
                     readGapCount > 0 ? static_cast<double>(readGapNs) / 1e6 / static_cast<double>(readGapCount) : 0.0);
        std::fprintf(stderr, "[prof] conn 写: 次数=%.0f 均字节=%.0f 完成间隔均=%.3fms\n", static_cast<double>(writes),
                     static_cast<double>(writeBytes) / static_cast<double>(writes == 0 ? 1 : writes),
                     writeGapCount > 0 ? static_cast<double>(writeGapNs) / 1e6 / static_cast<double>(writeGapCount) : 0.0);
        std::fflush(stderr);
    }
};

IoProf& ioProf()
{
    static IoProf p;
    return p;
}

// 在 socket 上落连接级选项。
//
// 失败一律忽略：这些是"锦上添花"的调优，任何一个设不上都只是慢，不该让
// 一条本来能用的连接连不上。系统拒绝（权限、不支持的取值）是正常现象。
void tuneSocket(asio::ip::tcp::socket& sock, const ConnectionOptions& opt) noexcept
{
    asio::error_code ec;
    if (opt.noDelay) {
        sock.set_option(asio::ip::tcp::no_delay(true), ec);
    }
    if (opt.socketBufferBytes > 0) {
        const auto size = static_cast<int>(std::min<std::size_t>(opt.socketBufferBytes, 1u << 30));
        sock.set_option(asio::socket_base::receive_buffer_size(size), ec);
        sock.set_option(asio::socket_base::send_buffer_size(size), ec);
    }
}

std::string formatPeer(const asio::ip::tcp::socket& s)
{
    asio::error_code ec;
    const auto ep = s.remote_endpoint(ec);
    if (ec) {
        return "<unknown>";
    }
    std::string out = ep.address().to_string();
    out.push_back(':');
    out.append(std::to_string(ep.port()));
    return out;
}

}   // namespace

Connection::Connection(asio::io_context& ctx, asio::ip::tcp::socket socket, ConnectionHandler handler, ConnectionOptions options)
    : strand_(asio::make_strand(ctx)), socket_(std::move(socket)), writeTimer_(ctx), handler_(std::move(handler)),
      options_(options), readBuffer_(options.readChunk)
{
}

Connection::~Connection() = default;

// ---------------------------------------------------------------------------
// 建连
// ---------------------------------------------------------------------------

std::shared_ptr<Connection> Connection::connect(asio::io_context& ctx, const std::string& host, std::uint16_t port,
                                                ConnectionHandler handler, ConnectionOptions options)
{
    // 先建一个"未连接"的 socket 包进 Connection，这样连接过程中的失败
    // 也能走同一条 doClose 路径。否则就要为"建连失败"单独写一套通知逻辑。
    asio::ip::tcp::socket sock(ctx);
    auto conn = std::shared_ptr<Connection>(new Connection(ctx, std::move(sock), std::move(handler), options));
    conn->peer_ = host + ":" + std::to_string(port);

    auto resolver = std::make_shared<asio::ip::tcp::resolver>(ctx);

    // 捕 conn 让它保持存活；resolver 也要捕，否则 async_resolve 期间
    // resolver 被销毁会导致回调访问已释放对象。
    resolver->async_resolve(
        host, std::to_string(port),
        asio::bind_executor(
            conn->strand_, [conn, resolver](const asio::error_code& ec, asio::ip::tcp::resolver::results_type results) {
                if (ec) {
                    conn->doClose(Status::Fail(ErrorCode::kUnknown, "resolve failed: " + ec.message()));
                    return;
                }

                // async_connect 会依次尝试解析出的每个地址（IPv4 / IPv6）
                asio::async_connect(conn->socket_, results,
                                    asio::bind_executor(conn->strand_, [conn](const asio::error_code& cec, const auto&) {
                                        if (cec) {
                                            conn->doClose(Status::Fail(ErrorCode::kUnknown, "connect failed: " + cec.message()));
                                            return;
                                        }
                                        conn->peer_ = formatPeer(conn->socket_);
                                        conn->state_ = ConnectionState::kOpen;
                                        tuneSocket(conn->socket_, conn->options_);
                                        conn->startRead();
                                        // 连接建立前 send() 排进队列的帧，
                                        // 这时候才能真的写出去
                                        conn->startWrite();
                                        conn->notifyEstablished();
                                    }));
            }));

    return conn;
}

std::shared_ptr<Connection> Connection::adopt(asio::io_context& ctx, asio::ip::tcp::socket socket, ConnectionHandler handler,
                                              ConnectionOptions options)
{
    auto conn = std::shared_ptr<Connection>(new Connection(ctx, std::move(socket), std::move(handler), options));
    conn->peer_ = formatPeer(conn->socket_);
    conn->state_ = ConnectionState::kOpen;
    tuneSocket(conn->socket_, conn->options_);

    // startRead 会提交异步操作（持有 shared_from_this），所以对象在回到
    // 事件循环之前不会死。onEstablished 因此可以安全地投递到 strand 上，
    // 而不是在这里同步调用——同步调会让调用方在自己的构造函数里被回调。
    conn->startRead();
    conn->notifyEstablished();
    return conn;
}

// ---------------------------------------------------------------------------
// 连接就绪通知
// ---------------------------------------------------------------------------

void Connection::notifyEstablished()
{
    auto notify = handler_.onEstablished;
    if (!notify) {
        return;
    }
    // 投递而不是直接调用。理由与 doClose 里那段一样：上层很可能在回调里
    // 丢掉或替换自己持有的 shared_ptr，同步调用时 this 还处在"半初始化"的
    // 调用栈里（比如 adopt 刚返回之前）。投递到 strand 之后，回调执行时
    // 一切状态都已经稳定。
    asio::post(strand_, [n = std::move(notify)]() mutable { n(); });
}

// ---------------------------------------------------------------------------
// 读
// ---------------------------------------------------------------------------

void Connection::startRead()
{
    if (!isActive()) {
        return;
    }

    ioProf().armed = IoClock::now();

    socket_.async_read_some(asio::buffer(readBuffer_),
                            asio::bind_executor(strand_, [self = shared_from_this()](const asio::error_code& ec, std::size_t n) {
                                if (ec) {
                                    // 对端正常关闭（EOF）不是错误，用空 Status 表示
                                    if (ec == asio::error::eof || ec == asio::error::connection_reset) {
                                        self->doClose(Status::Ok());
                                    } else {
                                        self->doClose(Status::Fail(ErrorCode::kIoError, "read failed: " + ec.message()));
                                    }
                                    return;
                                }

                                if (auto& p = ioProf(); p.on) {
                                    const auto now = IoClock::now();
                                    ++p.reads;
                                    p.readBytes += n;
                                    if (n < 128u * 1024) {
                                        ++p.smallReads;
                                    }
                                    if (n < 32u * 1024) {
                                        ++p.tinyReads;
                                    }
                                    p.readWaitNs += static_cast<std::uint64_t>(
                                        std::chrono::duration_cast<std::chrono::nanoseconds>(now - p.armed).count());
                                    if (p.lastReadDone != IoClock::time_point{}) {
                                        p.readGapNs += static_cast<std::uint64_t>(
                                            std::chrono::duration_cast<std::chrono::nanoseconds>(now - p.lastReadDone).count());
                                        ++p.readGapCount;
                                    }
                                    p.lastReadDone = now;
                                }

                                self->bytesReceived_ += n;

                                const auto st = self->reader_.append(self->readBuffer_.data(), n);
                                if (!st.ok()) {
                                    self->doClose(st);
                                    return;
                                }

                                // 把能解的帧全部解完，不能只解一个就回去等：一次 read 可能收到
                                // 好几帧，剩下的如果留在缓冲里，要等下一次 read 才会被处理，
                                // 而对端可能已经不再发数据了。
                                protocol::Frame frame;
                                Status frameStatus;
                                while (self->reader_.next(frame, frameStatus)) {
                                    if (self->handler_.onFrame) {
                                        self->handler_.onFrame(frame);
                                    }
                                    // 回调里可能已经调用了 close()，那就不要再继续派发
                                    if (!self->isActive()) {
                                        return;
                                    }
                                }

                                if (!frameStatus.ok()) {
                                    self->doClose(frameStatus);
                                    return;
                                }

                                self->startRead();
                            }));
}

// ---------------------------------------------------------------------------
// 写
// ---------------------------------------------------------------------------

Status Connection::send(const protocol::Frame& frame)
{
    // 允许在 kConnecting 阶段入队：客户端连上之后要立刻发握手的第一帧，
    // 让它等"连上了"再发没有意义，而且会让调用方多写一层状态判断。
    // 其余状态（Closing / Closed）一律拒。
    if (state_ != ConnectionState::kOpen && state_ != ConnectionState::kConnecting) {
        return Status::Fail(ErrorCode::kProtocol, "connection is not open");
    }

    std::vector<char> wire;
    const auto st = protocol::packFrameChecked(frame, wire);
    if (!st.ok()) {
        // 帧本身非法（字段超长等）。这是调用方的 bug，不是连接的错，
        // 所以不关闭连接——但要报上去。
        return st;
    }

    const bool bulk = protocol::isBulkFrame(frame.type);
    if (pendingControlBytes_ + pendingBulkBytes_ + wire.size() > options_.maxPendingWrites) {
        // 对端不读，我们的队列在涨。继续排下去会吃光内存。
        // 断开是唯一正确的选择：这已经不是"慢"，是"对面不收"。
        doClose(Status::Fail(ErrorCode::kNoSpace, "send queue overflow: peer is not reading"));
        return Status::Fail(ErrorCode::kNoSpace, "send queue overflow");
    }

    ++framesSent_;
    const std::size_t size = wire.size();
    if (bulk) {
        pendingBulkBytes_ += size;
        bulkQueue_.push_back(std::move(wire));
    } else {
        pendingControlBytes_ += size;
        controlQueue_.push_back(std::move(wire));
    }

    if (!writing_) {
        startWrite();
    }
    return Status::Ok();
}

void Connection::startWrite()
{
    // 控制队列优先。空指针判断放在前面而不是用下标索引：两个队列是独立的
    // 成员，选中的那个要在异步回调里继续用，所以必须记下"这一次写的是哪条"。
    const bool fromControl = !controlQueue_.empty();
    auto& queue = fromControl ? controlQueue_ : bulkQueue_;

    if (queue.empty() || !isActive()) {
        writing_ = false;
        return;
    }

    writing_ = true;

    // 一次只发队首那一帧。发完再从回调里发下一帧。
    //
    // 为什么不在一个 async_write 里发所有待发数据：那样会让多个帧挤在
    // 一次系统调用里，虽然 TCP 层面没问题，但无法逐帧统计，而且一旦
    // 中途出错，很难知道是哪一帧的边界断的。逐帧发让错误定位简单得多。
    // 单帧写超时：从这一帧真正开始写的那一刻计时。
    //
    // 不能从入队算起：排队本身可能合法地很长（前面还有别的帧要发），
    // 从入队计时会把"慢"误判成"死"。
    if (options_.writeTimeout.count() > 0) {
        writeTimer_.expires_after(options_.writeTimeout);
        writeTimer_.async_wait(asio::bind_executor(strand_, [self = shared_from_this()](const asio::error_code& ec) {
            // operation_aborted 是我们自己取消的（写完成、或连接已关）。
            if (ec) {
                return;
            }
            // 到这里说明这一帧写了整整 writeTimeout 还没写完。TCP 发送
            // 窗口被对端堵死，队列已经不会动了——控制帧也发不出去，
            // 上层只会一直等到自己的空闲超时。主动断开，让错误立刻可见。
            self->doClose(Status::Fail(ErrorCode::kTimeout, "write stalled: peer is not reading"));
        }));
    }

    const auto& front = queue.front();
    asio::async_write(
        socket_, asio::buffer(front),
        asio::bind_executor(strand_, [self = shared_from_this(), fromControl](const asio::error_code& ec, std::size_t n) {
            // 这一帧已经有结论了，停掉超时计时。
            self->writeTimer_.cancel();

            if (ec) {
                self->doClose(Status::Fail(ErrorCode::kIoError, "write failed: " + ec.message()));
                return;
            }

            self->bytesSent_ += n;
            if (auto& p = ioProf(); p.on) {
                const auto now = IoClock::now();
                ++p.writes;
                p.writeBytes += n;
                if (p.lastWriteDone != IoClock::time_point{}) {
                    p.writeGapNs += static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(now - p.lastWriteDone).count());
                    ++p.writeGapCount;
                }
                p.lastWriteDone = now;
            }
            // 用与发起时同一个 fromControl 选队列：这期间
            // 另一条队列可能已经被追加了新帧，但**队首**
            // 永远是发起那次写的那一帧。
            auto& q = fromControl ? self->controlQueue_ : self->bulkQueue_;
            if (!q.empty()) {
                const std::size_t done = q.front().size();
                if (fromControl) {
                    self->pendingControlBytes_ -= done;
                } else {
                    self->pendingBulkBytes_ -= done;
                }
                q.pop_front();
            }

            self->startWrite();
        }));
}

// ---------------------------------------------------------------------------
// 关闭
// ---------------------------------------------------------------------------

void Connection::close()
{
    doClose(Status::Ok());
}

void Connection::doClose(Status reason)
{
    // 幂等保护：onClosed 只允许通知一次。
    //
    // 没有这个保护的话，读和写可能各自报错（对端 RST 时很常见：读报
    // connection_reset、写报 broken_pipe），两条路径都会走到这里，
    // 上层就会收到两次 onClosed 并对同一份资源释放两次。
    if (state_ == ConnectionState::kClosed || state_ == ConnectionState::kClosing) {
        return;
    }
    state_ = ConnectionState::kClosing;

    // 只取消，不等待。等待回调返回在 strand 上会死锁（见头文件说明）。
    asio::error_code ignored;
    // 这个 asio 版本的 basic_waitable_timer 没有 cancel(ec) 重载，
    // cancel() 在无操作时也不会抛（定时器已过期/未设置都算成功）。
    writeTimer_.cancel();
    socket_.shutdown(asio::ip::tcp::socket::shutdown_both, ignored);
    socket_.close(ignored);

    controlQueue_.clear();
    bulkQueue_.clear();
    pendingControlBytes_ = 0;
    pendingBulkBytes_ = 0;
    writing_ = false;
    reader_.clear();

    state_ = ConnectionState::kClosed;

    if (closedNotified_) {
        return;
    }
    closedNotified_ = true;

    // 把 handler 取出来再投递，而不是在投递时读 this->handler_。
    //
    // 原因：上层很可能在 onClosed 里丢掉最后一个 shared_ptr<Connection>，
    // 那一刻 this 就被销毁了。如果投递的 lambda 还捕着 this 去访问
    // handler_，就是 use-after-free。先把 std::function 拷一份出来，
    // 之后 lambda 只持有这份拷贝，与 this 的生死无关。
    auto notify = handler_.onClosed;
    if (!notify) {
        return;
    }

    asio::post(strand_, [n = std::move(notify), r = std::move(reason)]() mutable { n(std::move(r)); });
}

}   // namespace relayer::core::transport
