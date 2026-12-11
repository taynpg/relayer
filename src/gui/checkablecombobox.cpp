#include "checkablecombobox.h"

#include <QAbstractItemView>
#include <QEvent>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMouseEvent>
#include <QStandardItem>
#include <QStandardItemModel>

CheckableComboBox::CheckableComboBox(QWidget* parent)
    : QComboBox(parent)
{
    setModel(new QStandardItemModel(this));
    setEditable(true);
    lineEdit()->setReadOnly(true);
    lineEdit()->setPlaceholderText(QStringLiteral("全部后缀（不筛选）"));

    // Intercept mouse release on the popup viewport: toggle the item without
    // selecting-and-closing the combo, as in the reference implementation.
    view()->viewport()->installEventFilter(this);
}

void CheckableComboBox::setOptions(const QStringList& options)
{
    const QStringList previously = checkedItems();
    auto* m = qobject_cast<QStandardItemModel*>(model());
    m->removeRows(0, m->rowCount());

    for (const QString& opt : options) {
        auto* item = new QStandardItem(opt);
        item->setFlags(Qt::ItemIsEnabled | Qt::ItemIsUserCheckable);
        item->setData(Qt::Unchecked, Qt::CheckStateRole);
        m->appendRow(item);
    }

    applyChecked(previously);
    updateDisplay();
}

QStringList CheckableComboBox::checkedItems() const
{
    QStringList result;
    const auto* m = qobject_cast<const QStandardItemModel*>(model());
    for (int i = 0; i < m->rowCount(); ++i) {
        const auto* item = m->item(i);
        if (item && item->checkState() == Qt::Checked)
            result.append(item->text());
    }
    return result;
}

void CheckableComboBox::setCheckedItems(const QStringList& items)
{
    applyChecked(items);
    updateDisplay();
    emit checkedItemsChanged(checkedItems());
}

void CheckableComboBox::applyChecked(const QStringList& items)
{
    auto* m = qobject_cast<QStandardItemModel*>(model());
    for (int i = 0; i < m->rowCount(); ++i) {
        auto* item = m->item(i);
        if (item)
            item->setCheckState(items.contains(item->text()) ? Qt::Checked : Qt::Unchecked);
    }
}

bool CheckableComboBox::eventFilter(QObject* obj, QEvent* event)
{
    if (obj == view()->viewport() && event->type() == QEvent::MouseButtonRelease) {
        auto* me = static_cast<QMouseEvent*>(event);
        if (me->button() == Qt::LeftButton) {
            const QModelIndex index = view()->indexAt(me->pos());
            if (index.isValid()) {
                toggleIndex(index);
                return true; // keep the popup open
            }
        }
    }
    return QComboBox::eventFilter(obj, event);
}

void CheckableComboBox::keyPressEvent(QKeyEvent* event)
{
    if (event->key() == Qt::Key_Space && view()->isVisible()
        && view()->currentIndex().isValid()) {
        toggleIndex(view()->currentIndex());
        return;
    }
    QComboBox::keyPressEvent(event);
}

void CheckableComboBox::toggleIndex(const QModelIndex& index)
{
    auto* m = qobject_cast<QStandardItemModel*>(model());
    auto* item = m->itemFromIndex(index);
    if (!item || !(item->flags() & Qt::ItemIsUserCheckable))
        return;
    item->setCheckState(item->checkState() == Qt::Checked ? Qt::Unchecked : Qt::Checked);
    updateDisplay();
    emit checkedItemsChanged(checkedItems());
}

void CheckableComboBox::updateDisplay()
{
    const QStringList checked = checkedItems();
    if (checked.isEmpty())
        lineEdit()->clear(); // shows the placeholder again
    else
        setEditText(checked.join(QStringLiteral("; ")));
}
