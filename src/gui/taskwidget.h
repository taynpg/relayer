#pragma once

#include "task_service.h"

#include <QWidget>

class QPushButton;
class QTableWidget;

namespace relayer::gui {

using core::TaskKind;

// Lists background jobs sent to peers. Jobs execute remotely and show up here
// later with a digest or an error, without blocking browsing or transfers.
class TaskWidget : public QWidget
{
    Q_OBJECT

public:
    explicit TaskWidget(client::TaskService* service, QWidget* parent = nullptr);

    void setFallbackPeerId(const QString& id) { m_fallbackPeerId = id; }

signals:
    void statusMessage(const QString& message);

private slots:
    void requestSha256();
    void requestCompress();
    void showResult(int row, int column);
    void onTaskCreated(const QUuid& id, const QString& peerId, TaskKind kind,
                       const QString& path);
    void onTaskFinished(const QUuid& id, bool ok, const QString& resultOrError,
                        quint64 elapsedMs);

private:
    client::TaskService* m_service;
    QString m_fallbackPeerId;
    QTableWidget* m_table = nullptr;
    QPushButton* m_refreshButton = nullptr;
};

} // namespace relayer::gui
