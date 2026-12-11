#include "filebrowserwidget.h"

#include "protocol.h"

#include <QAction>
#include <QComboBox>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QDrag>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMimeData>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QSettings>
#include <QStandardItem>
#include <QStandardItemModel>
#include <QUrl>
#include <QVBoxLayout>

namespace relayer::gui {

namespace {
constexpr char kMimeType[] = "application/x-relayer-files";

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
} // namespace

FileTableView::FileTableView(FileBrowserWidget* browser, QWidget* parent)
    : QTableView(parent)
    , m_browser(browser)
{
    setSelectionBehavior(QAbstractItemView::SelectRows);
    setSelectionMode(QAbstractItemView::ExtendedSelection);
    setEditTriggers(QAbstractItemView::NoEditTriggers);
    setDragEnabled(true);
    setAcceptDrops(true);
    setDragDropMode(QAbstractItemView::DragDrop);
    setDefaultDropAction(Qt::CopyAction);
    setAlternatingRowColors(true);
    setSortingEnabled(true);
}

void FileTableView::startDrag(Qt::DropActions)
{
    if (!m_browser || !selectionModel())
        return;
    const QList<core::TransferEntry> entries = m_browser->selectedTransferEntries();
    if (entries.isEmpty())
        return;

    QJsonArray array;
    for (const core::TransferEntry& entry : entries) {
        QJsonObject item;
        item.insert(QStringLiteral("sourcePath"), entry.sourcePath);
        item.insert(QStringLiteral("relativePath"), entry.relativePath);
        item.insert(QStringLiteral("isDir"), entry.isDir);
        item.insert(QStringLiteral("size"), static_cast<qint64>(entry.size));
        array.append(item);
    }
    QJsonObject root;
    root.insert(QStringLiteral("sourceMode"), m_browser->modeKey());
    root.insert(QStringLiteral("sourcePeer"), m_browser->peerId());
    root.insert(QStringLiteral("entries"), array);

    const QByteArray bytes = QJsonDocument(root).toJson(QJsonDocument::Compact);
    auto* mime = new QMimeData;
    mime->setData(QString::fromLatin1(kMimeType), bytes);
    mime->setText(QString::fromUtf8(bytes));
    QDrag drag(this);
    drag.setMimeData(mime);
    drag.exec(Qt::CopyAction);
}

void FileTableView::dragEnterEvent(QDragEnterEvent* event)
{
    const QMimeData* mime = event->mimeData();
    const bool externalFiles = mime->hasUrls()
            && m_browser && m_browser->mode() == FileBrowserWidget::Mode::Remote;
    if (mime->hasFormat(QString::fromLatin1(kMimeType)) || externalFiles)
        event->acceptProposedAction();
    else
        QTableView::dragEnterEvent(event);
}

void FileTableView::dropEvent(QDropEvent* event)
{
    if (!m_browser) {
        QTableView::dropEvent(event);
        return;
    }

    const QMimeData* mime = event->mimeData();
    if (mime->hasFormat(QString::fromLatin1(kMimeType))) {
        const QJsonObject root = QJsonDocument::fromJson(mime->data(kMimeType)).object();
        const QString sourceMode = root.value(QStringLiteral("sourceMode")).toString();
        const QString sourcePeer = root.value(QStringLiteral("sourcePeer")).toString();

        QList<core::TransferEntry> entries;
        for (const QJsonValue& value : root.value(QStringLiteral("entries")).toArray()) {
            const QJsonObject item = value.toObject();
            core::TransferEntry entry;
            entry.sourcePath = item.value(QStringLiteral("sourcePath")).toString();
            entry.relativePath = item.value(QStringLiteral("relativePath")).toString();
            entry.isDir = item.value(QStringLiteral("isDir")).toBool();
            entry.size = static_cast<quint64>(item.value(QStringLiteral("size")).toDouble());
            if (!entry.sourcePath.isEmpty())
                entries.append(entry);
        }
        if (entries.isEmpty())
            return;

        if (sourceMode == QStringLiteral("local")
            && m_browser->mode() == FileBrowserWidget::Mode::Remote) {
            QStringList paths;
            for (const core::TransferEntry& entry : entries)
                paths << entry.sourcePath;
            m_browser->service()->pushFiles(m_browser->peerId(), paths,
                                            m_browser->currentPath());
            event->acceptProposedAction();
        } else if (sourceMode == QStringLiteral("remote")
                   && m_browser->mode() == FileBrowserWidget::Mode::Local) {
            m_browser->service()->pullFiles(sourcePeer, entries, m_browser->currentPath());
            event->acceptProposedAction();
        }
        return;
    }

    if (mime->hasUrls() && m_browser->mode() == FileBrowserWidget::Mode::Remote) {
        QStringList paths;
        for (const QUrl& url : mime->urls()) {
            if (url.isLocalFile())
                paths << url.toLocalFile();
        }
        if (!paths.isEmpty()) {
            m_browser->service()->pushFiles(m_browser->peerId(), paths,
                                            m_browser->currentPath());
            event->acceptProposedAction();
        }
        return;
    }

    QTableView::dropEvent(event);
}

FileBrowserWidget::FileBrowserWidget(Mode mode, client::FileService* service, QWidget* parent)
    : QWidget(parent)
    , m_mode(mode)
    , m_service(service)
{
    buildUi();
    loadHistory();

    connect(m_pathCombo->lineEdit(), &QLineEdit::returnPressed, this, &FileBrowserWidget::onVisit);
    connect(m_filterButton, &QPushButton::clicked, this, &FileBrowserWidget::onFilterToggled);
    connect(m_filterEdit, &QLineEdit::returnPressed, this, &FileBrowserWidget::onApplyFilter);
    connect(m_view, &QTableView::doubleClicked, this, &FileBrowserWidget::onDoubleClicked);
    connect(m_view, &QTableView::customContextMenuRequested,
            this, &FileBrowserWidget::onContextMenu);
    connect(m_service, &client::FileService::remoteListed,
            this, &FileBrowserWidget::onRemoteListed);
    connect(m_service, &client::FileService::pathOperationDone,
            this, &FileBrowserWidget::onPathOperationDone);
}

void FileBrowserWidget::buildUi()
{
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(6, 6, 6, 6);

    auto* top = new QHBoxLayout();
    m_pathCombo = new QComboBox(this);
    m_pathCombo->setEditable(true);
    top->addWidget(new QLabel(QStringLiteral("访问路径"), this));
    top->addWidget(m_pathCombo, 1);

    auto* visitButton = new QPushButton(QStringLiteral("访问"), this);
    auto* homeButton = new QPushButton(QStringLiteral("家目录"), this);
    auto* upButton = new QPushButton(QStringLiteral("上一级"), this);
    m_filterButton = new QPushButton(QStringLiteral("筛选"), this);
    top->addWidget(visitButton);
    top->addWidget(homeButton);
    top->addWidget(upButton);
    top->addWidget(m_filterButton);
    layout->addLayout(top);

    m_filterEdit = new QLineEdit(this);
    m_filterEdit->setPlaceholderText(QStringLiteral("筛选（支持 * / ? 通配符）"));
    m_filterEdit->setVisible(false);
    layout->addWidget(m_filterEdit);

    m_model = new QStandardItemModel(0, 4, this);
    m_model->setHorizontalHeaderLabels({ QStringLiteral("名称"), QStringLiteral("修改时间"),
                                         QStringLiteral("类型"), QStringLiteral("大小") });
    m_view = new FileTableView(this, this);
    m_view->setModel(m_model);
    m_view->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_view->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_view->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    m_view->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    m_view->verticalHeader()->setVisible(false);
    m_view->setContextMenuPolicy(Qt::CustomContextMenu);
    layout->addWidget(m_view);

    auto* hint = new QLabel(m_mode == Mode::Local
                                ? QStringLiteral("本地：可直接操作；拖到远端即上传")
                                : QStringLiteral("远端：操作作用于对方；拖到本地即下载"), this);
    hint->setStyleSheet(QStringLiteral("color: #808080;"));
    layout->addWidget(hint);

    connect(visitButton, &QPushButton::clicked, this, &FileBrowserWidget::onVisit);
    connect(homeButton, &QPushButton::clicked, this, &FileBrowserWidget::goHome);
    connect(upButton, &QPushButton::clicked, this, &FileBrowserWidget::goUp);

    m_contextMenu = new QMenu(this);
    m_contextMenu->addAction(QStringLiteral("新建文件夹"), this, &FileBrowserWidget::onNewFolder);
    m_contextMenu->addAction(QStringLiteral("重命名"), this, &FileBrowserWidget::onRename);
    m_contextMenu->addAction(QStringLiteral("删除"), this, &FileBrowserWidget::onDelete);
    m_contextMenu->addSeparator();
    m_contextMenu->addAction(QStringLiteral("详细信息"), this, &FileBrowserWidget::onDetails);
    m_contextMenu->addSeparator();
    m_contextMenu->addAction(QStringLiteral("SHA256 校验"), this, &FileBrowserWidget::onSha256);
    m_contextMenu->addAction(QStringLiteral("压缩目录"), this, &FileBrowserWidget::onCompress);
    m_contextMenu->addSeparator();
    m_contextMenu->addAction(m_mode == Mode::Local ? QStringLiteral("上传到远端")
                                                   : QStringLiteral("下载到本地"),
                             this, m_mode == Mode::Local ? &FileBrowserWidget::onUpload
                                                         : &FileBrowserWidget::onDownload);
}

void FileBrowserWidget::loadHistory()
{
    const QString iniPath = QCoreApplication::applicationDirPath() + QStringLiteral("/relayer.ini");
    QSettings settings(iniPath, QSettings::IniFormat);
    m_history = settings.value(modeKey() + QStringLiteral("History")).toStringList();
    m_pathCombo->addItems(m_history);
    goHome();
}

void FileBrowserWidget::saveHistory()
{
    if (m_currentPath.isEmpty())
        return;
    m_history.removeAll(m_currentPath);
    m_history.prepend(m_currentPath);
    while (m_history.size() > 10)
        m_history.removeLast();
    if (m_pathCombo->findText(m_currentPath) < 0)
        m_pathCombo->insertItem(0, m_currentPath);
    const QString iniPath = QCoreApplication::applicationDirPath() + QStringLiteral("/relayer.ini");
    QSettings settings(iniPath, QSettings::IniFormat);
    settings.setValue(modeKey() + QStringLiteral("History"), m_history);
}

void FileBrowserWidget::setPeerId(const QString& peerId)
{
    if (m_peerId == peerId)
        return;
    m_peerId = peerId;
    if (m_mode == Mode::Remote)
        refresh();
}

void FileBrowserWidget::navigateTo(const QString& path)
{
    m_currentPath = path.trimmed();
    if (m_currentPath.isEmpty() && m_mode == Mode::Local)
        m_currentPath = QDir::homePath();
    m_pathCombo->setEditText(m_currentPath);

    if (m_mode == Mode::Local) {
        QString error;
        const QList<core::FileEntry> entries =
            client::FileService::listLocal(m_currentPath, m_filter, &error);
        if (!error.isEmpty()) {
            m_model->clear();
            emit statusMessage(error);
            return;
        }
        showEntries(entries);
        saveHistory();
    } else {
        if (m_peerId.isEmpty()) {
            m_model->setRowCount(0);
            emit statusMessage(QStringLiteral("请先在连接面板选择通信对象"));
            return;
        }
        m_service->listRemote(m_peerId, m_currentPath, m_filter);
        saveHistory();
    }
}

void FileBrowserWidget::refresh()
{
    navigateTo(m_currentPath);
}

void FileBrowserWidget::goHome()
{
    navigateTo(m_mode == Mode::Local ? QDir::homePath() : QString());
}

void FileBrowserWidget::goUp()
{
    if (m_currentPath.isEmpty())
        return;
    QDir directory(m_currentPath);
    if (directory.cdUp())
        navigateTo(directory.path());
    else
        navigateTo(m_mode == Mode::Local ? QDir::rootPath() : QString());
}

void FileBrowserWidget::onVisit()
{
    navigateTo(m_pathCombo->currentText());
}

void FileBrowserWidget::onFilterToggled()
{
    if (m_filterEdit->isVisible()) {
        m_filterEdit->setVisible(false);
        m_filterEdit->clear();
        m_filter.clear();
        refresh();
    } else {
        m_filterEdit->setVisible(true);
        m_filterEdit->setFocus();
    }
}

void FileBrowserWidget::onApplyFilter()
{
    if (!m_filterEdit->isVisible())
        return;
    m_filter = m_filterEdit->text();
    refresh();
}

void FileBrowserWidget::onDoubleClicked(const QModelIndex& index)
{
    const core::FileEntry entry = entryAtRow(index.row());
    if (entry.isDir)
        navigateTo(fullPath(entry.name));
    else
        emit statusMessage(QStringLiteral("文件：%1").arg(fullPath(entry.name)));
}

void FileBrowserWidget::onContextMenu(const QPoint& point)
{
    const int row = m_view->indexAt(point).row();
    if (row >= 0)
        m_view->selectRow(row);
    m_contextMenu->exec(m_view->viewport()->mapToGlobal(point));
}

void FileBrowserWidget::onNewFolder()
{
    bool ok = false;
    const QString name = QInputDialog::getText(this, QStringLiteral("新建文件夹"),
                                               QStringLiteral("文件夹名称："),
                                               QLineEdit::Normal, QString(), &ok);
    if (!ok || name.isEmpty())
        return;
    const QString path = fullPath(name);
    if (m_mode == Mode::Local) {
        if (!QDir().mkpath(path))
            emit statusMessage(QStringLiteral("创建失败：%1").arg(path));
        else
            refresh();
    } else {
        m_service->createRemoteDir(m_peerId, path);
    }
}

void FileBrowserWidget::onRename()
{
    const int row = selectedRow();
    if (row < 0)
        return;
    const core::FileEntry entry = entryAtRow(row);
    bool ok = false;
    const QString name = QInputDialog::getText(this, QStringLiteral("重命名"),
                                               QStringLiteral("新名称："),
                                               QLineEdit::Normal, entry.name, &ok);
    if (!ok || name.isEmpty() || name == entry.name)
        return;
    const QString from = fullPath(entry.name);
    const QString to = fullPath(name);
    if (m_mode == Mode::Local) {
        if (!QFile::rename(from, to))
            emit statusMessage(QStringLiteral("重命名失败：%1").arg(from));
        else
            refresh();
    } else {
        m_service->renameRemote(m_peerId, from, to);
    }
}

void FileBrowserWidget::onDelete()
{
    const QList<core::TransferEntry> entries = selectedTransferEntries();
    if (entries.isEmpty())
        return;
    const QString question = entries.size() == 1
            ? QStringLiteral("确定删除 %1 吗？此操作不可恢复。").arg(entries.first().relativePath)
            : QStringLiteral("确定删除选中的 %1 个项目吗？此操作不可恢复。").arg(entries.size());
    if (QMessageBox::question(this, QStringLiteral("删除确认"), question,
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
        != QMessageBox::Yes)
        return;

    for (const core::TransferEntry& entry : entries) {
        const QString path = fullPath(entry.relativePath);
        if (m_mode == Mode::Local) {
            const QFileInfo info(path);
            const bool removed = info.isDir() ? QDir(path).removeRecursively()
                                              : QFile::remove(path);
            if (!removed)
                emit statusMessage(QStringLiteral("删除失败：%1").arg(path));
        } else {
            m_service->deleteRemote(m_peerId, path);
        }
    }
    if (m_mode == Mode::Local)
        refresh();
}

void FileBrowserWidget::onDetails()
{
    const int row = selectedRow();
    if (row < 0)
        return;
    const core::FileEntry entry = entryAtRow(row);
    const QString text = QStringLiteral("名称：%1\n路径：%2\n类型：%3\n大小：%4\n修改时间：%5")
            .arg(entry.name,
                 fullPath(entry.name),
                 entry.isDir ? QStringLiteral("文件夹") : QStringLiteral("文件"),
                 entry.isDir ? QStringLiteral("—") : formatSize(entry.size),
                 entry.modifiedMs > 0
                     ? QDateTime::fromMSecsSinceEpoch(entry.modifiedMs)
                           .toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"))
                     : QStringLiteral("—"));
    QMessageBox::information(this, QStringLiteral("详细信息"), text);
}

void FileBrowserWidget::onUpload()
{
    QStringList paths;
    for (const core::TransferEntry& entry : selectedTransferEntries())
        paths << entry.sourcePath;
    if (!paths.isEmpty())
        emit uploadRequested(paths);
}

void FileBrowserWidget::onDownload()
{
    const QList<core::TransferEntry> entries = selectedTransferEntries();
    if (!entries.isEmpty())
        emit downloadRequested(entries);
}

void FileBrowserWidget::onSha256()
{
    const int row = selectedRow();
    if (row < 0)
        return;
    const core::FileEntry entry = entryAtRow(row);
    if (entry.isDir) {
        emit statusMessage(QStringLiteral("SHA256 校验请选择文件"));
        return;
    }
    const QString peer = m_mode == Mode::Local ? QString() : m_peerId;
    if (m_mode == Mode::Remote && peer.isEmpty()) {
        emit statusMessage(QStringLiteral("请先选择通信对象"));
        return;
    }
    emit taskRequested(core::TaskKind::Sha256, fullPath(entry.name), peer);
}

void FileBrowserWidget::onCompress()
{
    const int row = selectedRow();
    if (row < 0)
        return;
    const core::FileEntry entry = entryAtRow(row);
    if (!entry.isDir) {
        emit statusMessage(QStringLiteral("压缩任务请选择文件夹"));
        return;
    }
    const QString peer = m_mode == Mode::Local ? QString() : m_peerId;
    if (m_mode == Mode::Remote && peer.isEmpty()) {
        emit statusMessage(QStringLiteral("请先选择通信对象"));
        return;
    }
    emit taskRequested(core::TaskKind::CompressDir, fullPath(entry.name), peer);
}

void FileBrowserWidget::onRemoteListed(const QString& peerId, const QString& path, bool ok,
                                       const QString& error,
                                       const QList<core::FileEntry>& entries)
{
    if (m_mode != Mode::Remote || peerId != m_peerId || path != m_currentPath)
        return;
    if (!ok) {
        m_model->setRowCount(0);
        emit statusMessage(error);
        return;
    }
    showEntries(entries);
}

void FileBrowserWidget::onPathOperationDone(const QString& peerId, core::PeerMessageType type,
                                            bool ok, const QString& error, const QString& path)
{
    if (m_mode != Mode::Remote || peerId != m_peerId)
        return;
    emit statusMessage(ok ? QStringLiteral("%1 成功：%2")
                                .arg(core::typeName(type), path)
                          : error);
    refresh();
}

void FileBrowserWidget::showEntries(const QList<core::FileEntry>& entries)
{
    m_model->clear();
    m_model->setHorizontalHeaderLabels({ QStringLiteral("名称"), QStringLiteral("修改时间"),
                                         QStringLiteral("类型"), QStringLiteral("大小") });
    for (const core::FileEntry& entry : entries) {
        const QFileInfo info(fullPath(entry.name));
        auto* nameItem = new QStandardItem(entry.name);
        if (entry.isDir)
            nameItem->setIcon(m_icons.icon(QFileIconProvider::Folder));
        else
            nameItem->setIcon(m_icons.icon(info));
        nameItem->setData(entry.size, Qt::UserRole + 1);
        nameItem->setData(entry.isDir, Qt::UserRole + 2);
        nameItem->setData(entry.modifiedMs, Qt::UserRole + 3);

        auto* timeItem = new QStandardItem(
            entry.modifiedMs > 0
                ? QDateTime::fromMSecsSinceEpoch(entry.modifiedMs)
                      .toString(QStringLiteral("yyyy-MM-dd HH:mm"))
                : QStringLiteral("—"));
        auto* typeItem = new QStandardItem(entry.isDir ? QStringLiteral("Dir")
                                                      : QStringLiteral("File"));
        auto* sizeItem = new QStandardItem(entry.isDir ? QStringLiteral("—")
                                                      : formatSize(entry.size));
        for (QStandardItem* item : { nameItem, timeItem, typeItem, sizeItem })
            item->setEditable(false);
        m_model->appendRow({ nameItem, timeItem, typeItem, sizeItem });
    }
    m_view->sortByColumn(0, Qt::AscendingOrder);
}

QString FileBrowserWidget::fullPath(const QString& name) const
{
    if (name.isEmpty())
        return m_currentPath;
    return QDir(m_currentPath.isEmpty() ? QDir::homePath() : m_currentPath).filePath(name);
}

int FileBrowserWidget::selectedRow() const
{
    const QModelIndexList rows = m_view->selectionModel()->selectedRows();
    return rows.isEmpty() ? -1 : rows.first().row();
}

core::FileEntry FileBrowserWidget::entryAtRow(int row) const
{
    QStandardItem* item = m_model->item(row, 0);
    if (!item)
        return {};
    core::FileEntry entry;
    entry.name = item->text();
    entry.size = static_cast<quint64>(item->data(Qt::UserRole + 1).toULongLong());
    entry.isDir = item->data(Qt::UserRole + 2).toBool();
    entry.modifiedMs = item->data(Qt::UserRole + 3).toLongLong();
    return entry;
}

QList<core::TransferEntry> FileBrowserWidget::selectedTransferEntries() const
{
    QList<core::TransferEntry> result;
    const QModelIndexList rows = m_view->selectionModel()->selectedRows();
    for (const QModelIndex& index : rows) {
        const core::FileEntry entry = entryAtRow(index.row());
        if (entry.name.isEmpty())
            continue;
        result.append({ fullPath(entry.name), entry.name, entry.isDir, entry.size });
    }
    return result;
}

} // namespace relayer::gui
