#include "ProgressTracker.h"

namespace relayer::app {

namespace {
// 平均速度的分母太小时不可信：几百毫秒内通常只过了一两个块，读盘抖动
// 足以让均值虚高一个数量级；显示 "-" 比显示假速度好。
constexpr std::chrono::milliseconds kMinSpanForAverage{500};
}   // namespace

void ProgressTracker::reset()
{
    seen_ = false;
    firstAt_ = {};
    firstBytes_ = 0;
    average_ = 0.0;
}

QString ProgressTracker::update(std::uint64_t bytesDone, std::uint64_t bytesTotal, double bytesPerSecond)
{
    // 总量为 0：空文件（一瞬就完）或"还没等到文件请求"的占位期。
    // 百分比会除零、速度没有意义，给固定占位。
    if (bytesTotal == 0) {
        return QStringLiteral("--");
    }

    // 平均值的时间基线取"第一次看到进度"那一刻，不取 reset()：reset 发生在
    // 下发发送请求之前，中间还夹着等对端应答、扫残片续传点这些与本机吞吐
    // 无关的等待，算进平均值只会显得比实际慢。基线同时把续传起点扣掉
    // （firstBytes 非 0），否则续传的文件一开始就"快得离谱"。
    const auto now = std::chrono::steady_clock::now();
    if (!seen_ || bytesDone < firstBytes_) {
        seen_ = true;
        firstAt_ = now;
        firstBytes_ = bytesDone;
        average_ = 0.0;
    } else if (now - firstAt_ >= kMinSpanForAverage) {
        const double span = std::chrono::duration<double>(now - firstAt_).count();
        average_ = static_cast<double>(bytesDone - firstBytes_) / span;
    }

    const double pct = 100.0 * static_cast<double>(bytesDone) / static_cast<double>(bytesTotal);

    // 当前速度直接用底层给的窗口速率（cli::Client 已按最近 1 秒算过）。
    // 0 只出现在"样本还不够一窗"或"这一秒没动"——两种都不该编一个数字出来。
    const QString speed = bytesPerSecond > 0.0 ? humanBytes(static_cast<std::uint64_t>(bytesPerSecond)) + QStringLiteral("/s")
                                               : QStringLiteral("-");

    return QStringLiteral("%1%2 · %3").arg(pct, 0, 'f', 1).arg(QLatin1String("%")).arg(speed);
}

QString ProgressTracker::averageText() const
{
    if (!seen_ || average_ <= 0.0) {
        return QStringLiteral("-");
    }
    return humanBytes(static_cast<std::uint64_t>(average_)) + QStringLiteral("/s");
}

QString humanBytes(std::uint64_t n)
{
    const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double v = static_cast<double>(n);
    int i = 0;
    while (v >= 1024.0 && i < 4) {
        v /= 1024.0;
        ++i;
    }
    return QString::number(v, 'f', 1) + QLatin1String(units[i]);
}

}   // namespace relayer::app
