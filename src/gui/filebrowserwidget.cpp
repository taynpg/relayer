#include "filebrowserwidget.h"

#include "MenuIcons.h"
#include "inputdialoghelper.h"
#include "layer_archive.h"
#include "path_util.h"
#include "protocol.h"

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QDrag>
#include <QDragEnterEvent>
#include <QDragMoveEvent>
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
#include <QStandardItem>
#include <QStandardItemModel>
#include <QStyle>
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

// Only two icons, resolved once from the application style (same as relayFile).
// QFileIconProvider::icon(QFileInfo) asks the OS shell for each file's icon,
// which is what made large directories stutter; these cached style icons are
// pure in-process pixmaps with no per-file filesystem/shell lookup.
const QIcon& entryIcon(bool isDir)
{
    static const QIcon dirIcon = QApplication::style()->standardIcon(QStyle::SP_DirIcon);
    static const QIcon fileIcon = QApplication::style()->standardIcon(QStyle::SP_FileIcon);
    return isDir ? dirIcon : fileIcon;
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
        item.insert(QStringLiteral("permissions"), static_cast<qint64>(entry.permissions));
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
    // Offer both actions like the reference client; the target picks Copy.
    drag.exec(Qt::CopyAction | Qt::MoveAction);
}

namespace {
// A drop is acceptable when it carries our internal payload, or (onto a remote
// view) external files from the desktop. Shared by enter/move so the cursor
// stays valid for the whole drag instead of turning into the "forbidden" icon.
bool isAcceptableDrop(const QMimeData* mime, FileBrowserWidget* browser)
{
    if (mime->hasFormat(QString::fromLatin1(kMimeType)))
        return true;
    return mime->hasUrls() && browser
            && browser->mode() == FileBrowserWidget::Mode::Remote;
}
} // namespace

void FileTableView::dragEnterEvent(QDragEnterEvent* event)
{
    if (isAcceptableDrop(event->mimeData(), m_browser))
        event->acceptProposedAction();
    else
        QTableView::dragEnterEvent(event);
}

void FileTableView::dragMoveEvent(QDragMoveEvent* event)
{
    // QAbstractItemView's default dragMoveEvent only accepts mime types its
    // model understands, so our custom type is rejected mid-drag. Accept it
    // explicitly (same as relayFile) to keep the drag alive until drop.
    if (isAcceptableDrop(event->mimeData(), m_browser))
        event->acceptProposedAction();
    else
        QTableView::dragMoveEvent(event);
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
            entry.permissions = static_cast<quint32>(
                item.value(QStringLiteral("permissions")).toInt(0)) & 0777u;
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
    // Only the local browser knows its roots up front. The remote browser must
    // wait for the peer's ROOTS_RESP so it never shows local paths for a peer
    // running a different OS (e.g. Linux showing /home/xxx for Windows C:/, D:/).
    if (m_mode == Mode::Local)
        fillPathRoots();
    else
        connect(m_service, &client::FileService::remoteRootsReceived,
                this, &FileBrowserWidget::onRemoteRootsReceived);

    connect(m_pathCombo->lineEdit(), &QLineEdit::returnPressed, this, &FileBrowserWidget::onVisit);
    // Picking a path from the dropdown navigates immediately; "访问" is only
    // needed for a path typed into the edit line.
    connect(m_pathCombo, QOverload<int>::of(&QComboBox::activated),
            this, [this](int index) {
                if (index >= 0)
                    navigateTo(m_pathCombo->itemText(index));
            });
    connect(m_filterButton, &QPushButton::toggled, this, &FileBrowserWidget::onFilterToggled);
    connect(m_searchEdit, &QLineEdit::textChanged, m_filterTimer,
            QOverload<>::of(&QTimer::start));
    connect(m_filterTimer, &QTimer::timeout, this, &FileBrowserWidget::onFilterChanged);
    connect(m_extCombo, &CheckableComboBox::checkedItemsChanged,
            this, &FileBrowserWidget::onFilterChanged);
    connect(m_view, &QTableView::doubleClicked, this, &FileBrowserWidget::onDoubleClicked);
    connect(m_view, &QTableView::customContextMenuRequested,
            this, &FileBrowserWidget::onContextMenu);
    connect(m_view->horizontalHeader(), &QHeaderView::sectionClicked,
            this, &FileBrowserWidget::onHeaderClicked);
    connect(m_service, &client::FileService::remoteListed,
            this, &FileBrowserWidget::onRemoteListed);
    connect(m_service, &client::FileService::pathOperationDone,
            this, &FileBrowserWidget::onPathOperationDone);
}

void FileBrowserWidget::buildUi()
{
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 4, 4, 4);
    layout->setSpacing(3);

    // Navigation row: label + editable path + visit/home/up/filter buttons.
    auto* top = new QHBoxLayout();
    top->setContentsMargins(0, 0, 0, 0);
    m_pathCombo = new QComboBox(this);
    m_pathCombo->setEditable(true);
    m_pathCombo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    top->addWidget(new QLabel(QStringLiteral("路径："), this));
    top->addWidget(m_pathCombo, 1);

    auto* visitButton = new QPushButton(QStringLiteral("访问"), this);
    auto* homeButton = new QPushButton(QStringLiteral("家目录"), this);
    auto* upButton = new QPushButton(QStringLiteral("上一级"), this);
    m_filterButton = new QPushButton(QStringLiteral("筛选"), this);
    m_filterButton->setCheckable(true);
    m_filterButton->setChecked(false);
    top->addWidget(visitButton);
    top->addWidget(homeButton);
    top->addWidget(upButton);
    top->addWidget(m_filterButton);
    layout->addLayout(top);

    // Collapsible filter row: fuzzy name search + multi-select suffixes.
    m_filterWidget = new QWidget(this);
    auto* filterLayout = new QHBoxLayout(m_filterWidget);
    filterLayout->setContentsMargins(0, 2, 0, 2);
    filterLayout->addWidget(new QLabel(QStringLiteral("搜索："), m_filterWidget));
    m_searchEdit = new QLineEdit(m_filterWidget);
    m_searchEdit->setPlaceholderText(QStringLiteral("当前目录名称模糊搜索"));
    m_searchEdit->setClearButtonEnabled(true);
    filterLayout->addWidget(m_searchEdit, 1);
    m_extCombo = new CheckableComboBox(m_filterWidget);
    m_extCombo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    filterLayout->addWidget(m_extCombo, 1);
    auto* resetButton = new QPushButton(QStringLiteral("重置"), m_filterWidget);
    filterLayout->addWidget(resetButton);
    m_filterWidget->setVisible(false);
    layout->addWidget(m_filterWidget);

    m_filterTimer = new QTimer(this);
    m_filterTimer->setSingleShot(true);
    m_filterTimer->setInterval(200);

    // File table: icon column + name/time/type/size, same sizing policy as the
    // reference GUI (icon fixed 30, name stretch, rest fixed widths).
    m_model = new QStandardItemModel(0, 5, this);
    m_model->setHorizontalHeaderLabels({ QString(), QStringLiteral("文件名称"),
                                         QStringLiteral("最后修改时间"),
                                         QStringLiteral("类型"), QStringLiteral("大小") });
    m_view = new FileTableView(this, this);
    m_view->setModel(m_model);
    m_view->verticalHeader()->setVisible(false);
    m_view->verticalHeader()->setSectionResizeMode(QHeaderView::Fixed);
    m_view->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Fixed);
    m_view->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_view->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Interactive);
    m_view->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Interactive);
    m_view->horizontalHeader()->setSectionResizeMode(4, QHeaderView::Interactive);
    m_view->setColumnWidth(0, 30);
    m_view->setColumnWidth(1, 300);
    m_view->setColumnWidth(2, 170);
    m_view->setColumnWidth(3, 70);
    m_view->setColumnWidth(4, 90);
    m_view->horizontalHeader()->setSectionsClickable(true);
    m_view->horizontalHeader()->setSortIndicatorShown(true);
    m_view->horizontalHeader()->setSortIndicator(m_sortColumn, m_sortOrder);
    m_view->setContextMenuPolicy(Qt::CustomContextMenu);
    layout->addWidget(m_view, 1);

    connect(visitButton, &QPushButton::clicked, this, &FileBrowserWidget::onVisit);
    connect(homeButton, &QPushButton::clicked, this, &FileBrowserWidget::goHome);
    connect(upButton, &QPushButton::clicked, this, &FileBrowserWidget::goUp);
    connect(resetButton, &QPushButton::clicked, this, &FileBrowserWidget::onResetFilter);

    m_contextMenu = new QMenu(this);
    auto menuAction = [this](const QString& text, const QIcon& icon,
                             void (FileBrowserWidget::*slot)()) {
        QAction* action = m_contextMenu->addAction(text, this, slot);
        action->setIcon(icon);
        return action;
    };
    menuAction(QStringLiteral("新建文件夹"), MenuIcons::newFolder(),
               &FileBrowserWidget::onNewFolder);
    menuAction(QStringLiteral("重命名"), MenuIcons::rename(), &FileBrowserWidget::onRename);
    menuAction(QStringLiteral("删除"), MenuIcons::del(), &FileBrowserWidget::onDelete);
    m_contextMenu->addSeparator();
    menuAction(QStringLiteral("详细信息"), MenuIcons::detail(), &FileBrowserWidget::onDetails);
    menuAction(QStringLiteral("复制全路径"), MenuIcons::copyPath(),
               &FileBrowserWidget::onCopyFullPath);
    if (m_mode == Mode::Local)
        menuAction(QStringLiteral("在文件管理器中打开"), MenuIcons::openDir(),
                   &FileBrowserWidget::onOpenInExplorer);
    m_contextMenu->addSeparator();
    menuAction(QStringLiteral("SHA256 校验"), MenuIcons::sha256(), &FileBrowserWidget::onSha256);
    auto* compareAction = menuAction(QStringLiteral("粗校验比对"),
                                     MenuIcons::sha256(), &FileBrowserWidget::onRoughCompare);
    compareAction->setToolTip(QStringLiteral("按发起方当前设置的检验方式，比对双方文件"));
    menuAction(QStringLiteral("添加到压缩layer"), MenuIcons::compress(), &FileBrowserWidget::onCompress);
    auto* extractAction = menuAction(QStringLiteral("解压layer"), MenuIcons::extract(),
                                     &FileBrowserWidget::onExtract);
    extractAction->setToolTip(QStringLiteral("将选中的 .layer 归档解压到同级目录"));
    m_contextMenu->addSeparator();
    if (m_mode == Mode::Local)
        menuAction(QStringLiteral("上传到远端"), MenuIcons::upload(),
                   &FileBrowserWidget::onUpload);
    else
        menuAction(QStringLiteral("下载到本地"), MenuIcons::download(),
                   &FileBrowserWidget::onDownload);
}

void FileBrowserWidget::fillPathRoots()
{
    // Same starting points as relayFile's ExplorerControl::fillLocalRoots():
    // the home directory plus every drive (QDir::drives() includes mapped
    // network drives). These are the only entries in the dropdown — visited
    // paths are typed/pasted in, not accumulated into the list.
    m_pathCombo->clear();
    m_pathCombo->addItems(core::localPathRoots());
    goHome();
}

void FileBrowserWidget::setPeerId(const QString& peerId)
{
    if (m_peerId == peerId)
        return;
    m_peerId = peerId;
    if (m_mode == Mode::Remote) {
        // Discard the previous peer's roots until the new peer reports its own.
        m_pathCombo->clear();
        if (!peerId.isEmpty())
            m_service->requestRemoteRoots(peerId);
        refresh();
    }
}

void FileBrowserWidget::navigateTo(const QString& path)
{
    m_currentPath = path.trimmed();
    if (m_currentPath.isEmpty() && m_mode == Mode::Local)
        m_currentPath = QDir::homePath();
    m_pathCombo->setEditText(m_currentPath);

    if (m_mode == Mode::Local) {
        QString error;
        // Filtering is purely local now; the cached full listing is the only
        // data source for the filter row.
        const QList<core::FileEntry> entries =
            client::FileService::listLocal(m_currentPath, {}, &error);
        if (!error.isEmpty()) {
            m_allEntries.clear();
            rebuildView();
            emit statusMessage(error);
            return;
        }
        cacheEntries(entries);
    } else {
        if (m_peerId.isEmpty()) {
            m_allEntries.clear();
            rebuildView();
            emit statusMessage(QStringLiteral("请先在连接面板选择通信对象"));
            return;
        }
        m_service->listRemote(m_peerId, m_currentPath);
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
    if (m_currentPath.isEmpty() || core::isRootPath(m_currentPath))
        return; // Already at a root ("/", "D:/", "//server/share"): stay put.
    // Pure string manipulation: a remote Windows path ("C:/Users/xxx") must
    // not be reinterpreted through the local QDir on a Linux client, and a
    // parent is never a fallback to another drive or to the home directory.
    const QString parent = core::parentPathPart(m_currentPath);
    if (!parent.isEmpty())
        navigateTo(parent);
}

void FileBrowserWidget::clear()
{
    // Clear peer first: any list response still in flight will then be
    // rejected by onRemoteListed's peer/path guard instead of repopulating us.
    m_peerId.clear();
    m_currentPath.clear();
    m_allEntries.clear();
    m_filterName.clear();
    m_filterExts.clear();
    if (m_mode == Mode::Remote)
        m_pathCombo->clear();
    m_pathCombo->clearEditText();
    m_searchEdit->clear();
    m_extCombo->setCheckedItems({});
    rebuildView();
}

void FileBrowserWidget::onVisit()
{
    navigateTo(m_pathCombo->currentText());
}

void FileBrowserWidget::onFilterToggled(bool checked)
{
    m_filterWidget->setVisible(checked);
    if (checked)
        m_searchEdit->setFocus();
}

void FileBrowserWidget::onFilterChanged()
{
    if (!m_filterWidget->isVisible())
        return;
    m_filterName = m_searchEdit->text().trimmed();
    m_filterExts = m_extCombo->checkedItems();
    rebuildView();
}

void FileBrowserWidget::onResetFilter()
{
    m_searchEdit->clear();
    m_extCombo->setCheckedItems({});
    m_filterName.clear();
    m_filterExts.clear();
    rebuildView();
}

void FileBrowserWidget::onHeaderClicked(int logicalIndex)
{
    if (logicalIndex <= 0)
        return; // icon column is not sortable
    if (logicalIndex == m_sortColumn)
        m_sortOrder = (m_sortOrder == Qt::AscendingOrder) ? Qt::DescendingOrder
                                                          : Qt::AscendingOrder;
    else {
        m_sortColumn = logicalIndex;
        // Time and size start descending (newest/biggest first), like a file
        // manager; name and type start ascending.
        m_sortOrder = (logicalIndex == 2 || logicalIndex == 4) ? Qt::DescendingOrder
                                                               : Qt::AscendingOrder;
    }
    m_updatingView = true;
    m_view->horizontalHeader()->setSortIndicator(m_sortColumn, m_sortOrder);
    m_updatingView = false;
    rebuildView();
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
    // Preserve a multi-row selection: only select the clicked row when it is
    // not already part of the selection. Otherwise right-clicking one of
    // several selected files would collapse the selection to that single row
    // and upload/download would act on just one file.
    const QModelIndex index = m_view->indexAt(point);
    if (index.isValid() && !m_view->selectionModel()->isSelected(index))
        m_view->selectRow(index.row());
    m_contextMenu->exec(m_view->viewport()->mapToGlobal(point));
}

void FileBrowserWidget::onNewFolder()
{
    bool ok = false;
    const QString name = getWideText(this, QStringLiteral("新建文件夹"),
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
    const QString name = getWideText(this, QStringLiteral("重命名"),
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

void FileBrowserWidget::onCopyFullPath()
{
    const QList<core::TransferEntry> selected = selectedTransferEntries();
    if (selected.isEmpty())
        return;
    QStringList paths;
    for (const core::TransferEntry& entry : selected)
        paths << entry.sourcePath;
    QApplication::clipboard()->setText(paths.join(QLatin1Char('\n')));
    emit statusMessage(paths.size() == 1
                           ? QStringLiteral("已复制路径：%1").arg(paths.first())
                           : QStringLiteral("已复制 %1 个路径").arg(paths.size()));
}

void FileBrowserWidget::onOpenInExplorer()
{
    if (m_mode != Mode::Local)
        return;
    QString target = m_currentPath;
    const QModelIndexList rows = m_view->selectionModel()->selectedRows();
    if (rows.size() == 1) {
        const core::FileEntry entry = entryAtRow(rows.first().row());
        if (entry.isDir)
            target = fullPath(entry.name);
    }
    if (target.isEmpty())
        target = QDir::homePath();

    const QFileInfo info(target);
    if (!info.isDir()
        || !QDesktopServices::openUrl(QUrl::fromLocalFile(info.absoluteFilePath()))) {
        emit statusMessage(QStringLiteral("无法打开目录：%1").arg(target));
    }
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
    emit taskRequested(core::TaskKind::Sha256, fullPath(entry.name), {}, peer);
}

void FileBrowserWidget::onRoughCompare()
{
    const int row = selectedRow();
    if (row < 0)
        return;
    const core::FileEntry entry = entryAtRow(row);
    if (entry.name.isEmpty() || entry.isDir) {
        emit statusMessage(QStringLiteral("粗校验比对请选择文件"));
        return;
    }
    if (m_mode == Mode::Remote && m_peerId.isEmpty()) {
        emit statusMessage(QStringLiteral("请先选择通信对象"));
        return;
    }
    emit roughCompareRequested(fullPath(entry.name), entry.size);
}

void FileBrowserWidget::onCompress()
{
    // Collect every selected item (files and folders may be mixed). Each full
    // path is passed to the worker so each becomes a top-level archive entry.
    const QList<core::TransferEntry> selected = selectedTransferEntries();
    if (selected.isEmpty())
        return;
    const QString peer = m_mode == Mode::Local ? QString() : m_peerId;
    if (m_mode == Mode::Remote && peer.isEmpty()) {
        emit statusMessage(QStringLiteral("请先选择通信对象"));
        return;
    }

    // Default archive name comes from the right-clicked (first selected) item's
    // file name. The user may override it in the wide input dialog. Any .layer
    // suffix is stripped below since we always append our own.
    const QString defaultName = selected.first().relativePath;
    bool ok = false;
    const QString typed = getWideText(this, QStringLiteral("添加到压缩layer"),
                                      QStringLiteral("压缩包名称（不含 .layer 后缀）："),
                                      QLineEdit::Normal, defaultName, &ok);
    if (!ok)
        return;
    QString archiveName = typed.trimmed();
    if (archiveName.isEmpty()) {
        emit statusMessage(QStringLiteral("压缩包名称不能为空"));
        return;
    }
    if (archiveName.contains(QLatin1Char('/')) || archiveName.contains(QLatin1Char('\\'))
        || archiveName == QStringLiteral(".") || archiveName == QStringLiteral("..")) {
        emit statusMessage(QStringLiteral("压缩包名称不能包含路径分隔符"));
        return;
    }
    // Silently drop an entered .layer suffix; we always append our own.
    if (core::isLayerArchive(archiveName))
        archiveName.chop(static_cast<qsizetype>(QLatin1String(core::kLayerSuffix).size()));

    QStringList sources;
    for (const core::TransferEntry& entry : selected)
        sources.append(entry.sourcePath);

    // The archive is written into the currently browsed directory.
    const QString archivePath = fullPath(archiveName + QLatin1String(core::kLayerSuffix));

    QJsonObject options;
    options.insert(QStringLiteral("name"), archiveName);
    QJsonArray sourceArray;
    for (const QString& source : sources)
        sourceArray.append(source);
    options.insert(QStringLiteral("sources"), sourceArray);
    const QString optionsJson = QString::fromUtf8(
        QJsonDocument(options).toJson(QJsonDocument::Compact));

    emit taskRequested(core::TaskKind::CompressDir, archivePath, optionsJson, peer);
}

void FileBrowserWidget::onExtract()
{
    const int row = selectedRow();
    if (row < 0)
        return;
    const core::FileEntry entry = entryAtRow(row);
    if (entry.isDir || !core::isLayerArchive(entry.name)) {
        emit statusMessage(QStringLiteral("解压请选择 .layer 归档文件"));
        return;
    }
    const QString peer = m_mode == Mode::Local ? QString() : m_peerId;
    if (m_mode == Mode::Remote && peer.isEmpty()) {
        emit statusMessage(QStringLiteral("请先选择通信对象"));
        return;
    }

    // Default target directory is the layer file name without its suffix.
    const QString defaultName = QFileInfo(entry.name).completeBaseName();
    bool ok = false;
    const QString typed = getWideText(this, QStringLiteral("解压layer"),
                                      QStringLiteral("解压后的目录名称："),
                                      QLineEdit::Normal, defaultName, &ok);
    if (!ok)
        return;
    const QString targetName = typed.trimmed();
    if (targetName.isEmpty()) {
        emit statusMessage(QStringLiteral("解压目录名称不能为空"));
        return;
    }
    if (targetName.contains(QLatin1Char('/')) || targetName.contains(QLatin1Char('\\'))
        || targetName == QStringLiteral(".") || targetName == QStringLiteral("..")) {
        emit statusMessage(QStringLiteral("解压目录名称不能包含路径分隔符"));
        return;
    }

    QJsonObject options;
    options.insert(QStringLiteral("name"), targetName);
    const QString optionsJson = QString::fromUtf8(
        QJsonDocument(options).toJson(QJsonDocument::Compact));

    emit taskRequested(core::TaskKind::ExtractLayer, fullPath(entry.name), optionsJson, peer);
}

void FileBrowserWidget::onRemoteListed(const QString& peerId, const QString& path, bool ok,
                                       const QString& error,
                                       const QList<core::FileEntry>& entries,
                                       const QString& resolvedPath)
{
    if (m_mode != Mode::Remote || peerId != m_peerId || path != m_currentPath)
        return;
    if (!ok) {
        m_allEntries.clear();
        rebuildView();
        emit statusMessage(error);
        return;
    }
    // The peer echoes our request path so the response can be matched; the
    // resolved path fills the address bar (empty request == peer's home).
    if (!resolvedPath.isEmpty() && resolvedPath != m_currentPath) {
        m_currentPath = resolvedPath;
        m_pathCombo->setEditText(resolvedPath);
    }
    // Older peers do not answer ROOTS_REQ; at least offer their home path.
    if (m_pathCombo->count() == 0 && !resolvedPath.isEmpty())
        m_pathCombo->addItem(resolvedPath);
    cacheEntries(entries);
}

void FileBrowserWidget::onRemoteRootsReceived(const QString& peerId, const QStringList& roots)
{
    if (m_mode != Mode::Remote || peerId != m_peerId)
        return;
    const QString typed = m_pathCombo->currentText();
    m_pathCombo->clear();
    m_pathCombo->addItems(roots);
    m_pathCombo->setEditText(typed.isEmpty() ? m_currentPath : typed);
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

void FileBrowserWidget::cacheEntries(const QList<core::FileEntry>& entries)
{
    m_allEntries = entries;
    updateExtensionOptions();
    rebuildView();
}

void FileBrowserWidget::updateExtensionOptions()
{
    QStringList exts;
    bool hasNoExt = false;
    for (const core::FileEntry& entry : m_allEntries) {
        if (entry.isDir)
            continue;
        const QString ext = QFileInfo(entry.name).suffix().toLower();
        if (ext.isEmpty())
            hasNoExt = true;
        else if (!exts.contains(ext))
            exts.append(ext);
    }
    exts.sort();
    if (hasNoExt)
        exts.prepend(QStringLiteral("(无后缀)"));
    // setOptions preserves the check state of identically named entries.
    m_extCombo->setOptions(exts);
    m_filterExts = m_extCombo->checkedItems();
}

static bool lessEntry(const core::FileEntry& lhs, const core::FileEntry& rhs, int column)
{
    // Directories/files are split into separate groups by rebuildView(), so a
    // simple per-column comparison with a name tie-break is enough.
    switch (column) {
    case 2:
        if (lhs.modifiedMs != rhs.modifiedMs)
            return lhs.modifiedMs < rhs.modifiedMs;
        break;
    case 3:
        if (lhs.isDir != rhs.isDir)
            return lhs.isDir;
        break;
    case 4:
        if (lhs.size != rhs.size)
            return lhs.size < rhs.size;
        break;
    case 1:
    default:
        break;
    }
    return lhs.name.toLower() < rhs.name.toLower();
}

void FileBrowserWidget::rebuildView()
{
    if (m_updatingView)
        return;

    // Filter locally over the cached listing; directories stay on top.
    QList<const core::FileEntry*> dirs;
    QList<const core::FileEntry*> files;
    for (const core::FileEntry& entry : m_allEntries) {
        if (!m_filterName.isEmpty()
            && !entry.name.contains(m_filterName, Qt::CaseInsensitive))
            continue;
        if (!m_filterExts.isEmpty()) {
            if (entry.isDir)
                continue;
            const QString rawExt = QFileInfo(entry.name).suffix().toLower();
            const QString key = rawExt.isEmpty() ? QStringLiteral("(无后缀)") : rawExt;
            if (!m_filterExts.contains(key))
                continue;
        }
        (entry.isDir ? dirs : files).append(&entry);
    }

    auto sortGroup = [this](QList<const core::FileEntry*>& group) {
        std::stable_sort(group.begin(), group.end(),
                         [this](const core::FileEntry* a, const core::FileEntry* b) {
                             return lessEntry(*a, *b, m_sortColumn);
                         });
        if (m_sortOrder == Qt::DescendingOrder)
            std::reverse(group.begin(), group.end());
    };
    sortGroup(dirs);
    sortGroup(files);

    m_updatingView = true;
    m_model->removeRows(0, m_model->rowCount());

    auto appendOne = [this](const core::FileEntry* entry) {
        auto* iconItem = new QStandardItem();
        iconItem->setIcon(entryIcon(entry->isDir));
        iconItem->setTextAlignment(Qt::AlignHCenter | Qt::AlignVCenter);

        auto* nameItem = new QStandardItem(entry->name);
        nameItem->setData(entry->size, Qt::UserRole + 1);
        nameItem->setData(entry->isDir, Qt::UserRole + 2);
        nameItem->setData(entry->modifiedMs, Qt::UserRole + 3);

        auto* timeItem = new QStandardItem(
            entry->modifiedMs > 0
                ? QDateTime::fromMSecsSinceEpoch(entry->modifiedMs)
                      .toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"))
                : QStringLiteral("—"));
        auto* typeItem = new QStandardItem(entry->isDir ? QStringLiteral("Dir")
                                                       : QStringLiteral("File"));
        auto* sizeItem = new QStandardItem(entry->isDir ? QStringLiteral("—")
                                                       : formatSize(entry->size));
        for (QStandardItem* item : { iconItem, nameItem, timeItem, typeItem, sizeItem })
            item->setEditable(false);
        m_model->appendRow({ iconItem, nameItem, timeItem, typeItem, sizeItem });
    };
    for (const core::FileEntry* entry : dirs)
        appendOne(entry);
    for (const core::FileEntry* entry : files)
        appendOne(entry);

    m_view->horizontalHeader()->setSortIndicator(m_sortColumn, m_sortOrder);
    m_updatingView = false;
}

QString FileBrowserWidget::fullPath(const QString& name) const
{
    if (name.isEmpty())
        return m_currentPath;
    // Mixed Windows/POSIX paths must stay opaque: never reinterpret a remote
    // path through the local QDir, only append the entry name with '/'.
    const QString base = m_currentPath;
    if (base.isEmpty())
        return name;
    return base.endsWith(QChar('/')) || base.endsWith(QChar('\\'))
            ? base + name
            : base + QStringLiteral("/") + name;
}

int FileBrowserWidget::selectedRow() const
{
    const QModelIndexList rows = m_view->selectionModel()->selectedRows();
    return rows.isEmpty() ? -1 : rows.first().row();
}

core::FileEntry FileBrowserWidget::entryAtRow(int row) const
{
    QStandardItem* item = m_model->item(row, 1); // column 0 is the icon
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
        result.append({ fullPath(entry.name), entry.name, entry.isDir, entry.size, {}, {},
                        entry.permissions });
    }
    return result;
}

} // namespace relayer::gui
