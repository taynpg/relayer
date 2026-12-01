#pragma once

#include <QDialog>
#include <QHash>
#include <QList>
#include <QSet>

#include "bridge/CoreService.h"
#include "model/ProgressTracker.h"
#include "model/TransferTask.h"

class QCloseEvent;
class QComboBox;
class QLabel;
class QPushButton;
class QTableWidget;

namespace relayer::app {

// 任务表单（E3.5）：v1 Form/RelayTask 对话框的嵌入版。
//
// 与 v1 的差异（都有明确理由）：
//   - 不做模态对话框，做成主窗口"任务"选项卡：批次往往持续几分钟到
//     更久，模态会锁死整个界面（v1 实测的痛点），用户需要同时看日志、
//     改对照表。
//   - "基本检查 + 覆盖提示"不在本控件做，在 MainWindow（发送前检查）：
//     它要发 kAskPathMeta 问对端，而本控件不碰网络。
//
// 执行模型：一次最多 kConcurrency 路并发（同一对端的行串行），由
// sendTaskFinished 逐项推进。**单个文件失败不中断整批**（v1 的正确
// 决策），连接级失败（中继断开/对端失联）才把排队项标跳过。
class RelayTaskControl : public QDialog
{
    Q_OBJECT

public:
    explicit RelayTaskControl(QWidget* parent = nullptr);

    // 注入 CoreService 并接线（与 ConnectorControl::attachCoreService
    // 同一约定：构造顺序不敏感，依赖显式可见）。
    void attachCoreService(relayer::app::CoreService* core);

    bool isRunning() const noexcept
    {
        return running_;
    }

public slots:
    // 开始一批任务。items 里目录行在此展开为文件序列（从 MainWindow
    // 的临时执行器迁来）。conn 是发送用的连接参数（MainWindow 持有）。
    //
    // defaultPeerId 是连接面板右键选定的"当前通信对象"：对端列留空的行
    // 默认发给它（不额外验证——选它本身就是用户的授权）；填了对端的行
    // 才按填的 id 发送。两者都空时该行标"已跳过"。
    void startTasks(const relayer::app::RelayTaskItems& items, const relayer::app::ConnInfo& conn,
                    const QString& defaultPeerId = QString());

    // 开始一批**取回**（从对端下载）。
    //
    // 与发送共用同一个窗口、同一张表：用户眼里的"传输界面"只该有一个。但
    // 执行模型不同——取回**必须串行**：协议层同一时刻只允许一个取回在飞
    // （对端用"下一个应答就是我的"来配对），并发发两个会被直接拒掉。所以
    // 这条路径不用 active_ 那套并发窗口，只用 pullRow_ 记当前唯一在飞的行。
    //
    // 条目语义（与发送相反的一侧）：
    //   - name     对端上的文件名
    //   - relDir   对端的目录（从这一层取）
    //   - localDir 落到本地的哪一层
    void startDownloads(const relayer::app::RelayTaskItems& items, const QString& defaultPeerId = QString());

    // 停止批次：当前项硬取消，剩余等待项标"已取消"。批次结束照常发
    // batchFinished（ok=false）。
    void stopBatch();

signals:
    void logMessage(const QString& msg);

    // 批次结束（无论成败）。MainWindow 靠它恢复自动接收——批次进行中
    // 传输通道让给任务，接收不能抢。
    void batchFinished(bool allOk);

private slots:
    // 单个文件的发送结论（CoreService::sendFinished）。批次逐行推进靠它。
    // 并发发送里某一项的结论。taskId = 行号 + 1（0 保留给单文件发送）。
    void onSendTaskFinished(qint64 taskId, bool ok, const QString& summary, const QString& detail);
    // 会话级结论（CoreService::operationFinished）：中继断开/认证失败等，
    // 当前项不会再有 sendFinished，批次就此中止。
    void onSessionEnded(bool ok, const QString& summary, const QString& detail);
    void onSendTaskProgress(qint64 taskId, quint64 bytesDone, quint64 bytesTotal, double bytesPerSecond);

    // ---- 取回（下载）的四个结论来源 ----
    //
    // 取回没有 taskId：接收侧只知道"收到了一份文件"，不知道是哪一行要的。
    // 所以按**名字**认领（与 MainWindow 原来的行级下载同一套判据）：名字不
    // 符就是别人推来的，继续等自己那一份。
    void onPullAnswered(bool ok, const QString& summary);       // 对端答复了请求
    void onPullFileReceived(const QString& targetPath);         // 文件落到本地
    void onPullArchiveExtracted(bool ok, const QString& dir);   // 目录包解开
    void onPullProgress(quint64 bytesDone, quint64 bytesTotal, double bytesPerSecond);
    void onPullReceiveFailed(const QString& message);

    void onRetryFailed();
    void onStopClicked();
    void onClearClicked();

public:
    // 行状态。公开是因为 .cpp 的匿名命名空间辅助函数（状态文本/颜色）
    // 要按它分派。
    enum Status {
        kWait,        // 等待
        kTransing,    // 传输中
        kDone,        // 完成
        kFailed,      // 失败
        kSkipped,     // 跳过（未指定对端且未选定通信对象 / 连接断开后剩余）
        kCancelled,   // 已取消
    };

    struct Row {
        QString name;        // 文件名（不含路径）
        QString localPath;   // 发送：完整本地路径；取回：落到本地的目录
        QString peerId;      // 目标对端
        QString relDir;      // 对端接收根目录之下的相对路径（含文件名）
        quint64 size = 0;
        Status status = kWait;
        // 取回专用：这一项在远端是目录（对端会打成 tar.xz 再发，落地要等解包）。
        bool isDir = false;
    };

    void buildLayout();
    // 把并发窗口补满：从 rows_ 里找还没开始的行，启动直到 active_ 达到上限。
    void fillWindow();
    // 取回模式下的推进：启动下一个待取回的行（同一时刻只有一项在飞）。
    void pullNext();
    // 给当前取回行下结论并推进。note 非空时写进日志。
    void advancePull(Status st, const QString& note);
    void finishBatch(bool allOk);

    // 分页（v1 RelayTask 的同款控件）：一次把几万个文件插进 QTableWidget
    // 会卡很久，而"每页 N 条 + 翻页"既看得清进度，也不影响传输。
    //
    // 模型（rows_）与视图彻底解耦：行号是**模型下标**，表格显示的是
    // [page_*pageSize_, ...) 这一段。所有按行更新都必须先过 viewRowOf，
    // 行不在当前页时只更新模型（切页时 fillRow 会带上最新状态）。
    void renderPage();
    void gotoPage(int page);
    void updatePageLabel();
    [[nodiscard]] int pageCount() const;
    [[nodiscard]] int viewRowOf(int modelRow) const;

    // 把第 modelRow 行画到 viewRow。rebuildTable 与 renderPage 共用。
    void fillRow(int viewRow, int modelRow);

    void rebuildTable();
    void setStatus(int row, Status st);
    void refreshRowCells(int row);

    // 把某行的"进度 / 平均速度"文本刷到表格。行不在当前页时只更新模型侧
    // 文本（切页时 fillRow 会带上最新值）。发送与取回共用这一处渲染。
    void applyProgressText(int row);

    // 把这一行的进度定成 100%（保留已有的速度段）。成功结论回来时调用：
    // 进度是"每 100ms 一次的快照"，完成是"收尾握手这个事件"，两者之间最后
    // 一个快照必然不满 100%——不补这一下，界面就会停在 9x% 而日志里写着
    // "发送完成"（用户 2026-11-29 报的就是这个）。
    void markProgressDone(int row);
    void updateButtons();
    void updateSummary();

    QTableWidget* table_ = nullptr;
    QPushButton* btnStop_ = nullptr;
    QPushButton* btnRetryFailed_ = nullptr;
    QPushButton* btnClear_ = nullptr;
    QLabel* summaryLabel_ = nullptr;

    QPushButton* btnFirst_ = nullptr;
    QPushButton* btnPrev_ = nullptr;
    QPushButton* btnNext_ = nullptr;
    QPushButton* btnLast_ = nullptr;
    QLabel* pageLabel_ = nullptr;
    QComboBox* pageSizeBox_ = nullptr;

    int pageSize_ = 100;
    int page_ = 0;

    // 每行的进度文本（"35.2% · 1.2MiB/s"）。存文本而不只是 tracker：
    // 翻到别的页再翻回来时，进度列要能立刻显示当前值，而不是等下一次
    // 100ms 回调才填上。
    QHash<int, QString> progressText_;

    // 每行的平均速度文本（"11.9MiB/s"）。同样按行存：它和进度不是同一条
    // 时间基线（当前速度是 1 秒窗口，平均速度自第一笔进度起算），而且在
    // tracker 被摘掉之后（传完/失败）还要能显示。
    QHash<int, QString> avgText_;

    relayer::app::CoreService* core_ = nullptr;
    relayer::app::ConnInfo conn_;

    QList<Row> rows_;

    // 同时进行的行（0 基行号）。阶段 F 的多任务并行：对照表里发往 B/C/D
    // 的行同时在跑，而不是排成一队。
    //
    // 上限 kConcurrency 是有意的：每多一路就多一条连接、多一份握手，
    // 而总吞吐由网络决定，开太多只会让每条流都变慢、进度条一起爬。
    QSet<int> active_;

    // 每行独立的进度跟踪。**不能共用一个**——并发时 B 的速度会画到 C 的
    // 那一行上，用户看到的是"两个任务速度一样"的假象。
    QHash<int, relayer::app::ProgressTracker> trackers_;

    bool running_ = false;
    bool stopping_ = false;

    // 这一批是发还是取。两者共用 rows_ / 表格 / 按钮，但推进方式不同
    // （发送并发、取回串行），结论也来自不同信号。
    enum class Mode {
        kSend,
        kPull,
    };
    Mode mode_ = Mode::kSend;

    // 取回：当前唯一在飞的行（-1 = 没有）。只能是 -1 或 0..rows_.size()-1。
    int pullRow_ = -1;

    // 取回：对端答复"已接受"之后的等待落地阶段。此时文件还在路上，不能
    // 发下一项（对端会以"正忙"拒掉）。
    bool pullWaitingLanding_ = false;

protected:
    // 这个控件是**独立窗口**（v1 的 Form/RelayTask 形态），用户会点右上角
    // 的 X。批次进行中关闭窗口不等于停止传输，两者必须分清——否则用户以为
    // 停了，实际还在后台搬字节。
    void closeEvent(QCloseEvent* event) override;
    // ESC 走 reject()，绕过 closeEvent，得单独接上同一套判断。
    void reject() override;

    // 关窗口前的确认：批次进行中时给"隐藏 / 停止并关闭 / 取消"三选一。
    // 返回 true 表示可以关（调用方继续 accept/hide）。
    [[nodiscard]] bool confirmClose();
};

}   // namespace relayer::app
