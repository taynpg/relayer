#include "transferdialog.h"

#include <QComboBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QProgressBar>
#include <QPushButton>
#include <QTableWidget>
#include <QVBoxLayout>

#include <algorithm>
#include <climits>

namespace relayer::gui {

namespace {
QString formatSize(quint64 bytes)
{
    if (bytes < 1024)
        return QStringLiteral("%1 B").arg(bytes);
    if (bytes < 1024ULL * 1024)
        return QStringLiteral("%1 KB").arg(bytes / 1024.0, 0, 'f', 1);
    if (bytes < 1024ULL * 1024 * 1024)
        return QStringLiteral("%1 MB").arg(bytes / (1024.0 * 1024), 0, 'f', 1);
    return QStringLiteral("%1 GB").arg(bytes / (1024.0 * 1024 * 1024), 0, 'f', 2);
}

QString formatSpeed(double bytesPerSecond)
{
    if (bytesPerSecond <= 0)
        return QStringLiteral("—");
    if (bytesPerSecond < 1024.0)
        return QStringLiteral("%1 B/s").arg(bytesPerSecond, 0, 'f', 0);
    if (bytesPerSecond < 1024.0 * 1024)
        return QStringLiteral("%1 KB/s").arg(bytesPerSecond / 1024.0, 0, 'f', 1);
    return QStringLiteral("%1 MB/s").arg(bytesPerSecond / (1024.0 * 1024), 0, 'f', 2);
}
} // namespace

TransferDialog::TransferDialog(const QUuid& id, const QString& peer, bool incoming,
                               QWidget* parent)
    : QDialog(parent)
    , m_id(id)
    , m_incoming(incoming)
{
    setWindowTitle(QStringLiteral("传输任务 - %1").arg(peer));
    resize(760, 380);
    setModal(false);

    auto* layout = new QVBoxLayout(this);
    layout->addWidget(new QLabel(QStringLiteral("通信对象：%1").arg(peer), this));

    m_fileLabel = new QLabel(QStringLiteral("准备中…"), this);
    m_detailLabel = new QLabel(m_incoming ? QStringLiteral("自动接收中")
                                          : QStringLiteral("正在传输"), this);
    m_bar = new QProgressBar(this);
    m_bar->setRange(0, 100);
    m_bar->setValue(0);
    layout->addWidget(m_fileLabel);
    layout->addWidget(m_bar);
    layout->addWidget(m_detailLabel);

    // Per-file detail: name / status / size / average speed / instantaneous
    // speed. Only the name stretches; the rest are fixed so status and size
    // remain readable instead of being elided to "...".
    m_files = new QTableWidget(0, 5, this);
    m_files->setHorizontalHeaderLabels({ QStringLiteral("文件"), QStringLiteral("状态"),
                                         QStringLiteral("大小"), QStringLiteral("平均速度"),
                                         QStringLiteral("瞬时速度") });
    m_files->verticalHeader()->setVisible(false);
    m_files->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_files->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_files->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    for (int col = 1; col < 5; ++col)
        m_files->horizontalHeader()->setSectionResizeMode(col, QHeaderView::Fixed);
    m_files->setColumnWidth(1, 96);   // 状态：传输中 100%
    m_files->setColumnWidth(2, 84);   // 大小：24.7 MB
    m_files->setColumnWidth(3, 104);  // 平均速度：12.34 MB/s
    m_files->setColumnWidth(4, 104);  // 瞬时速度
    layout->addWidget(m_files, 1);

    auto* controls = new QHBoxLayout();
    m_policy = new QComboBox(this);
    m_policy->addItem(QStringLiteral("覆盖同名"), static_cast<int>(core::ConflictPolicy::Overwrite));
    m_policy->addItem(QStringLiteral("跳过同名"), static_cast<int>(core::ConflictPolicy::Skip));
    m_policy->addItem(QStringLiteral("自动重命名"), static_cast<int>(core::ConflictPolicy::Rename));
    m_policy->addItem(QStringLiteral("询问"), static_cast<int>(core::ConflictPolicy::Ask));
    controls->addWidget(new QLabel(QStringLiteral("同名策略"), this));
    controls->addWidget(m_policy);

    // Incoming transfers are auto-accepted (unattended peer); no accept/reject.

    m_cancel = new QPushButton(QStringLiteral("取消"), this);
    m_close = new QPushButton(QStringLiteral("关闭"), this);
    m_close->setEnabled(false);
    connect(m_cancel, &QPushButton::clicked, this, &TransferDialog::onCancel);
    connect(m_close, &QPushButton::clicked, this, &QDialog::close);
    controls->addStretch(1);
    controls->addWidget(m_cancel);
    controls->addWidget(m_close);
    layout->addLayout(controls);
}

void TransferDialog::setSummary(const core::TransferOffer& offer)
{
    quint64 total = 0;
    int files = 0;
    m_files->setRowCount(0);
    m_fileSpeeds.clear();
    for (const core::TransferEntry& entry : offer.entries) {
        if (entry.isDir)
            continue;
        total += entry.size;
        ++files;
        const int row = m_files->rowCount();
        m_files->insertRow(row);
        m_files->setItem(row, 0, new QTableWidgetItem(entry.relativePath));
        auto* stateItem = new QTableWidgetItem(QStringLiteral("等待"));
        stateItem->setData(Qt::UserRole,
                           static_cast<int>(core::TransferFileStatus::Pending));
        m_files->setItem(row, 1, stateItem);
        m_files->setItem(row, 2, new QTableWidgetItem(formatSize(entry.size)));
        m_files->setItem(row, 3, new QTableWidgetItem(QStringLiteral("—")));
        m_files->setItem(row, 4, new QTableWidgetItem(QStringLiteral("—")));
    }
    m_fileLabel->setText(QStringLiteral("%1 个文件，共 %2；目标：%3")
                             .arg(files).arg(formatSize(total), offer.targetDir));
    if (!m_incoming)
        m_detailLabel->setText(QStringLiteral("正在传输"));
}

void TransferDialog::setAccepted(bool accepted, const QString& reason)
{
    m_detailLabel->setText(accepted ? QStringLiteral("已接受，开始传输")
                                    : QStringLiteral("已拒绝：") + reason);
    if (m_accept)
        m_accept->setEnabled(false);
    if (m_reject)
        m_reject->setEnabled(false);
}

void TransferDialog::updateProgress(const QString& file, quint64 done, quint64 total,
                                    double speed)
{
    if (!file.isEmpty())
        m_fileLabel->setText(QStringLiteral("正在传输：%1").arg(file));
    const quint64 maximum = std::max<quint64>(1, total);
    m_bar->setRange(0, static_cast<int>(std::min<quint64>(maximum, INT_MAX)));
    m_bar->setValue(static_cast<int>(std::min<quint64>(done, maximum)));
    m_detailLabel->setText(QStringLiteral("%1 / %2 · %3 MB/s")
                               .arg(formatSize(done), formatSize(total))
                               .arg(speed / (1024.0 * 1024), 0, 'f', 2));
}

void TransferDialog::setFileRow(const QString& relativePath, int status,
                                quint64 fileDone, quint64 fileTotal)
{
    for (int row = 0; row < m_files->rowCount(); ++row) {
        QTableWidgetItem* name = m_files->item(row, 0);
        if (!name || name->text() != relativePath)
            continue;

        QTableWidgetItem* stateItem = m_files->item(row, 1);
        if (!stateItem)
            return;
        // Terminal states (done/skipped/failed) are final; ignore repeats.
        const int previous = stateItem->data(Qt::UserRole).toInt();
        auto isTerminal = [](int s) {
            return s == static_cast<int>(core::TransferFileStatus::Done)
                || s == static_cast<int>(core::TransferFileStatus::Skipped)
                || s == static_cast<int>(core::TransferFileStatus::Failed);
        };
        if (isTerminal(previous))
            return;

        QString text;
        QString average = QStringLiteral("—");
        QString instant = QStringLiteral("—");
        const auto fileStatus = static_cast<core::TransferFileStatus>(status);
        FileSpeed& speed = m_fileSpeeds[relativePath];

        switch (fileStatus) {
        case core::TransferFileStatus::Pending:
            text = QStringLiteral("等待");
            break;
        case core::TransferFileStatus::Transferring: {
            const int percent = fileTotal
                    ? static_cast<int>(fileDone * 100 / fileTotal) : 0;
            text = QStringLiteral("传输中 %1%").arg(percent);
            if (!speed.timer.isValid()) {
                // First byte report: start this file's own stopwatch.
                speed.timer.restart();
                speed.lastDone = fileDone;
                speed.lastElapsed = 0;
            } else {
                const qint64 elapsed = speed.timer.elapsed(); // ms
                const double seconds = std::max<qint64>(1, elapsed) / 1000.0;
                average = formatSpeed(fileDone / seconds);
                const qint64 deltaMs = elapsed - speed.lastElapsed;
                if (deltaMs > 0 && fileDone >= speed.lastDone)
                    instant = formatSpeed((fileDone - speed.lastDone)
                                          / (deltaMs / 1000.0));
                speed.lastDone = fileDone;
                speed.lastElapsed = elapsed;
            }
            break;
        }
        case core::TransferFileStatus::Done:
            text = QStringLiteral("完成");
            if (speed.timer.isValid()) {
                const double seconds = std::max<qint64>(1, speed.timer.elapsed()) / 1000.0;
                average = formatSpeed(fileDone / seconds);
            }
            break;
        case core::TransferFileStatus::Skipped:
            text = QStringLiteral("跳过");
            break;
        case core::TransferFileStatus::Failed:
            text = QStringLiteral("失败");
            break;
        }
        stateItem->setText(text);
        stateItem->setData(Qt::UserRole, status);
        if (QTableWidgetItem* avgItem = m_files->item(row, 3))
            avgItem->setText(average);
        if (QTableWidgetItem* instItem = m_files->item(row, 4))
            instItem->setText(instant);
        return;
    }
}

void TransferDialog::updateFileState(const QString& relativePath, int status,
                                     quint64 fileDone, quint64 fileTotal)
{
    setFileRow(relativePath, status, fileDone, fileTotal);
}

void TransferDialog::finish(bool ok, const QString& error)
{
    // On failure, leave completed/skipped rows intact but flag the rest.
    if (!ok) {
        for (int row = 0; row < m_files->rowCount(); ++row) {
            QTableWidgetItem* stateItem = m_files->item(row, 1);
            if (!stateItem)
                continue;
            const int current = stateItem->data(Qt::UserRole).toInt();
            if (current != static_cast<int>(core::TransferFileStatus::Done)
                && current != static_cast<int>(core::TransferFileStatus::Skipped)) {
                stateItem->setText(QStringLiteral("失败"));
                stateItem->setData(Qt::UserRole,
                                   static_cast<int>(core::TransferFileStatus::Failed));
            }
        }
    }
    m_detailLabel->setText(ok ? QStringLiteral("传输完成") : QStringLiteral("传输失败：") + error);
    m_cancel->setEnabled(false);
    if (m_accept)
        m_accept->setEnabled(false);
    if (m_reject)
        m_reject->setEnabled(false);
    m_close->setEnabled(true);
    setWindowTitle(QStringLiteral("传输%1").arg(ok ? QStringLiteral("完成") : QStringLiteral("失败")));
}

void TransferDialog::onAccept()
{
    emit offerResponded(m_id, true, selectedPolicy());
    if (m_accept)
        m_accept->setEnabled(false);
    if (m_reject)
        m_reject->setEnabled(false);
}

void TransferDialog::onReject()
{
    emit offerResponded(m_id, false, selectedPolicy());
    if (m_accept)
        m_accept->setEnabled(false);
    if (m_reject)
        m_reject->setEnabled(false);
}

void TransferDialog::onCancel()
{
    emit cancelled(m_id);
    m_cancel->setEnabled(false);
}

core::ConflictPolicy TransferDialog::selectedPolicy() const
{
    return static_cast<core::ConflictPolicy>(m_policy->currentData().toInt());
}

} // namespace relayer::gui
