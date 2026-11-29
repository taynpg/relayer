#include "OwnTableWidget.h"

#include <QApplication>
#include <QDrag>
#include <QDropEvent>
#include <QMimeData>
#include <QMouseEvent>

#include "Base/InfoDrop.h"

// ---------------------------------------------------------------------------
// ComDropTable
// ---------------------------------------------------------------------------

ComDropTable::ComDropTable(QWidget* parent) : QTableWidget(parent)
{
    setAcceptDrops(true);
}

bool ComDropTable::isPathColumn(int col)
{
    // 只有两个列存"路径"：本地目录（本机视角）与相对目录（对端视角）。
    return col == toInt(ComColumn::LocalDir) || col == toInt(ComColumn::RelDir);
}

int ComDropTable::targetColumnFor(int col, bool remote)
{
    if (col == toInt(ComColumn::LocalDir)) {
        return remote ? -1 : toInt(ComColumn::LocalDir);
    }
    if (col == toInt(ComColumn::RelDir)) {
        return remote ? toInt(ComColumn::RelDir) : -1;
    }
    // 落在名称/对端/空白等非路径列：按来源选它该去的那一列。用户把文件扔
    // 到表上就是要加一行，此时再要求"必须精确落在某一列"只会让人以为拖拽
    // 坏了（本地那一列曾经可以随便落，远端整片都不行）。
    return remote ? toInt(ComColumn::RelDir) : toInt(ComColumn::LocalDir);
}

void ComDropTable::setOnInfoDrop(std::function<void(const InfoDrop&, const QString&, int)> cb)
{
    onInfoDrop_ = std::move(cb);
}

bool ComDropTable::isReadOnlyColumn(int col)
{
    // 列的可编辑性在这里一处定义（清单 #1 的"表头配置表"）。拖拽、
    // 补列、恢复配置全部走 ensureItem → 这一个函数，不存在 v1 的
    // "建 item 时设了只读、已有 item 时不设"的分叉。
    return col == toInt(ComColumn::Id) ||     // 程序维护
           col == toInt(ComColumn::Type) ||   // 由 Name 推导
           col == toInt(ComColumn::Mark);
}

QTableWidgetItem* ComDropTable::ensureItem(int row, int col)
{
    if (auto* existing = item(row, col)) {
        return existing;
    }
    auto* created = new QTableWidgetItem();
    if (isReadOnlyColumn(col)) {
        created->setFlags(created->flags() & ~Qt::ItemIsEditable);
    }
    setItem(row, col, created);
    return created;
}

void ComDropTable::setText(int row, int col, const QString& text)
{
    // 前置 ensureItem：调用方不必关心该格此前是否存在。
    ensureItem(row, col)->setText(text);
}

void ComDropTable::setReadOnly(int row, int col, bool readOnly)
{
    auto* it = ensureItem(row, col);
    Qt::ItemFlags flags = it->flags();
    if (readOnly) {
        flags &= ~Qt::ItemIsEditable;
    } else {
        flags |= Qt::ItemIsEditable;
    }
    it->setFlags(flags);
}

void ComDropTable::ensureRowComplete(int row)
{
    for (int col = 0; col < columnCount(); ++col) {
        ensureItem(row, col);
    }
}

namespace {
// 远端来源的对端 id（空 = 本地来源）。标记 MIME 的载荷就是这个 id：
// 只有 QByteArray 一个字段，不引入第二个 MIME。
QString remotePeerOf(const QMimeData* mime)
{
    if (!mime->hasFormat(MY_MIME_DROP_REMOTE_MARK)) {
        return QString();
    }
    return QString::fromUtf8(mime->data(MY_MIME_DROP_REMOTE_MARK));
}
}   // namespace

void ComDropTable::dragEnterEvent(QDragEnterEvent* event)
{
    if (event->mimeData()->hasFormat(MY_MIME_DROP_TYPE)) {
        event->acceptProposedAction();
        return;
    }
    event->ignore();
}

void ComDropTable::dragMoveEvent(QDragMoveEvent* event)
{
    // 拖动过程中就按"落点列 + 来源"给结论：不接受时鼠标显示禁止符，
    // 而不是落下去什么都不发生。dragEnter 只看到列之前的粗判断（-1 时
    // 按来源兜底，所以这里才是真正的判定点）。
    if (!event->mimeData()->hasFormat(MY_MIME_DROP_TYPE)) {
        event->ignore();
        return;
    }
    const QPoint pos = event->position().toPoint();
    const QString peer = remotePeerOf(event->mimeData());
    if (targetColumnFor(columnAt(pos.x()), !peer.isEmpty()) < 0) {
        event->ignore();
        return;
    }
    event->acceptProposedAction();
}

bool ComDropTable::handleInfoDrop(const QMimeData* mime, const QPoint& viewportPos)
{
    if (mime == nullptr || !mime->hasFormat(MY_MIME_DROP_TYPE)) {
        return false;
    }
    const QString peer = remotePeerOf(mime);
    const int targetCol = targetColumnFor(columnAt(viewportPos.x()), !peer.isEmpty());
    if (targetCol < 0) {
        return false;
    }
    if (onInfoDrop_) {
        onInfoDrop_(infoUnpack<InfoDrop>(mime->data(MY_MIME_DROP_TYPE)), peer, targetCol);
    }
    return true;
}

void ComDropTable::dropEvent(QDropEvent* event)
{
    if (handleInfoDrop(event->mimeData(), event->position().toPoint())) {
        event->acceptProposedAction();
        return;
    }
    event->ignore();
}

// ---------------------------------------------------------------------------
// ExpDropTable
// ---------------------------------------------------------------------------

ExpDropTable::ExpDropTable(QWidget* parent) : QTableWidget(parent)
{
    setAcceptDrops(true);
    setDragEnabled(true);
}

void ExpDropTable::setGetOwnRoot(std::function<QString()> getOwnRoot)
{
    getOwnRoot_ = std::move(getOwnRoot);
}

void ExpDropTable::setOnInfoDropped(std::function<void(const InfoDrop&)> onDropped)
{
    onInfoDropped_ = std::move(onDropped);
}

void ExpDropTable::setRemoteOrigin(const QString& peerId)
{
    remoteOrigin_ = peerId;
}

void ExpDropTable::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        dragStart_ = event->position().toPoint();
    }
    QTableWidget::mousePressEvent(event);
}

void ExpDropTable::mouseMoveEvent(QMouseEvent* event)
{
    if (!(event->buttons() & Qt::LeftButton)) {
        return;
    }
    if ((event->position().toPoint() - dragStart_).manhattanLength() < QApplication::startDragDistance()) {
        return;
    }

    // 清单 #4/#7：不假设"选中项必然整行且列数对齐"。selectedRows()
    // 给出的是行号集合，每行按列名取值，选中不完整时宁可少拖也不取错。
    InfoDrop infoDrop;
    if (getOwnRoot_) {
        infoDrop.from = getOwnRoot_();
    }
    const QList<QTableWidgetItem*> selected = selectedItems();
    QSet<int> rows;
    for (auto* it : selected) {
        rows.insert(it->row());
    }
    for (int row : rows) {
        auto* nameItem = item(row, toInt(ExpColumn::Name));
        auto* typeItem = item(row, toInt(ExpColumn::Type));
        if (!nameItem || !typeItem) {
            continue;
        }
        InfoDropItem dropItem;
        dropItem.fileName = nameItem->text();
        dropItem.type = typeItem->text() == QStringLiteral("Dir") ? 0 : 1;
        infoDrop.items.push_back(dropItem);
    }
    if (infoDrop.items.isEmpty()) {
        return;
    }

    auto* mimeData = new QMimeData();
    mimeData->setData(MY_MIME_DROP_TYPE, infoPack(infoDrop));
    if (!remoteOrigin_.isEmpty()) {
        // 载荷里带对端 id：对照表据此把行落到「相对目录」列并填上「对端」。
        // 本地面板不带这个 MIME，两者靠"有没有"区分，不看内容。
        mimeData->setData(MY_MIME_DROP_REMOTE_MARK, remoteOrigin_.toUtf8());
    }

    auto* drag = new QDrag(this);
    drag->setMimeData(mimeData);
    drag->exec(Qt::CopyAction | Qt::MoveAction);
}

void ExpDropTable::dropEvent(QDropEvent* event)
{
    const auto* source = qobject_cast<const QTableWidget*>(event->source());
    if (source != this && event->mimeData()->hasFormat(MY_MIME_DROP_TYPE)) {
        if (onInfoDropped_) {
            onInfoDropped_(infoUnpack<InfoDrop>(event->mimeData()->data(MY_MIME_DROP_TYPE)));
        }
        event->acceptProposedAction();
        return;
    }
    // 自拖不处理（本表内移动没有意义），交给默认行为忽略。
    QTableWidget::dropEvent(event);
}

void ExpDropTable::dragEnterEvent(QDragEnterEvent* event)
{
    const auto* source = qobject_cast<const QTableWidget*>(event->source());
    if (source == this) {
        event->ignore();
        return;
    }
    if (!event->mimeData()->hasFormat(MY_MIME_DROP_TYPE)) {
        event->ignore();
        return;
    }
    event->acceptProposedAction();
}

void ExpDropTable::dragMoveEvent(QDragMoveEvent* event)
{
    const auto* source = qobject_cast<const QTableWidget*>(event->source());
    if (source == this) {
        event->ignore();
        return;
    }
    if (!event->mimeData()->hasFormat(MY_MIME_DROP_TYPE)) {
        event->ignore();
        return;
    }
    event->acceptProposedAction();
}
