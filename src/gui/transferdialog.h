#pragma once

#include "messages.h"

#include <QDialog>

class QComboBox;
class QLabel;
class QProgressBar;
class QPushButton;

namespace relayer::gui {

// One dialog per transfer task. Incoming offers expose accept/reject and a
// conflict policy; outgoing tasks expose cancel. Progress is kept separate
// from the control channel so large transfers never block other commands.
class TransferDialog : public QDialog
{
    Q_OBJECT

public:
    explicit TransferDialog(const QUuid& id, const QString& peer, bool incoming,
                            QWidget* parent = nullptr);

    QUuid id() const { return m_id; }
    void setSummary(const core::TransferOffer& offer);
    void setAccepted(bool accepted, const QString& reason);
    void updateProgress(const QString& file, quint64 done, quint64 total, double speed);
    void finish(bool ok, const QString& error);

signals:
    void offerResponded(const QUuid& id, bool accepted, core::ConflictPolicy policy);
    void cancelled(const QUuid& id);

private slots:
    void onAccept();
    void onReject();
    void onCancel();

private:
    core::ConflictPolicy selectedPolicy() const;

    QUuid m_id;
    bool m_incoming;
    QLabel* m_fileLabel = nullptr;
    QLabel* m_detailLabel = nullptr;
    QProgressBar* m_bar = nullptr;
    QComboBox* m_policy = nullptr;
    QPushButton* m_accept = nullptr;
    QPushButton* m_reject = nullptr;
    QPushButton* m_cancel = nullptr;
    QPushButton* m_close = nullptr;
};

} // namespace relayer::gui
