#pragma once

#include <QComboBox>
#include <QStringList>

class QStandardItemModel;

// A combo box whose items carry check boxes. Clicking an item toggles it and
// keeps the popup open; checked items are shown joined in the read-only line
// edit. Used by the file browser's collapsible filter row.
class CheckableComboBox : public QComboBox
{
    Q_OBJECT

public:
    explicit CheckableComboBox(QWidget* parent = nullptr);

    // Rebuilds the options while keeping the check state of identically named
    // entries (so a suffix selection survives navigation to another folder).
    void setOptions(const QStringList& options);
    QStringList checkedItems() const;

public slots:
    void setCheckedItems(const QStringList& items);

signals:
    void checkedItemsChanged(const QStringList& items);

protected:
    bool eventFilter(QObject* obj, QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;

private:
    void applyChecked(const QStringList& items);
    void toggleIndex(const QModelIndex& index);
    void updateDisplay();
};
