#pragma once

#include <QDialog>
#include <QUuid>

class QLabel;
class QProgressBar;
class QPushButton;

namespace relayer::gui {

// A small, non-modal "processing" dialog shown while the initiator hashes a
// batch for the rough check. It keeps the GUI thread alive (the work itself is
// frame-sliced) and lets the user abandon the whole batch: the "abandon"
// button and closing the window both emit abandoned(), which MainWindow turns
// into FileService::abandonTransfer(). The passive peer never sees this.
class CheckWaitDialog : public QDialog
{
    Q_OBJECT

public:
    explicit CheckWaitDialog(const QUuid& id, QWidget* parent = nullptr);

    QUuid id() const { return m_id; }
    void setDescription(const QString& text);
    void setProgress(int done, int total);
    // Close without treating it as a user abandon (used when the check phase
    // finishes normally).
    void dismiss();

signals:
    void abandoned(const QUuid& id);

protected:
    void closeEvent(QCloseEvent* event) override;

private slots:
    void onAbandon();

private:
    QUuid m_id;
    QString m_description;
    bool m_dismissed = false;
    QLabel* m_label = nullptr;
    QProgressBar* m_bar = nullptr;
    QPushButton* m_abandonButton = nullptr;
};

} // namespace relayer::gui
