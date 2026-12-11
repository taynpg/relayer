#include "taskwidget.h"

#include <QAbstractItemView>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QVBoxLayout>

namespace relayer::gui {

TaskWidget::TaskWidget(client::TaskService* service, QWidget* parent)
    : QWidget(parent), m_service(service)
{
    auto* root = new QVBoxLayout(this);
    root->addWidget(new QLabel(QStringLiteral(
        "任务在对方机器上异步执行，结果回来后在此显示；双击一行查看详情。"), this));

    m_table = new QTableWidget(0, 7, this);
    m_table->setHorizontalHeaderLabels({ QStringLiteral("任务"), QStringLiteral("对方"),
                                         QStringLiteral("类型"), QStringLiteral("路径"),
                                         QStringLiteral("状态"), QStringLiteral("耗时"),
                                         QStringLiteral("结果") });
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->verticalHeader()->setVisible(false);
    m_table->horizontalHeader()->setStretchLastSection(true);
    m_table->setColumnWidth(0, 100);
    m_table->setColumnWidth(1, 100);
    m_table->setColumnWidth(2, 80);
    m_table->setColumnWidth(3, 280);
    m_table->setColumnWidth(4, 70);
    m_table->setColumnWidth(5, 70);
    root->addWidget(m_table, 1);

    auto* actions = new QHBoxLayout();
    auto* shaButton = new QPushButton(QStringLiteral("SHA256 校验"), this);
    auto* compressButton = new QPushButton(QStringLiteral("压缩目录"), this);
    m_refreshButton = new QPushButton(QStringLiteral("刷新状态"), this);
    actions->addWidget(shaButton);
    actions->addWidget(compressButton);
    actions->addStretch(1);
    actions->addWidget(m_refreshButton);
    root->addLayout(actions);

    connect(shaButton, &QPushButton::clicked, this, &TaskWidget::requestSha256);
    connect(compressButton, &QPushButton::clicked, this, &TaskWidget::requestCompress);
    connect(m_refreshButton, &QPushButton::clicked, this, [this]() {
        const auto records = m_service->records();
        for (auto it = records.cbegin(); it != records.cend(); ++it) {
            if (it->finished)
                onTaskFinished(it.key(), it->ok, it->result, it->elapsedMs);
        }
    });
    connect(m_table, &QTableWidget::cellDoubleClicked, this, &TaskWidget::showResult);
    connect(m_service, &client::TaskService::taskCreated, this, &TaskWidget::onTaskCreated);
    connect(m_service, &client::TaskService::taskUpdated, this, &TaskWidget::onTaskFinished);
}

void TaskWidget::requestSha256()
{
    const QString path = QInputDialog::getText(
        this, QStringLiteral("SHA256 校验"),
        QStringLiteral("对方机器上的文件路径："), QLineEdit::Normal).trimmed();
    if (path.isEmpty() || m_fallbackPeerId.isEmpty()) {
        emit statusMessage(QStringLiteral("请先选择通信对象并填写路径"));
        return;
    }
    m_service->requestSha256(m_fallbackPeerId, path);
}

void TaskWidget::requestCompress()
{
    const QString path = QInputDialog::getText(
        this, QStringLiteral("压缩目录"),
        QStringLiteral("对方机器上的目录路径："), QLineEdit::Normal).trimmed();
    if (path.isEmpty() || m_fallbackPeerId.isEmpty()) {
        emit statusMessage(QStringLiteral("请先选择通信对象并填写路径"));
        return;
    }
    m_service->requestCompress(m_fallbackPeerId, path);
}

void TaskWidget::onTaskCreated(const QUuid& id, const QString& peerId, TaskKind kind,
                               const QString& path)
{
    const int row = m_table->rowCount();
    m_table->insertRow(row);
    const QString shortId = id.toString(QUuid::WithoutBraces).left(8);
    const QString type = kind == TaskKind::Sha256 ? QStringLiteral("SHA256")
                                                  : QStringLiteral("压缩目录");
    const QList<QString> values { shortId, peerId, type, path,
                                  QStringLiteral("执行中"), QStringLiteral("-"),
                                  QStringLiteral("-") };
    for (int column = 0; column < values.size(); ++column) {
        auto* item = new QTableWidgetItem(values.at(column));
        item->setData(Qt::UserRole, id);
        m_table->setItem(row, column, item);
    }
    m_table->setCurrentCell(row, 0);
}

void TaskWidget::onTaskFinished(const QUuid& id, bool ok, const QString& resultOrError,
                                quint64 elapsedMs)
{
    const QString shortId = id.toString(QUuid::WithoutBraces).left(8);
    for (int row = 0; row < m_table->rowCount(); ++row) {
        QTableWidgetItem* item = m_table->item(row, 0);
        if (!item || item->data(Qt::UserRole).toUuid() != id)
            continue;
        m_table->item(row, 4)->setText(ok ? QStringLiteral("完成") : QStringLiteral("失败"));
        m_table->item(row, 5)->setText(QStringLiteral("%1 ms").arg(elapsedMs));
        m_table->item(row, 6)->setText(resultOrError);
        return;
    }
    Q_UNUSED(shortId)
}

void TaskWidget::showResult(int row, int)
{
    QTableWidgetItem* item = m_table->item(row, 0);
    if (!item)
        return;
    const QString detail = QStringLiteral("任务：%1\n对方：%2\n类型：%3\n路径：%4\n"
                                          "状态：%5\n耗时：%6\n结果：\n%7")
            .arg(item->text(), m_table->item(row, 1)->text(), m_table->item(row, 2)->text(),
                 m_table->item(row, 3)->text(), m_table->item(row, 4)->text(),
                 m_table->item(row, 5)->text(), m_table->item(row, 6)->text());
    QMessageBox::information(this, QStringLiteral("任务详情"), detail);
}

} // namespace relayer::gui
