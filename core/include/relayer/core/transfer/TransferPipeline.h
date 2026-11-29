#pragma once

#include <functional>
#include <memory>
#include <mutex>

// 传输引擎两侧共用的流水线原语。
//
// 单独一个头而不是让接收侧去 include 发送侧：TransferSender 与
// TransferReceiver 是对等的两个引擎，任何一个都不该成为另一个的依赖。
// 早先 PostFn 定义在 TransferSender.h 里，接收侧要它就得把发送侧的整个
// 头（含 SendWindow、WorkerPool）拖进来——依赖关系与直觉相反，将来想
// 单独复用接收侧时立刻绊住。

namespace relayer::core::transfer {

// 读盘/写盘完成后的投递函数。
//
// 签名是 `void(std::function<void()>)`：接一个回调，负责把它送到正确的
// 执行上下文（通常是某个 strand）上。调用方一般这样给：
//
//   [&conn](std::function<void()> fn) { asio::post(conn.strand(), std::move(fn)); }
//
// 之所以做成回调参数而不是让引擎持有 executor：
//
//   - 引擎不必依赖 asio，单测不需要起 io_context；
//   - "回到哪个 strand"只有调用方知道，引擎猜不出来；
//   - 忘绑 executor 的后果（回调并发跑，所有"不必加锁"的假设失效）只在
//     多线程跑 io_context 时才暴露，把绑定变成显式参数能让人看见它。
using PostFn = std::function<void(std::function<void()>)>;

// 「投递出去的回调活得比对象久」这件事的闸门。
//
// 流水线的形态决定了这个窗口必然存在：读盘任务在**线程池**上跑，跑完把
// 完成回调 post 回 io 线程，然后任务自己就结束了。而析构只能等"在跑的任务"
// （那是对的，等任务本身），等不到"已经投出去、还没执行的回调"——它们躺在
// io 队列里，不属于任何线程。于是析构返回、成员销毁之后，io 线程才把闭包
// 捞出来执行，闭包里捕获的 this 已经是野指针。
//
// 实测症状（2026-11-29）：core_test 在 Debug 下约五次一次 SIGSEGV，
// 崩在 `TransferSender::onChunkReady` 的 `reading_.erase`，迭代器来自一个
// 被复用的堆块（begin/end 分属两次分配）。Release 撞得少，说明它只是
// "等内存被复用"，不是不会发生。
//
// 用法（两侧一致）：
//
//   1. 引擎持有一个 `std::shared_ptr<LifetimeGate>`；
//   2. 投递时把这个 shared_ptr **按值**捕进闭包——闭包因此不再依赖对象的
//      生命周期，晚到也只是看到闸门已关；
//   3. 回调体用 `LifetimeGuard` 包住：拿到锁且 open 才允许碰 this；
//   4. 析构的**第一步**在同一把锁里把 open 置 false。
//
// 第 3、4 步合起来才有保证：正在跑的回调持着锁，析构进不来（会等它跑完）；
// 已经关掉之后进来的回调看到 false，直接返回，一次也不碰 this。
struct LifetimeGate {
    std::mutex mu;
    bool open = true;
};

// 作用域内代表"对象还活着"。**必须用它的作用域把工作包住**：
//
//   if (LifetimeGuard g(gate); g.open()) {
//       onChunkReady(std::move(chunk));   // 这里 this 一定是活的
//   }
//
// 只在 if 里判一下 open、出了 if 再调用是不算的——那时锁已经放了。
class LifetimeGuard
{
public:
    explicit LifetimeGuard(std::shared_ptr<LifetimeGate> gate) : gate_(std::move(gate)), lock_(gate_->mu)
    {
    }

    LifetimeGuard(const LifetimeGuard&) = delete;
    LifetimeGuard& operator=(const LifetimeGuard&) = delete;
    LifetimeGuard(LifetimeGuard&&) = delete;
    LifetimeGuard& operator=(LifetimeGuard&&) = delete;

    [[nodiscard]] bool open() const noexcept
    {
        return gate_->open;
    }

private:
    // 声明顺序要紧：lock_ 的构造要读 gate_->mu。反过来是未定义行为。
    std::shared_ptr<LifetimeGate> gate_;
    std::unique_lock<std::mutex> lock_;
};

}   // namespace relayer::core::transfer
