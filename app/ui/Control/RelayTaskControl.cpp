#include "RelayTaskControl.h"

#include <QCloseEvent>
#include <QComboBox>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QTableWidget>
#include <QVBoxLayout>
#include <limits>

#include "model/PathText.h"
#include "model/ProgressTracker.h"

namespace relayer::app {

namespace {

// 同时进行的最大路数。
//
// 不是越大越好：每多一路就多一条连接和一次握手，而总吞吐由网络决定。
// 3 是"能重叠 RTT"与"别让每条流都变慢"之间的折中，也是对照表里常见的
// A/B/C 三目标场景的路数。
constexpr int kConcurrency = 3;

// 状态的显示文本与颜色集中在这里：新增状态只改这一处。
struct StatusStyle {
    QString text;
    QColor color;
};

StatusStyle statusStyle(RelayTaskControl::Status status)
{
    using S = RelayTaskControl::Status;
    switch (status) {
    case S::kTransing:
        return {QStringLiteral("传输中"), QColor(0, 102, 204)};
    case S::kDone:
        return {QStringLiteral("完成"), QColor(0, 153, 68)};
    case S::kFailed:
        return {QStringLiteral("失败"), QColor(204, 0, 0)};
    case S::kSkipped:
        return {QStringLiteral("已跳过"), QColor(153, 153, 0)};
    case S::kCancelled:
        return {QStringLiteral("已取消"), QColor(136, 136, 136)};
    case S::kWait:
    default:
        return {QStringLiteral("等待"), QColor(136, 136, 136)};
    }
}

// 列布局。与 v1 的"序号/名称/大小/状态/速度/用时"相比：速度与用时
// 合并进"进度"（v2 的单文件进度由 CoreService 100ms 一次直接给），
// 新增"对端"与"相对目录"——v2 每行可指定对端与落点，这是对照表带来的
// 新能力，得看得见；另有"平均速度"（当前速度是 1 秒窗口的快照，总会
// 上下浮动，判断"这条线到底多快"要看平均值）。
enum Column {
    kColIndex = 0,
    kColName,
    kColPeer,
    kColRelDir,
    kColSize,
    kColStatus,
    kColProgress,
    kColAvgSpeed,
    kColCount,
};

}   // namespace

RelayTaskControl::RelayTaskControl(QWidget* parent) : QDialog(parent)
{
    buildLayout();
}

// ---------------------------------------------------------------------------
// 关闭语义
//
// 独立窗口带来的新问题：v1 是模态 exec()，传输期间用户根本没机会关它；
// 现在可以了，于是"关窗口"和"停传输"必须分开表达。静默隐藏是最糟的默认
// ——用户以为停了，后台还在搬字节，只有日志里能看到结论。
// ---------------------------------------------------------------------------

bool RelayTaskControl::confirmClose()
{
    if (!running_) {
        return true;
    }

    QMessageBox box(QMessageBox::Question, QStringLiteral("传输还在进行"),
                    QStringLiteral("这批文件还没传完。关闭窗口不会停止传输——它会继续在后台跑，"
                                   "结论只出现在日志里。"),
                    QMessageBox::NoButton, this);
    auto* hideBtn = box.addButton(QStringLiteral("继续传输（隐藏窗口）"), QMessageBox::AcceptRole);
    auto* stopBtn = box.addButton(QStringLiteral("停止并关闭"), QMessageBox::DestructiveRole);
    auto* cancelBtn = box.addButton(QStringLiteral("取消"), QMessageBox::RejectRole);
    box.setDefaultButton(cancelBtn);
    box.exec();

    if (box.clickedButton() == hideBtn) {
        return true;
    }
    if (box.clickedButton() == stopBtn) {
        stopBatch();
        return true;
    }
    return false;
}

void RelayTaskControl::closeEvent(QCloseEvent* event)
{
    if (confirmClose()) {
        event->accept();
    } else {
        event->ignore();
    }
}

void RelayTaskControl::reject()
{
    // ESC 走这条，绕过 closeEvent，判断得接上同一套。
    if (confirmClose()) {
        QDialog::reject();
    }
}

void RelayTaskControl::buildLayout()
{
    table_ = new QTableWidget(this);
    table_->setColumnCount(kColCount);
    table_->setHorizontalHeaderLabels({QStringLiteral("序号"), QStringLiteral("名称"), QStringLiteral("对端"),
                                       QStringLiteral("相对目录"), QStringLiteral("大小"), QStringLiteral("状态"),
                                       QStringLiteral("进度"), QStringLiteral("平均速度")});
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table_->verticalHeader()->setVisible(false);
    table_->setColumnWidth(kColIndex, 50);
    table_->setColumnWidth(kColName, 220);
    table_->setColumnWidth(kColPeer, 100);
    table_->setColumnWidth(kColRelDir, 200);
    table_->setColumnWidth(kColSize, 90);
    table_->setColumnWidth(kColStatus, 70);
    table_->setColumnWidth(kColProgress, 150);
    table_->setColumnWidth(kColAvgSpeed, 110);
    table_->horizontalHeader()->setSectionResizeMode(kColName, QHeaderView::Stretch);
    table_->horizontalHeader()->setStretchLastSection(false);

    summaryLabel_ = new QLabel(QStringLiteral("共 0 项"), this);

    // 分页导航条（v1 RelayTask 的同款）：
    //   首页 / 上一页 / 第 x/y 页 ｜ 条目 a-b / 共 n / 下一页 / 末页 / 每页 N
    btnFirst_ = new QPushButton(QStringLiteral("首页"), this);
    btnPrev_ = new QPushButton(QStringLiteral("上一页"), this);
    btnNext_ = new QPushButton(QStringLiteral("下一页"), this);
    btnLast_ = new QPushButton(QStringLiteral("末页"), this);
    pageLabel_ = new QLabel(QStringLiteral("第 1/1 页"), this);
    pageLabel_->setAlignment(Qt::AlignCenter);
    pageSizeBox_ = new QComboBox(this);
    pageSizeBox_->addItems(
        {QStringLiteral("50"), QStringLiteral("100"), QStringLiteral("200"), QStringLiteral("500"), QStringLiteral("全部")});
    pageSizeBox_->setCurrentText(QStringLiteral("100"));

    connect(btnFirst_, &QPushButton::clicked, this, [this]() { gotoPage(0); });
    connect(btnPrev_, &QPushButton::clicked, this, [this]() { gotoPage(page_ - 1); });
    connect(btnNext_, &QPushButton::clicked, this, [this]() { gotoPage(page_ + 1); });
    connect(btnLast_, &QPushButton::clicked, this, [this]() { gotoPage(pageCount() - 1); });
    connect(pageSizeBox_, &QComboBox::currentTextChanged, this, [this](const QString& text) {
        // "全部"给一个足够大的数而不是特判分支：pageCount / 取整 / 边界判断
        // 全都照常工作，少一处 if 就少一处漏判。
        pageSize_ = text == QStringLiteral("全部") ? std::numeric_limits<int>::max() : text.toInt();
        if (pageSize_ <= 0) {
            pageSize_ = 100;
        }
        page_ = 0;
        renderPage();
    });

    btnStop_ = new QPushButton(QStringLiteral("停止"), this);
    btnStop_->setEnabled(false);
    connect(btnStop_, &QPushButton::clicked, this, &RelayTaskControl::onStopClicked);

    btnRetryFailed_ = new QPushButton(QStringLiteral("重传失败项"), this);
    btnRetryFailed_->setEnabled(false);
    connect(btnRetryFailed_, &QPushButton::clicked, this, &RelayTaskControl::onRetryFailed);

    btnClear_ = new QPushButton(QStringLiteral("清空"), this);
    connect(btnClear_, &QPushButton::clicked, this, &RelayTaskControl::onClearClicked);

    auto* btnLayout = new QHBoxLayout();
    btnLayout->addWidget(summaryLabel_);
    btnLayout->addStretch();
    btnLayout->addWidget(btnFirst_);
    btnLayout->addWidget(btnPrev_);
    btnLayout->addWidget(pageLabel_);
    btnLayout->addWidget(btnNext_);
    btnLayout->addWidget(btnLast_);
    btnLayout->addSpacing(12);
    btnLayout->addWidget(new QLabel(QStringLiteral("每页"), this));
    btnLayout->addWidget(pageSizeBox_);
    btnLayout->addSpacing(12);
    btnLayout->addWidget(btnStop_);
    btnLayout->addWidget(btnRetryFailed_);
    btnLayout->addWidget(btnClear_);

    auto* layout = new QVBoxLayout(this);
    layout->addWidget(table_);
    layout->addLayout(btnLayout);
    updatePageLabel();
}

void RelayTaskControl::attachCoreService(relayer::app::CoreService* core)
{
    core_ = core;
    // 批量发送走**并发**那条信号（带 taskId），不再用单文件发送的
    // sendFinished/progressChanged：并发时"这次进度是谁的"必须能区分，
    // 否则 B 的进度会画到 C 那一行上。
    connect(core_, &CoreService::sendTaskFinished, this, &RelayTaskControl::onSendTaskFinished);
    connect(core_, &CoreService::sendTaskProgress, this, &RelayTaskControl::onSendTaskProgress);
    connect(core_, &CoreService::operationFinished, this, &RelayTaskControl::onSessionEnded);

    // 取回那一路的四个结论来源。它们**没有 taskId**——接收侧只知道"收到了一
    // 份文件"，不知道是哪一行要的，所以按名字认领（见 onPullFileReceived）。
    //
    // 这几条信号 MainWindow 也连着（它要写日志、刷面板、恢复自动接收），
    // 两边各取所需：这里只在自己有取回行在飞时才动状态。
    connect(core_, &CoreService::remotePullFinished, this, &RelayTaskControl::onPullAnswered);
    connect(core_, &CoreService::fileReceived, this, &RelayTaskControl::onPullFileReceived);
    connect(core_, &CoreService::archiveExtracted, this,
            [this](bool ok, const QString& dir, const QString&) { onPullArchiveExtracted(ok, dir); });
    connect(core_, &CoreService::progressChanged, this, &RelayTaskControl::onPullProgress);
    connect(core_, &CoreService::receiveFailed, this, &RelayTaskControl::onPullReceiveFailed);
}

void RelayTaskControl::startTasks(const RelayTaskItems& items, const ConnInfo& conn, const QString& defaultPeerId)
{
    if (running_) {
        emit logMessage(QStringLiteral("[任务] 已有任务正在进行\n"));
        return;
    }
    conn_ = conn;
    mode_ = Mode::kSend;
    pullRow_ = -1;
    pullWaitingLanding_ = false;

    // 目录行展开为文件序列：目录内容落到 relDir/name/ 之下（与 v1 的
    // 发送语义一致，展开逻辑自 MainWindow 临时执行器原样迁来）。
    rows_.clear();
    for (const auto& item : items) {
        // 对端列留空 = 发给连接面板右键选定的"当前通信对象"。在这里就地
        // 解析成具体 id（表格里显示实际目标，发送与重传不用再区分两种
        // 来源）；解析结果仍为空时才落"已跳过"。
        const QString peer = item.peerId.isEmpty() ? defaultPeerId : item.peerId;
        if (!item.isDir) {
            QString filePath = item.localDir;
            if (QFileInfo(filePath).isDir()) {
                filePath = QDir(filePath).filePath(item.name);
            }
            QFileInfo info(filePath);
            // 远端落点统一走 joinRemotePath：relDir 可能是手填的
            // `D://Download//` 或粘来的混合写法，自己拼会得到 `D:///name`。
            const QString rel = relayer::app::joinRemotePath(item.relDir, item.name);
            rows_.push_back({info.fileName(), filePath, peer, rel, static_cast<quint64>(info.size()), kWait});
            continue;
        }

        const QString rootRel = relayer::app::joinRemotePath(item.relDir, item.name);
        QDirIterator it(item.localDir, QDir::Files | QDir::NoSymLinks, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString abs = it.next();
            const QString rel = QDir(item.localDir).relativeFilePath(abs);
            QFileInfo info(abs);
            rows_.push_back({info.fileName(), abs, peer, relayer::app::joinRemotePath(rootRel, rel),
                             static_cast<quint64>(info.size()), kWait});
        }
    }

    // 当前通信对象也没设的行直接标跳过：发送前必须补上，静默丢弃会让
    // 人以为发过了。
    for (int i = 0; i < rows_.size(); ++i) {
        if (rows_[i].peerId.isEmpty()) {
            rows_[i].status = kSkipped;
        }
    }

    rebuildTable();
    updateSummary();

    if (rows_.isEmpty()) {
        emit logMessage(QStringLiteral("[任务] 没有可发送的文件（目录为空？）\n"));
        return;
    }

    // 有跳过行时给出可执行的指引：不是"对端没填"，而是"没设通信对象"。
    int skipped = 0;
    for (const auto& r : rows_) {
        skipped += (r.status == kSkipped) ? 1 : 0;
    }
    if (skipped > 0) {
        emit logMessage(QStringLiteral("[任务] %1 项被跳过：对端未填且连接面板未设「当前通信对象」"
                                       "（右键在线对端 → 设为通信对象）\n")
                            .arg(skipped));
    }

    running_ = true;
    stopping_ = false;
    active_.clear();
    trackers_.clear();
    progressText_.clear();
    avgText_.clear();
    updateButtons();
    emit logMessage(QStringLiteral("[任务] 开始：%1 个文件\n").arg(rows_.size()));
    fillWindow();
}

// ---------------------------------------------------------------------------
// 取回（下载）：与发送共用一张表，但**串行**推进
// ---------------------------------------------------------------------------

void RelayTaskControl::startDownloads(const RelayTaskItems& items, const QString& defaultPeerId)
{
    if (running_) {
        emit logMessage(QStringLiteral("[任务] 已有任务正在进行\n"));
        return;
    }

    mode_ = Mode::kPull;
    pullRow_ = -1;
    pullWaitingLanding_ = false;
    active_.clear();
    trackers_.clear();
    progressText_.clear();
    avgText_.clear();
    rows_.clear();

    for (const auto& item : items) {
        // 对端列留空 = 连接面板选定的"当前通信对象"（与发送同一条解析规则，
        // 就地解析成具体 id，表格里显示的就是实际目标）。
        const QString peer = item.peerId.isEmpty() ? defaultPeerId : item.peerId;
        Row row;
        row.name = item.name;
        row.peerId = peer;
        row.relDir = item.relDir;        // 从对端的这一层取
        row.localPath = item.localDir;   // 落到本地的这一层
        row.isDir = item.isDir;
        row.status = peer.isEmpty() ? kSkipped : kWait;
        rows_.push_back(row);
    }

    page_ = 0;
    rebuildTable();
    updateSummary();
    updateButtons();

    if (rows_.isEmpty()) {
        emit logMessage(QStringLiteral("[任务] 没有可取回的项\n"));
        return;
    }

    running_ = true;
    stopping_ = false;
    emit logMessage(QStringLiteral("[任务] 开始取回：%1 项（逐项串行，等落地再发下一项）\n").arg(rows_.size()));
    pullNext();
}

void RelayTaskControl::pullNext()
{
    if (!running_ || mode_ != Mode::kPull || pullRow_ >= 0) {
        return;   // 已经有一项在飞：等它的落地结论再推进
    }

    for (int i = 0; i < rows_.size(); ++i) {
        if (rows_[i].status != kWait) {
            continue;
        }
        if (stopping_) {
            setStatus(i, kCancelled);
            continue;
        }
        Row& row = rows_[i];
        const QString relPath = relayer::app::joinRemotePath(row.relDir, row.name);
        if (core_ == nullptr || !core_->pullFileFromPeer(row.peerId, relPath, row.isDir, row.localPath)) {
            // 发不出去（会话不可用/正忙）就标失败并继续下一项：拖过来的每一项
            // 都该有个交代，失败项还能「重传失败项」再来一次。
            setStatus(i, kFailed);
            emit logMessage(QStringLiteral("[任务] %1：当前无法发起取回（会话不可用或正忙）\n").arg(row.name));
            continue;
        }
        setStatus(i, kTransing);
        trackers_.remove(i);   // 新的一项，进度从零算
        progressText_.remove(i);
        avgText_.remove(i);
        pullRow_ = i;
        pullWaitingLanding_ = false;
        emit logMessage(
            QStringLiteral("[任务] %1/%2  %3 ← %4:%5\n").arg(i + 1).arg(rows_.size()).arg(row.name, row.peerId, row.relDir));
        return;
    }

    bool anyFailed = false;
    for (const auto& r : rows_) {
        anyFailed = anyFailed || r.status == kFailed;
    }
    // 被停掉的批次不算"全部完成"，哪怕剩下那些行是正常跑完的。
    finishBatch(!anyFailed && !stopping_);
}

void RelayTaskControl::advancePull(Status st, const QString& note)
{
    const int row = pullRow_;
    pullRow_ = -1;
    pullWaitingLanding_ = false;

    if (row >= 0 && row < rows_.size()) {
        trackers_.remove(row);
        if (st == kDone) {
            // 进度是 100ms 一次的快照、完成是一个事件：不补报 100%，界面会
            // 停在 9x% 而日志里写着"完成"。
            markProgressDone(row);
        }
        setStatus(row, st);
        if (!note.isEmpty()) {
            emit logMessage(QStringLiteral("[任务] %1：%2\n").arg(rows_[row].name, note));
        }
    }
    updateSummary();
    pullNext();
}

void RelayTaskControl::onPullAnswered(bool ok, const QString& summary)
{
    if (!running_ || mode_ != Mode::kPull || pullRow_ < 0) {
        return;   // 面板上的单次取回、或别的批次：不归这里管
    }
    if (ok) {
        // 只是"对方接受了"，文件还在路上。此时发下一项会被对端以"正忙"拒掉。
        pullWaitingLanding_ = true;
        emit logMessage(QStringLiteral("[任务] %1：对端已接受，等待接收…\n").arg(rows_[pullRow_].name));
        return;
    }
    // summary 常常已经以"对端…"开头，再套一层"对端没能给出（…）"会读成两句
    // 互相嵌套的废话。
    const QString why = summary.startsWith(QStringLiteral("对端")) ? summary : QStringLiteral("对端没能给出（%1）").arg(summary);
    advancePull(kFailed, why);
}

void RelayTaskControl::onPullFileReceived(const QString& targetPath)
{
    if (!running_ || mode_ != Mode::kPull || pullRow_ < 0) {
        return;
    }
    const Row& row = rows_.at(pullRow_);
    // 目录在远端会被打成 tar.xz：这里收到的是包，落地要等解包完成
    // （onPullArchiveExtracted），所以不算这一行完成。
    if (row.isDir) {
        return;
    }
    // 名字对不上 = 别人推来的文件（常驻接收还在跑），继续等自己那一份。
    if (QFileInfo(targetPath).fileName() != row.name) {
        return;
    }
    advancePull(kDone, QString());
}

void RelayTaskControl::onPullArchiveExtracted(bool ok, const QString& dir)
{
    if (!running_ || mode_ != Mode::kPull || pullRow_ < 0) {
        return;
    }
    const Row& row = rows_.at(pullRow_);
    if (!row.isDir || QFileInfo(dir).fileName() != row.name) {
        return;
    }
    if (ok) {
        advancePull(kDone, QString());
        return;
    }
    // 包到了但解不开：标失败而不是"完成"——这一行实际没落地，重传还能再试。
    advancePull(kFailed, QStringLiteral("包已收到但解不开（包还在接收目录）"));
}

void RelayTaskControl::onPullProgress(quint64 bytesDone, quint64 bytesTotal, double bytesPerSecond)
{
    if (!running_ || mode_ != Mode::kPull || pullRow_ < 0) {
        return;
    }
    // bytesTotal == 0 是"还没开始收"的占位期，表格里保持空白。
    if (bytesTotal == 0) {
        return;
    }
    const int row = pullRow_;
    // 取回前拿不到大小（对端才有一份），第一次进度到了才填进「大小」列：
    // 否则那一列一直显示 0 B，看起来像"这个文件是空的"。
    if (rows_[row].size != bytesTotal) {
        rows_[row].size = bytesTotal;
        const int sizeViewRow = viewRowOf(row);
        if (sizeViewRow >= 0) {
            if (auto* it = table_->item(sizeViewRow, kColSize)) {
                it->setText(humanBytes(rows_[row].size));
            }
        }
    }
    progressText_[row] = trackers_[row].update(bytesDone, bytesTotal, bytesPerSecond);
    avgText_[row] = trackers_[row].averageText();
    applyProgressText(row);
}

void RelayTaskControl::onPullReceiveFailed(const QString& message)
{
    // 只在"已经等到对方接受、正在收"的阶段认领：更早的失败还没轮到这一项，
    // 更晚的（队列跑完之后收到的）是常驻接收自己的事。
    if (!running_ || mode_ != Mode::kPull || pullRow_ < 0 || !pullWaitingLanding_) {
        return;
    }
    // 这一项没拿到就继续下一项——不推进的话队列会永远停在这一格，用户以为
    // "卡住了"。
    advancePull(kFailed, message);
}

void RelayTaskControl::stopBatch()
{
    if (!running_) {
        return;
    }

    if (mode_ == Mode::kPull) {
        stopping_ = true;
        for (int i = 0; i < rows_.size(); ++i) {
            if (rows_[i].status == kWait) {
                setStatus(i, kCancelled);
            }
        }
        updateSummary();
        if (pullRow_ < 0) {
            finishBatch(false);
            return;
        }
        // 在飞的那一项硬取消。取回没有 taskId 级的取消，只能把这一路操作整个
        // 停掉；接收会话随后由 MainWindow 按原设置重建（batchFinished）。
        if (core_ != nullptr) {
            core_->cancelCurrent();
        }
        return;
    }

    // 还没开始的行现在就标取消：它们不会被发送了。
    for (int i = 0; i < rows_.size(); ++i) {
        if (rows_[i].status == kWait) {
            setStatus(i, kCancelled);
        }
    }
    updateSummary();

    // 在跑的那几路逐个硬取消（与 CLI abort 同语义）。它们的结论仍会各自经
    // sendTaskFinished 回来，那里看到 stopping_ 就把行标"已取消"——所以
    // 全部回来之前不结束批次，否则界面上会留下几个永远"传输中"的行。
    if (active_.isEmpty()) {
        finishBatch(false);
        return;
    }
    for (int row : active_) {
        if (core_) {
            core_->cancelSendTask(row + 1);
        }
    }
}

void RelayTaskControl::fillWindow()
{
    if (!running_) {
        return;
    }

    // 补满并发窗口：从前往后找还没开始的行。
    //
    // **同一对端的行串行**：对方的接收端一次只收一个文件（TransferPeer 是按
    // sessionId 解复用的单会话），同时给它发两个，第二个的 kFileRequestSend
    // 只会被拒或被忽略。所以并发的收益只在"发往不同对端"时存在——这恰好
    // 也是对照表的典型形状（A 行发 B、C 行发 C、D 行发 D）。
    while (active_.size() < kConcurrency) {
        int next = -1;
        for (int i = 0; i < rows_.size(); ++i) {
            if (rows_[i].status != kWait) {
                continue;
            }
            bool peerBusy = false;
            for (int a : active_) {
                if (rows_[a].peerId == rows_[i].peerId) {
                    peerBusy = true;
                    break;
                }
            }
            if (!peerBusy) {
                next = i;
                break;
            }
        }
        if (next < 0) {
            break;   // 剩下的都在等同一批对端，等它们回来再补
        }

        const Row& t = rows_[next];
        setStatus(next, kTransing);
        trackers_.remove(next);   // 新的一路，进度从零算
        progressText_.remove(next);
        active_.insert(next);

        emit logMessage(
            QStringLiteral("[任务] %1/%2  %3 → %4:%5\n").arg(next + 1).arg(rows_.size()).arg(t.name, t.peerId, t.relDir));

        // taskId = 行号 + 1：0 保留给"单文件发送"（MainWindow 那条路径）。
        if (!core_->sendFileTask(next + 1, t.localPath, t.relDir, t.peerId, conn_)) {
            active_.remove(next);
            trackers_.remove(next);
            setStatus(next, kFailed);
            emit logMessage(QStringLiteral("[任务] 通道被占用，任务中止\n"));
            finishBatch(false);
            return;
        }
    }

    // 没有在跑的、也没有排队的 → 这一批结束了。
    bool hasWait = false;
    for (const auto& r : rows_) {
        if (r.status == kWait) {
            hasWait = true;
            break;
        }
    }
    if (active_.isEmpty() && !hasWait) {
        bool allOk = true;
        for (const auto& r : rows_) {
            if (r.status == kFailed) {
                allOk = false;
                break;
            }
        }
        finishBatch(allOk);
    }
}

void RelayTaskControl::onSendTaskFinished(qint64 taskId, bool ok, const QString& summary, const QString& detail)
{
    if (!running_) {
        return;
    }
    const int row = static_cast<int>(taskId) - 1;
    if (row < 0 || row >= rows_.size() || !active_.contains(row)) {
        return;   // 不是这一批的，或已经处理过（同一次任务不该有两个结论）
    }
    active_.remove(row);
    trackers_.remove(row);

    if (stopping_) {
        setStatus(row, kCancelled);
        if (active_.isEmpty()) {
            finishBatch(false);
        }
        return;
    }

    if (ok) {
        // 先补满进度再改状态：`setStatus` 只刷状态列，进度列停在最后那个
        // 快照上——那就是"传完了但显示 94%"的由来。
        markProgressDone(row);
        setStatus(row, kDone);
    } else {
        setStatus(row, kFailed);
        emit logMessage(QStringLiteral("[任务] %1 失败：%2\n").arg(rows_[row].name, detail.isEmpty() ? summary : detail));

        // 连接级失败（中继断开 / 对端失联）：只把**还在排队**的行标跳过。
        // 不像串行时代那样一刀切终止整批——其他并发路可能还连着，它们的
        // 结论会各自回来；真断了的话它们也会失败，不会漏。
        if (core_ && core_->lastFailureConnectionLost()) {
            for (int i = 0; i < rows_.size(); ++i) {
                if (rows_[i].status == kWait) {
                    setStatus(i, kSkipped);
                }
            }
        }
    }

    fillWindow();
}

void RelayTaskControl::onSessionEnded(bool ok, const QString& summary, const QString& detail)
{
    // 只有批次进行中才关心：空闲时的会话失败由 MainWindow 处理（重连/换 id）。
    if (!running_) {
        return;
    }
    Q_UNUSED(ok);

    if (mode_ == Mode::kPull) {
        // 会话没了：在飞的那一项不会再有答复，排队的也不会。当场收尾，
        // 否则界面会留一行永远"传输中"（发送那边踩过完全一样的坑）。
        //
        // 用户按了「停止」而导致的结束标"已取消"，不是"失败"——两者对用户的
        // 意思完全不同，后者会让人以为是网络或文件出了问题。
        const Status inflight = stopping_ ? kCancelled : kFailed;
        pullRow_ = -1;
        pullWaitingLanding_ = false;
        for (int i = 0; i < rows_.size(); ++i) {
            if (rows_[i].status == kWait) {
                setStatus(i, kSkipped);
            } else if (rows_[i].status == kTransing) {
                setStatus(i, inflight);
            }
        }
        emit logMessage(QStringLiteral("[任务] 会话已结束（%1%2），未完成的项标为%3\n")
                            .arg(summary, detail.isEmpty() ? QString() : QStringLiteral("：") + detail,
                                 stopping_ ? QStringLiteral("已取消") : QStringLiteral("失败")));
        finishBatch(false);
        return;
    }

    // 会话结束了：**排队的和在跑的都要当场收尾**。
    //
    // 上一版只把排队中的标"已跳过"，在跑的那几路"等它们自己的结论"。
    // 那个结论永远不会来：cli::Client 在会话级收尾里是 `sends.clear()`
    // （见 Client::finish：会话级结论只发一次，子操作不再单独回调）。
    // 于是那几行永久停在"传输中"，进度停在 0.0%——用户看到的就是一个
    // 永远不动的进度条，而日志里其实早就写了失败原因（2026-11-29 实跑）。
    //
    // 标"失败"而不是"跳过"：它们确实开始过，跳过会让人以为没发过。失败的
    // 行可以用「重传失败项」重来，残片还在，续传点会接上。
    for (int i = 0; i < rows_.size(); ++i) {
        if (rows_[i].status == kWait) {
            setStatus(i, kSkipped);
        } else if (active_.contains(i)) {
            setStatus(i, kFailed);
        }
    }

    emit logMessage(QStringLiteral("[任务] 会话已结束（%1%2），未完成的项标为失败\n")
                        .arg(summary, detail.isEmpty() ? QString() : QStringLiteral("：") + detail));
    finishBatch(false);
}

void RelayTaskControl::onSendTaskProgress(qint64 taskId, quint64 bytesDone, quint64 bytesTotal, double bytesPerSecond)
{
    if (!running_) {
        return;
    }
    const int row = static_cast<int>(taskId) - 1;
    if (row < 0 || row >= rows_.size() || !active_.contains(row)) {
        return;
    }
    // bytesTotal == 0 是"还没等到文件请求"的占位期，表格里保持空白
    // （日志侧由 MainWindow 提示"等待文件"，两边语义不同）。
    if (bytesTotal == 0) {
        return;
    }
    // 每行一个 tracker：并发时共用一份会把别的任务的速率画到这一行上。
    progressText_[row] = trackers_[row].update(bytesDone, bytesTotal, bytesPerSecond);
    avgText_[row] = trackers_[row].averageText();
    applyProgressText(row);
}

void RelayTaskControl::applyProgressText(int row)
{
    const int viewRow = viewRowOf(row);
    if (viewRow < 0) {
        return;   // 不在当前页：文本已存，切页时 fillRow 会取
    }
    if (auto* it = table_->item(viewRow, kColProgress)) {
        it->setText(progressText_.value(row));
    }
    if (auto* it = table_->item(viewRow, kColAvgSpeed)) {
        it->setText(avgText_.value(row));
    }
}

void RelayTaskControl::onRetryFailed()
{
    if (running_) {
        return;
    }
    // 不检查 sendInFlight()：单文件发送与批次可以并存（数据连接支持多路），
    // 而"批次正在跑"已经由上面的 running_ 挡住了。
    //
    // 取回批次没有 conn_（它搭的是常驻接收会话），所以那两条发送前置检查
    // 不适用；能不能发起仍然由 pullFileFromPeer 当场判断。
    if (mode_ == Mode::kSend) {
        if (core_ && core_->busy() && !core_->canPreempt()) {
            emit logMessage(QStringLiteral("[任务] 通道被占用，稍后再试\n"));
            return;
        }
        if (conn_.host.isEmpty()) {
            emit logMessage(QStringLiteral("[任务] 未连接中继，请先连接\n"));
            return;
        }
    }

    bool any = false;
    for (int i = 0; i < rows_.size(); ++i) {
        if (rows_[i].status == kFailed) {
            setStatus(i, kWait);
            any = true;
        }
    }
    if (!any) {
        emit logMessage(QStringLiteral("[任务] 没有失败项可重试\n"));
        return;
    }

    running_ = true;
    stopping_ = false;
    active_.clear();
    trackers_.clear();
    progressText_.clear();
    avgText_.clear();
    updateButtons();
    emit logMessage(QStringLiteral("[任务] 重传失败项\n"));
    if (mode_ == Mode::kPull) {
        pullRow_ = -1;
        pullWaitingLanding_ = false;
        pullNext();
        return;
    }
    fillWindow();
}

void RelayTaskControl::onStopClicked()
{
    stopBatch();
}

void RelayTaskControl::onClearClicked()
{
    if (running_) {
        return;
    }
    rows_.clear();
    progressText_.clear();
    avgText_.clear();
    page_ = 0;
    renderPage();
    updateSummary();
}

void RelayTaskControl::finishBatch(bool allOk)
{
    const int total = static_cast<int>(rows_.size());
    running_ = false;
    stopping_ = false;
    pullRow_ = -1;
    pullWaitingLanding_ = false;
    active_.clear();
    trackers_.clear();
    updateButtons();
    updateSummary();
    if (allOk) {
        emit logMessage(QStringLiteral("[任务] 全部完成（%1 个文件）\n").arg(total));
    } else {
        int failed = 0;
        for (const auto& r : rows_) {
            failed += (r.status == kFailed) ? 1 : 0;
        }
        emit logMessage(QStringLiteral("[任务] 批次结束：失败 %1 个，可点「重传失败项」重试\n").arg(failed));
    }
    emit batchFinished(allOk);
}

int RelayTaskControl::pageCount() const
{
    const int total = static_cast<int>(rows_.size());
    if (total <= 0) {
        return 1;
    }
    const qint64 size = qMax(1, pageSize_);
    return static_cast<int>((static_cast<qint64>(total) + size - 1) / size);
}

int RelayTaskControl::viewRowOf(int modelRow) const
{
    if (modelRow < 0 || modelRow >= rows_.size()) {
        return -1;
    }
    // qint64：pageSize_ 在"全部"时是 INT_MAX，page_*pageSize_ 用 int 算会溢出。
    const qint64 start = static_cast<qint64>(page_) * pageSize_;
    const qint64 offset = static_cast<qint64>(modelRow) - start;
    if (offset < 0 || offset >= pageSize_) {
        return -1;
    }
    return static_cast<int>(offset);
}

void RelayTaskControl::fillRow(int viewRow, int modelRow)
{
    const Row& r = rows_[modelRow];
    auto mkItem = [](const QString& text) {
        auto* it = new QTableWidgetItem(text);
        it->setFlags(it->flags() & ~Qt::ItemIsEditable);
        return it;
    };
    table_->setItem(viewRow, kColIndex, mkItem(QString::number(modelRow + 1)));
    table_->setItem(viewRow, kColName, mkItem(r.name));
    table_->setItem(viewRow, kColPeer, mkItem(r.peerId));
    table_->setItem(viewRow, kColRelDir, mkItem(r.relDir));
    table_->setItem(viewRow, kColSize, mkItem(humanBytes(r.size)));

    const StatusStyle style = statusStyle(r.status);
    auto* statusItem = mkItem(style.text);
    statusItem->setForeground(style.color);
    table_->setItem(viewRow, kColStatus, statusItem);

    // 进度按模型行的文本恢复：翻到别的页再翻回来不该是空白，
    // 也不该等下一次 100ms 回调才填上。
    table_->setItem(viewRow, kColProgress, mkItem(progressText_.value(modelRow)));
    table_->setItem(viewRow, kColAvgSpeed, mkItem(avgText_.value(modelRow)));
}

void RelayTaskControl::renderPage()
{
    const int pages = pageCount();
    page_ = qBound(0, page_, pages - 1);

    const qint64 start = static_cast<qint64>(page_) * pageSize_;
    const int first = start < rows_.size() ? static_cast<int>(start) : -1;
    const int last = first < 0 ? -1 : static_cast<int>(qMin<qint64>(start + pageSize_, static_cast<qint64>(rows_.size())));

    table_->setUpdatesEnabled(false);
    table_->clearContents();
    table_->setRowCount(0);

    if (first >= 0 && last > first) {
        table_->setRowCount(last - first);
        for (int m = first; m < last; ++m) {
            fillRow(m - first, m);
        }
    }
    table_->setUpdatesEnabled(true);
    updatePageLabel();
}

void RelayTaskControl::gotoPage(int page)
{
    const int target = qBound(0, page, pageCount() - 1);
    if (target == page_) {
        return;
    }
    page_ = target;
    renderPage();
}

void RelayTaskControl::updatePageLabel()
{
    const int total = static_cast<int>(rows_.size());
    const int pages = pageCount();
    page_ = qBound(0, page_, pages - 1);

    const int begin = total == 0 ? 0 : static_cast<int>(static_cast<qint64>(page_) * pageSize_) + 1;
    const int end = total == 0 ? 0 : static_cast<int>(qMin<qint64>(static_cast<qint64>(page_ + 1) * pageSize_, total));
    pageLabel_->setText(
        QStringLiteral("第 %1/%2 页 ｜ 条目 %3-%4 / 共 %5").arg(page_ + 1).arg(pages).arg(begin).arg(end).arg(total));
    btnFirst_->setEnabled(page_ > 0);
    btnPrev_->setEnabled(page_ > 0);
    btnNext_->setEnabled(page_ < pages - 1);
    btnLast_->setEnabled(page_ < pages - 1);
}

void RelayTaskControl::rebuildTable()
{
    page_ = 0;
    renderPage();
}

void RelayTaskControl::setStatus(int row, Status st)
{
    if (row < 0 || row >= rows_.size()) {
        return;
    }
    rows_[row].status = st;
    refreshRowCells(row);
    if (st == kDone || st == kFailed) {
        updateSummary();
    }
}

void RelayTaskControl::refreshRowCells(int row)
{
    if (row < 0 || row >= rows_.size()) {
        return;
    }
    const int viewRow = viewRowOf(row);
    if (viewRow < 0) {
        return;   // 不在当前页：模型已改，切到那页时 fillRow 会带上
    }
    const StatusStyle style = statusStyle(rows_[row].status);
    if (auto* it = table_->item(viewRow, kColStatus)) {
        it->setText(style.text);
        it->setForeground(style.color);
    }
}

void RelayTaskControl::markProgressDone(int row)
{
    if (row < 0 || row >= rows_.size()) {
        return;
    }
    const QString text = progressText_.value(row);
    // 保留速度段（" · 42.3 MiB/s"），只把百分比换掉：速度是这一次传输的
    // 真实结果，删掉可惜。没有速度段（从没收到过进度，比如一个小文件在
    // 第一个 100ms 里就传完了）就给"完成"两个字，比空白强。
    const QString sep = QStringLiteral(" · ");
    const qsizetype at = text.indexOf(sep);
    progressText_[row] = at > 0 ? QStringLiteral("100.0%") + text.mid(at) : QStringLiteral("100.0% · 完成");

    const int viewRow = viewRowOf(row);
    if (viewRow < 0) {
        return;   // 不在当前页：模型已改，切页时 fillRow 会带上
    }
    if (auto* it = table_->item(viewRow, kColProgress)) {
        it->setText(progressText_.value(row));
    }
}

void RelayTaskControl::updateButtons()
{
    btnStop_->setEnabled(running_);
    btnRetryFailed_->setEnabled(!running_);
    btnClear_->setEnabled(!running_);
}

void RelayTaskControl::updateSummary()
{
    int done = 0, failed = 0, pending = 0;
    for (const auto& r : rows_) {
        switch (r.status) {
        case kDone:
            ++done;
            break;
        case kFailed:
            ++failed;
            break;
        case kWait:
        case kTransing:
            ++pending;
            break;
        default:
            break;
        }
    }
    summaryLabel_->setText(
        QStringLiteral("共 %1 项 · 完成 %2 · 失败 %3 · 待处理 %4").arg(rows_.size()).arg(done).arg(failed).arg(pending));
}

}   // namespace relayer::app
