#pragma once

#include "file_service.h"

#include <QDialog>
#include <QList>

class QComboBox;
class QLabel;
class QPushButton;
class QTableWidget;

namespace relayer::gui {

// One dialog for all same-name conflicts of a transfer: one row per file,
// each row chooses overwrite or skip. "全部覆盖"/"全部跳过" apply to every
// row before accepting. Cancel (or closing the window) aborts the batch.
// The passive peer never sees this dialog; only the initiator does.
class ConflictDialog : public QDialog
{
    Q_OBJECT

public:
    explicit ConflictDialog(const QList<client::ConflictItem>& conflicts,
                            QWidget* parent = nullptr);

    // One decision per row, in the same order as the conflicts passed in.
    QList<client::ConflictDecision> decisions() const;

private slots:
    void overwriteAll();
    void skipAll();

private:
    int decisionColumn() const;

    QTableWidget* m_table = nullptr;
    QLabel* m_summary = nullptr;
};

} // namespace relayer::gui
