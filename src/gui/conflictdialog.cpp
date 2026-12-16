#include "conflictdialog.h"

#include "quick_check.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QBrush>
#include <QColor>
#include <QComboBox>
#include <QHeaderView>
#include <QIcon>
#include <QLabel>
#include <QPushButton>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QVariant>
#include <QVBoxLayout>

namespace relayer::gui {

namespace {

QString humanSize(quint64 bytes)
{
    constexpr quint64 kKiB = 1024;
    constexpr quint64 kMiB = kKiB * 1024;
    constexpr quint64 kGiB = kMiB * 1024;
    if (bytes >= kGiB)
        return QStringLiteral("%1 GiB").arg(double(bytes) / kGiB, 0, 'f', 2);
    if (bytes >= kMiB)
        return QStringLiteral("%1 MiB").arg(double(bytes) / kMiB, 0, 'f', 2);
    if (bytes >= kKiB)
        return QStringLiteral("%1 KiB").arg(double(bytes) / kKiB, 0, 'f', 1);
    return QStringLiteral("%1 B").arg(bytes);
}

} // namespace

ConflictDialog::ConflictDialog(const QList<client::ConflictItem>& conflicts,
                               QWidget* parent)
    : QDialog(parent)
{
    setWindowTitle(QStringLiteral("目标已存在"));
    // Reuse the application icon set in main.cpp so this dialog shows the
    // same icon as the main window / taskbar; fall back to the resource icon
    // if no application icon was set (e.g. the dialog used standalone).
    const QIcon appIcon = QApplication::windowIcon();
    setWindowIcon(appIcon.isNull() ? QIcon(QStringLiteral(":/Resource/Gui.ico"))
                                   : appIcon);
    setModal(true);
    resize(720, 420);

    auto* layout = new QVBoxLayout(this);
    m_summary = new QLabel(this);
    m_summary->setWordWrap(true);
    m_summary->setText(QStringLiteral("以下 %1 个文件在目标位置已存在，请选择处理方式。覆盖后原文件不可恢复。")
                           .arg(conflicts.size()));
    layout->addWidget(m_summary);

    m_table = new QTableWidget(conflicts.size(), 5, this);
    m_table->setHorizontalHeaderLabels({ QStringLiteral("文件"), QStringLiteral("传入"),
                                         QStringLiteral("本地"), QStringLiteral("粗判结果"),
                                         QStringLiteral("处理") });
    m_table->verticalHeader()->setVisible(false);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_table->horizontalHeader()->resizeSection(1, 100);
    m_table->horizontalHeader()->resizeSection(2, 100);
    m_table->horizontalHeader()->resizeSection(3, 90);
    m_table->horizontalHeader()->resizeSection(4, 100);

    for (int row = 0; row < conflicts.size(); ++row) {
        const client::ConflictItem& item = conflicts.at(row);
        m_table->setItem(row, 0, new QTableWidgetItem(item.relativePath));
        m_table->setItem(row, 1, new QTableWidgetItem(humanSize(item.incomingSize)));
        m_table->setItem(row, 2, new QTableWidgetItem(humanSize(item.localSize)));

        auto* choice = new QComboBox(m_table);
        choice->addItem(QStringLiteral("跳过"),
                        QVariant::fromValue(int(client::ConflictDecision::Skip)));
        choice->addItem(QStringLiteral("覆盖"),
                        QVariant::fromValue(int(client::ConflictDecision::Overwrite)));
        // Default to skip: Enter never overwrites an existing file. The
        // rough-check result is a hint, never permission to overwrite.
        choice->setCurrentIndex(0);
        m_table->setCellWidget(row, decisionColumn(), choice);

        // Rough check is a hint, never permission to overwrite silently: a
        // match still hides unsampled bytes, and a mismatch may be a false
        // alarm. Keep it non-authoritative in both the cell colour and tooltip.
        const bool same = item.sameRough();
        const QString check = same ? QStringLiteral("一致") : QStringLiteral("不一致");
        auto* rough = new QTableWidgetItem(check);
        rough->setForeground(QBrush(same ? QColor(0x2e, 0x7d, 0x32)
                                         : QColor(0xc6, 0x28, 0x28)));
        const QString modeText =
                item.fingerprintMode == core::FingerprintMode::FullHash
                ? QStringLiteral("全文件 SHA256 精检")
                : QStringLiteral("%1 点分布采样（每点 %2 KiB）")
                          .arg(core::kQuickSampleCount)
                          .arg(core::kQuickSampleBlockSize / 1024);
        rough->setToolTip(QStringLiteral("大小 + %1：传入 %2 / 本地 %3")
                              .arg(modeText, item.incomingFingerprint,
                                   item.localFingerprint));
        m_table->setItem(row, 3, rough);
        m_table->item(row, 0)->setToolTip(
                QStringLiteral("粗校验%1：传入 %2 / 本地 %3")
                    .arg(check, item.incomingFingerprint, item.localFingerprint));
    }
    layout->addWidget(m_table);

    auto* buttons = new QHBoxLayout();
    auto* overwriteAll = new QPushButton(QStringLiteral("全部覆盖"), this);
    auto* skipAll = new QPushButton(QStringLiteral("全部跳过"), this);
    buttons->addWidget(overwriteAll);
    buttons->addWidget(skipAll);
    buttons->addStretch(1);

    auto* accept = new QPushButton(QStringLiteral("确定"), this);
    auto* cancel = new QPushButton(QStringLiteral("取消"), this);
    buttons->addWidget(accept);
    buttons->addWidget(cancel);
    layout->addLayout(buttons);

    connect(overwriteAll, &QPushButton::clicked, this, &ConflictDialog::overwriteAll);
    connect(skipAll, &QPushButton::clicked, this, &ConflictDialog::skipAll);
    connect(accept, &QPushButton::clicked, this, &QDialog::accept);
    connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
}

int ConflictDialog::decisionColumn() const
{
    return 4;
}

void ConflictDialog::overwriteAll()
{
    for (int row = 0; row < m_table->rowCount(); ++row) {
        if (auto* choice = qobject_cast<QComboBox*>(m_table->cellWidget(row, decisionColumn())))
            choice->setCurrentIndex(choice->findData(
                    QVariant::fromValue(int(client::ConflictDecision::Overwrite))));
    }
}

void ConflictDialog::skipAll()
{
    for (int row = 0; row < m_table->rowCount(); ++row) {
        if (auto* choice = qobject_cast<QComboBox*>(m_table->cellWidget(row, decisionColumn())))
            choice->setCurrentIndex(choice->findData(
                    QVariant::fromValue(int(client::ConflictDecision::Skip))));
    }
}

QList<client::ConflictDecision> ConflictDialog::decisions() const
{
    QList<client::ConflictDecision> result;
    result.reserve(m_table->rowCount());
    for (int row = 0; row < m_table->rowCount(); ++row) {
        result.append(client::ConflictDecision::Skip);
        if (auto* choice = qobject_cast<QComboBox*>(m_table->cellWidget(row, decisionColumn())))
            result[result.size() - 1] = static_cast<client::ConflictDecision>(
                    choice->currentData().toInt());
    }
    return result;
}

} // namespace relayer::gui
