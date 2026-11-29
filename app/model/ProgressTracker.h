#pragma once

#include <QString>
#include <chrono>
#include <cstdint>

namespace relayer::app {

// 字节数的人读格式（B/KiB/MiB/GiB/TiB）。原先在 MainWindow 与
// RelayTaskControl 各有一份相同实现，收拢到这里。
[[nodiscard]] QString humanBytes(std::uint64_t n);

// 单文件进度/速度跟踪。
//
// v1 的进度计算散落在 RelayTask.cpp 的循环里，空文件除零靠事后补丁。
// v2 把除零与时间边界收进本类闭环：
//   - bytesTotal == 0（空文件、或常驻接收还没等到请求）：百分比与速度
//     都没有信息量，给占位 "--"，调用方不特判；
//   - 当前速度用的是 cli::Client 算好的"最近 1 秒窗口"速率，<= 0 表示
//     样本还不够一窗（或这一秒确实没动），给占位 "-" 而不是编一个数字；
//   - 平均速度由本类自己算：自**第一次见到进度**起的累计字节数除以经过
//     时间。基线不取 reset()（那之前还在等对端应答/扫残片），也不取 0
//     （续传的起点不是 0，不扣掉会让平均值一开始就虚高）。
//
// 职责划分：**Client 负责"此刻多快"，本类负责"平均多快"与怎么显示**。
// 两边都要时间基线，但基线含义不同（一秒钟的窗口 vs 整段传输），合到
// 一处反而要传一堆额外参数。
//
// 调用约定：每个传输项开始时 reset()，此后每次进度回调喂 update()，
// 返回值直接渲染进"进度"列，averageText() 渲染进"平均速度"列。
class ProgressTracker
{
public:
    void reset();

    // 返回该展示的进度文本，如 "35.2% · 1.2MiB/s"。
    [[nodiscard]] QString update(std::uint64_t bytesDone, std::uint64_t bytesTotal, double bytesPerSecond);

    // 平均速度文本，如 "11.9MiB/s"；还没到可信时长（见 kMinSpanForAverage）
    // 或一笔都没走时是 "-"。
    //
    // 传输完成时调用方不必再动它：cli::Client 在收尾会补报一条 100% 的进度
    // （见 onJobFinished，进度是快照、完成是事件），那一条已经把最后一个
    // 字节算进了平均值。
    [[nodiscard]] QString averageText() const;

private:
    // 平均值的基线。
    bool seen_ = false;
    std::chrono::steady_clock::time_point firstAt_{};
    std::uint64_t firstBytes_ = 0;
    double average_ = 0.0;   // 字节/秒，最近一次算出的值
};

}   // namespace relayer::app
