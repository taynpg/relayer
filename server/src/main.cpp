#include <asio/io_context.hpp>
#include <asio/signal_set.hpp>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>
#include <string_view>

#include "relayer/common/Console.h"
#include "relayer/common/TimerResolution.h"
#include "relayer/server/Server.h"

// relayerd 的入口。
//
// 刻意不引第三方参数库：参数只有五六个，而"多一个依赖"对一个要被
// 静态打包、要在干净机器上解压即用的服务端来说不值得。手写的解析也
// 更容易给出准确的中文报错。
//
// 退出码约定：
//   0  正常（收到 SIGINT/SIGTERM）
//   1  参数错误
//   2  启动失败（端口占用、口令缺失等）

namespace {

constexpr int kExitOk = 0;
constexpr int kExitUsage = 1;
constexpr int kExitStartup = 2;

void printUsage()
{
    std::printf("用法: relayerd [选项]\n"
                "\n"
                "选项:\n"
                "  -l, --listen <addr>    监听地址（默认 0.0.0.0）\n"
                "  -p, --port <port>      监听端口，0 表示由系统分配（默认 9527）\n"
                "      --id <name>        服务端在协议里的身份（默认 relayerd）\n"
                "      --password <pw>    认证口令。不提供时必须显式 --allow-no-auth\n"
                "      --allow-no-auth    关闭认证（危险：任何能连上的人都能接入中继）\n"
                "      --max-peers <n>    在线对端上限（默认 1024）\n"
                "      --drop-data-frames <n[,n...]>\n"
                "                         测试专用：丢弃第 n 个转发的传输数据帧（从 1 起）\n"
                "  -h, --help             显示本帮助\n"
                "\n"
                "双击启动（不带任何参数）等价于：\n"
                "  relayerd --listen 0.0.0.0 --port 9527 --allow-no-auth\n"
                "启动日志里会额外打一条警告。要口令就从命令行带 --password 起。\n"
                "\n"
                "安全说明：命令行不传 --password 时默认**拒绝启动**，而不是悄悄变成\n"
                "开放服务端。一个忘记配口令就上线的中继等于任何人都能借它传文件。\n"
                "例外只有上面那条\"零个参数\"：它只可能来自资源管理器里双击，人就\n"
                "在跟前，且日志会明写\"认证=关闭\"。\n");
}

// 双击启动时，控制台窗口是用户唯一能读到错误的地方：出错后立刻退出，
// 窗口一闪就没了，等于什么都没说。只在 argc == 1 时等一次回车。
//
// 带参数的调用（脚本、e2e）一律不问，否则一条失败命令会永远挂在那里。
// stdin 被重定向或关闭时 getchar() 直接返回 EOF，也卡不住。
void pauseBeforeExit(int argc)
{
    if (argc != 1) {
        return;
    }
    std::printf("\n按回车键退出……\n");
    std::fflush(stdout);
    std::getchar();
}

struct ParseResult {
    bool ok = false;
    bool showHelp = false;
    // 零个参数启动（双击）。只为日志与"出错别闪退"服务，不影响其它规则。
    bool localDefault = false;
    relayer::server::ServerConfig config;
};

ParseResult parseArgs(int argc, char** argv)
{
    ParseResult r;
    r.config.port = 9527;

    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];

        // 需要跟一个值的选项。抽成 lambda 是为了统一处理"忘了给值"：
        // 少一个参数值是最常见的命令行错误，而默认行为（把它当成空串）
        // 会让服务端以一个空口令启动。
        const auto takeValue = [&](std::string_view opt, std::string& out) -> bool {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "错误: %.*s 需要一个值\n", static_cast<int>(opt.size()), opt.data());
                return false;
            }
            out = argv[++i];
            return true;
        };

        if (a == "-h" || a == "--help") {
            r.showHelp = true;
            r.ok = true;
            return r;
        }

        if (a == "-l" || a == "--listen") {
            if (!takeValue(a, r.config.listenAddress)) {
                return r;
            }
        } else if (a == "-p" || a == "--port") {
            std::string v;
            if (!takeValue(a, v)) {
                return r;
            }
            try {
                const auto n = std::stoul(v);
                if (n > 65535) {
                    std::fprintf(stderr, "错误: 端口超出范围: %s\n", v.c_str());
                    return r;
                }
                r.config.port = static_cast<std::uint16_t>(n);
            } catch (const std::exception&) {
                std::fprintf(stderr, "错误: 端口不是数字: %s\n", v.c_str());
                return r;
            }
        } else if (a == "--id") {
            if (!takeValue(a, r.config.serverId)) {
                return r;
            }
        } else if (a == "--password") {
            if (!takeValue(a, r.config.password)) {
                return r;
            }
        } else if (a == "--allow-no-auth") {
            r.config.allowNoAuth = true;
        } else if (a == "--max-peers") {
            std::string v;
            if (!takeValue(a, v)) {
                return r;
            }
            try {
                const auto n = std::stoul(v);
                if (n == 0) {
                    std::fprintf(stderr, "错误: --max-peers 必须大于 0\n");
                    return r;
                }
                r.config.maxPeers = n;
            } catch (const std::exception&) {
                std::fprintf(stderr, "错误: --max-peers 不是数字: %s\n", v.c_str());
                return r;
            }
        } else if (a == "--drop-data-frames") {
            // **测试专用**。格式："3,7" → 丢掉第 3 和第 7 个转发的数据帧。
            //
            // 生产上永远不该出现这个参数，所以启动日志里会明确打一条
            // warning：一个悄悄丢帧的中继比一个明显崩溃的中继更难查。
            std::string v;
            if (!takeValue(a, v)) {
                return r;
            }
            std::string_view rest(v);
            while (!rest.empty()) {
                const auto comma = rest.find(',');
                const auto piece = rest.substr(0, comma);
                try {
                    const auto n = std::stoull(std::string(piece));
                    if (n == 0) {
                        std::fprintf(stderr, "错误: --drop-data-frames 的序号从 1 开始\n");
                        return r;
                    }
                    r.config.dropDataFrames.push_back(n);
                } catch (const std::exception&) {
                    std::fprintf(stderr, "错误: --drop-data-frames 里有非数字项: %s\n", std::string(piece).c_str());
                    return r;
                }
                if (comma == std::string_view::npos) {
                    break;
                }
                rest.remove_prefix(comma + 1);
            }
        } else {
            std::fprintf(stderr, "错误: 未知参数: %s\n", argv[i]);
            return r;
        }
    }

    // 零个参数 = 资源管理器里双击。按"本机默认"处理：监听 0.0.0.0:9527
    // （后面两项本来就是 config / 上面的默认值）并且关闭认证。
    //
    // 与下面"没给口令就拒绝启动"的分工：那条规则要挡的是**脚本或服务里
    // 忘了配口令**，而那种情形一定带着别的参数（--port、--listen……）。
    // 裸跑到零个参数只可能来自双击，人是当场在看的；启动日志也会明写
    // "认证=关闭"并额外打一条警告，不至于悄悄变成公网开放中继。
    if (argc == 1) {
        r.config.allowNoAuth = true;
        r.localDefault = true;
    }

    // 口令与 allow-no-auth 必须恰好给一个。
    //
    // 都不给时**拒绝启动**（而不是默认关闭认证）：一个忘记配口令的中继
    // 是所有人都能借道传文件的开放节点，而"忘了配"比"故意开"常见得多。
    if (r.config.password.empty() && !r.config.allowNoAuth) {
        std::fprintf(stderr, "错误: 必须提供 --password，或用 --allow-no-auth 显式关闭认证\n");
        return r;
    }
    if (!r.config.password.empty() && r.config.allowNoAuth) {
        std::fprintf(stderr, "错误: --password 与 --allow-no-auth 不能同时给出\n");
        return r;
    }

    r.ok = true;
    return r;
}

}   // namespace

int main(int argc, char** argv)
{
    const relayer::common::TimerResolutionGuard timerGuard;
    // 终端编码先修好再输出任何东西：下面所有中文报错都是 UTF-8 字节串，
    // 而 Windows 控制台默认按代码页（中文系统 GBK）解释字节，不修就是乱码。
    // init() 管 C++ 流，use_utf8_locale() 管 printf 系（本文件全用 printf，
    // 两个都不能省）。输出被重定向到文件/管道时，两者都不改变字节——
    // e2e 抓 "已启动" 契约行因此不受影响。
    relayer::console::init();
    relayer::console::use_utf8_locale();

    const auto parsed = parseArgs(argc, argv);
    if (!parsed.ok) {
        printUsage();
        return kExitUsage;
    }
    if (parsed.showHelp) {
        printUsage();
        return kExitOk;
    }

    try {
        asio::io_context ctx;

        relayer::server::Server srv(ctx, parsed.config);
        if (const auto st = srv.start(); !st.ok()) {
            std::fprintf(stderr, "启动失败: %s\n", st.message.c_str());
            std::fflush(stderr);
            pauseBeforeExit(argc);
            return kExitStartup;
        }

        std::printf("relayerd 已启动: %s:%u  id=%s  认证=%s\n", parsed.config.listenAddress.c_str(),
                    static_cast<unsigned>(srv.port()), parsed.config.serverId.c_str(),
                    parsed.config.allowNoAuth ? "关闭" : "开启");
        std::fflush(stdout);

        // 关闭认证是启动参数带来的，不是"默认就没人管"。双击的人尤其要看
        // 见这一行：他既没写过口令，也不一定知道监听的是所有网卡。
        if (parsed.localDefault) {
            std::printf("警告: 无参数启动（双击），已按本机默认关闭认证——任何能连上 %s:%u 的人都能接入。\n"
                        "      要口令请用命令行启动: relayerd --password <pw>\n"
                        "      关闭: 在本窗口按 Ctrl+C，或直接关窗口。\n",
                        parsed.config.listenAddress.c_str(), static_cast<unsigned>(srv.port()));
            std::fflush(stdout);
        }

        // 丢帧是测试注入的故障，必须自曝。一个悄悄丢帧的中继比一个直接
        // 崩溃的中继难查得多——排障的人会先怀疑网络。
        if (!parsed.config.dropDataFrames.empty()) {
            std::printf("警告: 测试模式，将丢弃指定的传输数据帧（共 %zu 个序号）\n", parsed.config.dropDataFrames.size());
            std::fflush(stdout);
        }

        // 测试要能拿到真实端口：端口为 0 时打印出来，由测试解析。
        // 这不是"调试输出"，而是与本进程的契约——见 tests/e2e。
        if (parsed.config.port == 0) {
            std::printf("LISTEN_PORT=%u\n", static_cast<unsigned>(srv.port()));
            std::fflush(stdout);
        }

        asio::signal_set signals(ctx, SIGINT, SIGTERM);
        signals.async_wait([&](const std::error_code&, int sig) {
            std::printf("\n收到信号 %d，正在关闭……\n", sig);
            std::fflush(stdout);
            srv.stop();
            ctx.stop();
        });

        ctx.run();
        return kExitOk;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "异常: %s\n", e.what());
        std::fflush(stderr);
        pauseBeforeExit(argc);
        return kExitStartup;
    }
}
