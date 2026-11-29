#include "relayer/core/net/ControlLink.h"

#include <algorithm>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "relayer/core/protocol/Pairing.h"
#include "relayer/core/session/Session.h"
#include "support/IoPump.h"

using namespace relayer::core;
using namespace relayer::core::net;
using namespace relayer::protocol;
using relayer::test::pump;
using relayer::test::pumpUntil;

// 这些用例跑真实 socket：要验证的正是"多个请求同时在飞、应答乱序返回时
// 还能各自配对"——纯字节测试抓不到顺序问题。
//
// 单独跑：core_test.exe "[controllink]"

namespace {

constexpr const char* kPassword = "correct horse battery staple";

session::SessionConfig serverConfig()
{
    session::SessionConfig c;
    c.role = session::Role::kServer;
    c.server.password = kPassword;
    c.serverId = "relayd";
    c.initialPeerId = "client-1";
    return c;
}

ControlLink::Config linkConfig(std::uint16_t port, std::chrono::seconds askTimeout = std::chrono::seconds(5))
{
    ControlLink::Config c;
    c.host = "127.0.0.1";
    c.port = port;
    c.password = kPassword;
    c.askTimeout = askTimeout;
    return c;
}

// 一个只负责"收下并攒着"的服务端：应答时机由用例决定，这样才能造出
// 乱序 / 不回 / 提前断等时序。
struct ServerStub {
    std::shared_ptr<session::Session> session;
    std::vector<Frame> received;

    void answer(const Frame& req, std::vector<char> body)
    {
        const auto type = answerForAsk(req.type);
        REQUIRE(type.has_value());
        Frame ans;
        ans.type = *type;
        ans.to = req.from;
        ans.index = req.index;   // 回显请求号：配对的唯一依据
        ans.body = std::move(body);
        (void)session->send(ans);
    }
};

std::uint16_t listen(asio::ip::tcp::acceptor& acc)
{
    acc.open(asio::ip::tcp::v4());
    acc.set_option(asio::ip::tcp::acceptor::reuse_address(true));
    acc.bind(asio::ip::tcp::endpoint(asio::ip::tcp::v4(), 0));
    acc.listen();
    return acc.local_endpoint().port();
}

session::SessionHandler stubHandler(std::shared_ptr<ServerStub> stub)
{
    session::SessionHandler h;
    h.onAuthenticated = [stub](session::Session&, std::string) {};
    h.onFrame = [stub](session::Session&, const Frame& f) { stub->received.push_back(f); };
    h.onClosed = [](std::string, relayer::Status) {};
    return h;
}

std::string bodyText(const std::vector<char>& b)
{
    return std::string(b.begin(), b.end());
}

}   // namespace

TEST_CASE("控制连接认证后可用", "[controllink][integration]")
{
    asio::io_context ctx;
    asio::ip::tcp::acceptor acc(ctx);
    const auto port = listen(acc);

    auto stub = std::make_shared<ServerStub>();
    acc.async_accept([&](const asio::error_code& ec, asio::ip::tcp::socket sock) {
        if (ec) {
            return;
        }
        stub->session = session::Session::accept(ctx, std::move(sock), serverConfig(), stubHandler(stub));
    });

    ControlLink::Handler h;
    std::string readyId;
    int readyCount = 0;
    h.onReady = [&](std::string id) {
        ++readyCount;
        readyId = std::move(id);
    };

    auto link = ControlLink::connect(ctx, linkConfig(port), h);
    REQUIRE(link != nullptr);
    REQUIRE(pumpUntil(
        ctx, [&] { return link->ready() && stub->session && stub->session->authenticated(); }, std::chrono::seconds(5)));

    REQUIRE(link->assignedId() == "client-1");
    REQUIRE(readyId == "client-1");
    // Session 会通知两次（先空 id、后真实 id），ControlLink 原样转出。
    // 这里不钉死次数（那是 Session 的实现细节），只要求至少一次。
    REQUIRE(readyCount >= 1);
    REQUIRE(link->inFlight() == 0);
}

TEST_CASE("两个请求同时在飞，应答乱序返回也各自配对", "[controllink][integration]")
{
    // 这是 uuid 配对存在的**唯一理由**。没有它，两个请求只能串行；
    // 而串行会让"列目录 + 查元信息"这种天然并行的操作变成两倍往返。
    asio::io_context ctx;
    asio::ip::tcp::acceptor acc(ctx);
    const auto port = listen(acc);

    auto stub = std::make_shared<ServerStub>();
    acc.async_accept([&](const asio::error_code& ec, asio::ip::tcp::socket sock) {
        if (ec) {
            return;
        }
        stub->session = session::Session::accept(ctx, std::move(sock), serverConfig(), stubHandler(stub));
    });

    auto link = ControlLink::connect(ctx, linkConfig(port), {});
    REQUIRE(pumpUntil(
        ctx, [&] { return link->ready() && stub->session && stub->session->authenticated(); }, std::chrono::seconds(5)));

    std::string firstAnswer;
    std::string secondAnswer;
    bool firstOk = false;
    bool secondOk = false;
    REQUIRE(link->ask(FrameType::kAskFileList, "client-1", {'A'}, [&](const ControlLink::Answer& a) {
        firstOk = a.ok;
        firstAnswer = bodyText(a.body);
    }));
    REQUIRE(link->ask(FrameType::kAskSha256, "client-1", {'B'}, [&](const ControlLink::Answer& a) {
        secondOk = a.ok;
        secondAnswer = bodyText(a.body);
    }));
    REQUIRE(link->inFlight() == 2);

    REQUIRE(pumpUntil(ctx, [&] { return stub->received.size() == 2; }, std::chrono::seconds(5)));

    // 故意先回后到的那个。
    stub->answer(stub->received[1], {'b'});
    stub->answer(stub->received[0], {'a'});

    REQUIRE(pumpUntil(ctx, [&] { return !firstAnswer.empty() && !secondAnswer.empty(); }, std::chrono::seconds(5)));
    REQUIRE(firstOk);
    REQUIRE(secondOk);
    REQUIRE(firstAnswer == "a");   // 先发的那个拿到 'a'
    REQUIRE(secondAnswer == "b");
    REQUIRE(link->inFlight() == 0);
}

TEST_CASE("对端不回应答时按超时收尾", "[controllink][integration]")
{
    asio::io_context ctx;
    asio::ip::tcp::acceptor acc(ctx);
    const auto port = listen(acc);

    auto stub = std::make_shared<ServerStub>();
    acc.async_accept([&](const asio::error_code& ec, asio::ip::tcp::socket sock) {
        if (ec) {
            return;
        }
        stub->session = session::Session::accept(ctx, std::move(sock), serverConfig(), stubHandler(stub));
    });

    // 1 秒超时：用例要快，但也要留够认证的时间——所以先等到 ready 再发请求。
    auto link = ControlLink::connect(ctx, linkConfig(port, std::chrono::seconds(1)), {});
    REQUIRE(pumpUntil(
        ctx, [&] { return link->ready() && stub->session && stub->session->authenticated(); }, std::chrono::seconds(5)));

    bool done = false;
    bool ok = true;
    relayer::ErrorCode code = relayer::ErrorCode::kUnknown;
    REQUIRE(link->ask(FrameType::kAskFileList, "client-1", {}, [&](const ControlLink::Answer& a) {
        done = true;
        ok = a.ok;
        code = a.status.code;
    }));

    REQUIRE(pumpUntil(ctx, [&] { return done; }, std::chrono::seconds(3)));
    REQUIRE_FALSE(ok);
    REQUIRE(code == relayer::ErrorCode::kTimeout);
    REQUIRE(link->inFlight() == 0);

    // 服务端确实收到了请求——失败是因为它没回，不是因为没发出去。
    REQUIRE(stub->received.size() == 1);
}

TEST_CASE("慢请求到期时连接还活着就续期，不按单轮时限失败", "[controllink][integration][slow]")
{
    // 整文件哈希、解压、递归删除的应答在对端干完之后才发，时长由数据量
    // 决定——固定时限只能把"误判成对端离线"的阈值往后挪。这里把单轮时限
    // 压到 1 秒（远小于真实哈希），验证到期后会续，而不是回一个超时。
    asio::io_context ctx;
    asio::ip::tcp::acceptor acc(ctx);
    const auto port = listen(acc);

    auto stub = std::make_shared<ServerStub>();
    acc.async_accept([&](const asio::error_code& ec, asio::ip::tcp::socket sock) {
        if (ec) {
            return;
        }
        stub->session = session::Session::accept(ctx, std::move(sock), serverConfig(), stubHandler(stub));
    });

    auto link = ControlLink::connect(ctx, linkConfig(port), {});
    REQUIRE(pumpUntil(
        ctx, [&] { return link->ready() && stub->session && stub->session->authenticated(); }, std::chrono::seconds(5)));

    bool done = false;
    bool ok = true;
    REQUIRE(link->ask(
        FrameType::kAskSha256, "client-1", {},
        [&](const ControlLink::Answer& a) {
            done = true;
            ok = a.ok;
        },
        std::chrono::seconds(1), true));

    // 跨过单轮时限：没续期的话这里已经超时收场了。
    pump(ctx, std::chrono::milliseconds(1600));
    REQUIRE_FALSE(done);
    REQUIRE(link->inFlight() == 1);

    // 迟到的应答仍然要能用：续期不能把请求变成"只等不读"。
    REQUIRE(stub->received.size() == 1);
    stub->answer(stub->received.at(0), std::vector<char>{'h', 'i'});
    REQUIRE(pumpUntil(ctx, [&] { return done; }, std::chrono::seconds(3)));
    REQUIRE(ok);
    REQUIRE(link->inFlight() == 0);
}

TEST_CASE("慢请求续期有总时长上限，不会永久等待", "[controllink][integration][slow]")
{
    // 续期必须封顶：对端进程活着、心跳正常，但这个请求永远不回（比如对端
    // 的实现有 bug）时，请求不能挂到天荒地老。
    asio::io_context ctx;
    asio::ip::tcp::acceptor acc(ctx);
    const auto port = listen(acc);

    auto stub = std::make_shared<ServerStub>();
    acc.async_accept([&](const asio::error_code& ec, asio::ip::tcp::socket sock) {
        if (ec) {
            return;
        }
        stub->session = session::Session::accept(ctx, std::move(sock), serverConfig(), stubHandler(stub));
    });

    auto cfg = linkConfig(port);
    cfg.slowAskTotal = std::chrono::seconds(2);
    auto link = ControlLink::connect(ctx, cfg, {});
    REQUIRE(pumpUntil(
        ctx, [&] { return link->ready() && stub->session && stub->session->authenticated(); }, std::chrono::seconds(5)));

    bool done = false;
    bool ok = true;
    relayer::ErrorCode code = relayer::ErrorCode::kUnknown;
    REQUIRE(link->ask(
        FrameType::kAskSha256, "client-1", {},
        [&](const ControlLink::Answer& a) {
            done = true;
            ok = a.ok;
            code = a.status.code;
        },
        std::chrono::seconds(1), true));

    // 先跨过第一轮 1 秒：必须还在飞。少了这一条，这个用例证明不了"续期
    // 有上限"——1 秒就到期的普通超时也能让它通过。
    const auto t0 = std::chrono::steady_clock::now();
    pump(ctx, std::chrono::milliseconds(1200));
    CAPTURE(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count(), done,
            link->inFlight());
    REQUIRE_FALSE(done);
    REQUIRE(link->inFlight() == 1);

    // 1 + 1 = 2 秒是上限，第三轮不再续。
    REQUIRE(pumpUntil(ctx, [&] { return done; }, std::chrono::seconds(6)));
    REQUIRE_FALSE(ok);
    REQUIRE(code == relayer::ErrorCode::kTimeout);
    REQUIRE(link->inFlight() == 0);
}

TEST_CASE("应答类型与请求不匹配时立即失败", "[controllink][integration]")
{
    // 请求号对上、类型不对：说明对端回错了。让它挂到超时是最糟的处理——
    // 用户看到的是"网络慢"，而真实原因是协议实现有 bug。
    asio::io_context ctx;
    asio::ip::tcp::acceptor acc(ctx);
    const auto port = listen(acc);

    auto stub = std::make_shared<ServerStub>();
    acc.async_accept([&](const asio::error_code& ec, asio::ip::tcp::socket sock) {
        if (ec) {
            return;
        }
        stub->session = session::Session::accept(ctx, std::move(sock), serverConfig(), stubHandler(stub));
    });

    auto link = ControlLink::connect(ctx, linkConfig(port), {});
    REQUIRE(pumpUntil(
        ctx, [&] { return link->ready() && stub->session && stub->session->authenticated(); }, std::chrono::seconds(5)));

    bool done = false;
    bool ok = true;
    REQUIRE(link->ask(FrameType::kAskFileList, "client-1", {}, [&](const ControlLink::Answer& a) {
        done = true;
        ok = a.ok;
    }));
    REQUIRE(pumpUntil(ctx, [&] { return stub->received.size() == 1; }, std::chrono::seconds(5)));

    // 回一个类型不对的应答，但请求号是对的。
    Frame wrong;
    wrong.type = FrameType::kAnswerSha256;
    wrong.to = stub->received[0].from;
    wrong.index = stub->received[0].index;
    (void)stub->session->send(wrong);

    REQUIRE(pumpUntil(ctx, [&] { return done; }, std::chrono::seconds(3)));
    REQUIRE_FALSE(ok);
    REQUIRE(link->inFlight() == 0);
}

TEST_CASE("关闭连接时挂起的请求全部失败", "[controllink][integration]")
{
    asio::io_context ctx;
    asio::ip::tcp::acceptor acc(ctx);
    const auto port = listen(acc);

    auto stub = std::make_shared<ServerStub>();
    acc.async_accept([&](const asio::error_code& ec, asio::ip::tcp::socket sock) {
        if (ec) {
            return;
        }
        stub->session = session::Session::accept(ctx, std::move(sock), serverConfig(), stubHandler(stub));
    });

    auto link = ControlLink::connect(ctx, linkConfig(port), {});
    REQUIRE(pumpUntil(
        ctx, [&] { return link->ready() && stub->session && stub->session->authenticated(); }, std::chrono::seconds(5)));

    int failed = 0;
    int succeeded = 0;
    REQUIRE(
        link->ask(FrameType::kAskFileList, "client-1", {}, [&](const ControlLink::Answer& a) { a.ok ? ++succeeded : ++failed; }));
    REQUIRE(
        link->ask(FrameType::kAskSha256, "client-1", {}, [&](const ControlLink::Answer& a) { a.ok ? ++succeeded : ++failed; }));
    REQUIRE(link->inFlight() == 2);

    link->close();
    // close 是同步收尾的：调用返回时挂起的请求已经全部失败，不必再等事件循环。
    REQUIRE(failed == 2);
    REQUIRE(succeeded == 0);
    REQUIRE(link->inFlight() == 0);
    REQUIRE_FALSE(link->ready());
}

TEST_CASE("未就绪时发请求直接拒绝，不产生挂起项", "[controllink]")
{
    // 没有真实连接：connect 会失败，ready 永远是 false。
    // 这里只验证"没连上就别把请求塞进表里"——否则请求会挂在那里等一个
    // 永远不会来的应答，直到超时才报错。
    asio::io_context ctx;
    auto link = ControlLink::connect(ctx, linkConfig(1), {});   // 端口 1 必然连不上
    REQUIRE(link != nullptr);
    REQUIRE_FALSE(link->ready());

    bool called = false;
    REQUIRE_FALSE(link->ask(FrameType::kAskFileList, "client-1", {}, [&](const ControlLink::Answer&) { called = true; }));
    REQUIRE_FALSE(called);
    REQUIRE(link->inFlight() == 0);
}

TEST_CASE("非请求帧不能走 ask", "[controllink]")
{
    asio::io_context ctx;
    auto link = ControlLink::connect(ctx, linkConfig(1), {});
    // 数据帧 / 认证帧都不是"请求-应答"语义，传进来就是调用方用错了类型。
    REQUIRE_FALSE(link->ask(FrameType::kChunkRequestData, "x", {}, [](const ControlLink::Answer&) {}));
    REQUIRE_FALSE(link->ask(FrameType::kAuthChallenge, "x", {}, [](const ControlLink::Answer&) {}));
}

// ===========================================================================
// 延后应答（kDeferred）
// ===========================================================================
//
// 这两条锁住的是"慢活不能挡住控制连接"这个机制。它对应的真实故障是：
// 目录取回要在对端打包一个 80 MiB 的目录（实测 40 秒以上），打包跑在
// io 线程上时心跳停摆，中继 20s + 10s 判本端失联并断开——打包做完发现
// 连接已经没了，请求方等到 120s 超时才报"对端可能已离线"。

TEST_CASE("慢请求延后应答，期间控制连接照常可用", "[controllink][integration][deferred]")
{
    asio::io_context ctx;
    asio::ip::tcp::acceptor acc(ctx);
    const auto port = listen(acc);

    auto stub = std::make_shared<ServerStub>();
    acc.async_accept([&](const asio::error_code& ec, asio::ip::tcp::socket sock) {
        if (ec) {
            return;
        }
        stub->session = session::Session::accept(ctx, std::move(sock), serverConfig(), stubHandler(stub));
    });

    // handler 在 io 线程上填它，用例线程取用，所以要带锁——真实代码里
    // reply 就是从 io 线程交给工作线程的那张凭据。
    struct Deferred {
        std::mutex mu;
        std::shared_ptr<ControlLink::Reply> reply;
        bool captured = false;
    };
    auto dfr = std::make_shared<Deferred>();

    ControlLink::Handler h;
    h.onPeerRequest = [dfr](const Frame&, Frame&, ControlLink::Reply reply) {
        {
            const std::lock_guard<std::mutex> lk(dfr->mu);
            dfr->reply = std::make_shared<ControlLink::Reply>(std::move(reply));
            dfr->captured = true;
        }
        return ControlLink::Disposition::kDeferred;
    };

    auto link = ControlLink::connect(ctx, linkConfig(port), h);
    REQUIRE(pumpUntil(
        ctx, [&] { return link->ready() && stub->session && stub->session->authenticated(); }, std::chrono::seconds(5)));

    auto countOf = [&stub](FrameType t) {
        return std::count_if(stub->received.begin(), stub->received.end(), [t](const Frame& f) { return f.type == t; });
    };
    auto firstOf = [&stub](FrameType t) -> const Frame* {
        for (const auto& f : stub->received) {
            if (f.type == t) {
                return &f;
            }
        }
        return nullptr;
    };

    // 对端发来一个"慢"请求。这里用 kAskSha256 代表打包/解压/删树那一类。
    Frame req;
    req.type = FrameType::kAskSha256;
    req.from = "relayd";
    req.to = "client-1";
    req.index = 777;
    req.body = {'p'};
    REQUIRE(stub->session->send(req).ok());

    REQUIRE(pumpUntil(
        ctx,
        [&] {
            const std::lock_guard<std::mutex> lk(dfr->mu);
            return dfr->captured;
        },
        std::chrono::seconds(5)));

    // 第一件事：kDeferred 就是"现在不回"。当场回一个"正在处理"的假应答
    // 会让对端以为这就是结果。
    pump(ctx, std::chrono::milliseconds(50));
    REQUIRE(countOf(FrameType::kAnswerSha256) == 0);

    // 第二件事：这条慢请求悬着的时候，控制连接**必须**照常能跑别的请求。
    // 打包那 40 秒里如果连列举都发不出去，用户看到的就是整个界面僵住。
    bool listOk = false;
    REQUIRE(link->ask(FrameType::kAskFileList, "relayd", {'L'}, [&](const ControlLink::Answer& a) { listOk = a.ok; }));
    REQUIRE(pumpUntil(ctx, [&] { return countOf(FrameType::kAskFileList) == 1; }, std::chrono::seconds(5)));
    stub->answer(*firstOf(FrameType::kAskFileList), {'o'});
    REQUIRE(pumpUntil(ctx, [&] { return listOk; }, std::chrono::seconds(5)));

    // 第三件事：工作线程干完活，从**另一个线程**回帧。回帧要能被正确
    // 填上 to/index，重复回要被忽略——对端收到两条应答会按"应答与请求
    // 不匹配"把连接上的请求收掉，比不回更糟。
    std::shared_ptr<ControlLink::Reply> reply;
    {
        const std::lock_guard<std::mutex> lk(dfr->mu);
        reply = dfr->reply;
    }
    REQUIRE(reply != nullptr);
    REQUIRE_FALSE(reply->answered());

    std::thread worker([reply] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        Frame ans;
        ans.type = FrameType::kAnswerSha256;
        ans.body = {'D', 'E', 'A', 'D'};
        reply->send(ans);
        ans.body = {'B', 'E', 'E', 'F'};   // 第二次必须无效
        reply->send(ans);
    });

    const bool arrived = pumpUntil(ctx, [&] { return countOf(FrameType::kAnswerSha256) == 1; }, std::chrono::seconds(5));
    worker.join();
    REQUIRE(arrived);
    REQUIRE(reply->answered());

    const Frame* answer = firstOf(FrameType::kAnswerSha256);
    REQUIRE(answer != nullptr);
    REQUIRE(answer->to == "relayd");   // 回给请求方，不是回给自己
    REQUIRE(answer->index == 777);     // 回显请求号：配对的唯一依据
    REQUIRE(bodyText(answer->body) == "DEAD");

    pump(ctx, std::chrono::milliseconds(50));
    REQUIRE(countOf(FrameType::kAnswerSha256) == 1);
}

TEST_CASE("延后应答未发出时连接被关闭，迟到的应答被丢弃", "[controllink][integration][deferred]")
{
    // 打包做到一半用户点了断开，或者中继把连接掐了——这时 Reply 还可能
    // 在工作线程手里。它必须能安全地"发不出去"，而不是踩到已经析构的
    // Session（那是一条 UAF，只在慢活 + 断连同时发生时才露面）。
    asio::io_context ctx;
    asio::ip::tcp::acceptor acc(ctx);
    const auto port = listen(acc);

    auto stub = std::make_shared<ServerStub>();
    acc.async_accept([&](const asio::error_code& ec, asio::ip::tcp::socket sock) {
        if (ec) {
            return;
        }
        stub->session = session::Session::accept(ctx, std::move(sock), serverConfig(), stubHandler(stub));
    });

    std::shared_ptr<ControlLink::Reply> reply;
    bool captured = false;

    ControlLink::Handler h;
    h.onPeerRequest = [&](const Frame&, Frame&, ControlLink::Reply r) {
        reply = std::make_shared<ControlLink::Reply>(std::move(r));
        captured = true;
        return ControlLink::Disposition::kDeferred;
    };

    auto link = ControlLink::connect(ctx, linkConfig(port), h);
    REQUIRE(pumpUntil(
        ctx, [&] { return link->ready() && stub->session && stub->session->authenticated(); }, std::chrono::seconds(5)));

    Frame req;
    req.type = FrameType::kAskSha256;
    req.from = "relayd";
    req.to = "client-1";
    req.index = 42;
    REQUIRE(stub->session->send(req).ok());
    REQUIRE(pumpUntil(ctx, [&] { return captured; }, std::chrono::seconds(5)));
    REQUIRE(reply != nullptr);

    link->close();
    pump(ctx, std::chrono::milliseconds(100));

    Frame ans;
    ans.type = FrameType::kAnswerSha256;
    ans.body = {'x'};
    reply->send(ans);   // 不应崩溃、不应发出
    pump(ctx, std::chrono::milliseconds(100));

    const bool anyAnswer = std::any_of(stub->received.begin(), stub->received.end(),
                                       [](const Frame& f) { return f.type == FrameType::kAnswerSha256; });
    REQUIRE_FALSE(anyAnswer);
    REQUIRE(reply->answered());   // 已经"用掉"，但没送到
}
