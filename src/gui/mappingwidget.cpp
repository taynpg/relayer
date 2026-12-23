#include "mappingwidget.h"

#include "MenuIcons.h"
#include "config_path.h"
#include "inputdialoghelper.h"
#include "platform.h"

#include <QAbstractItemView>
#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QIcon>
#include <QDesktopServices>
#include <QDir>
#include <QDragEnterEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QFile>
#include <QFileInfo>
#include <QFrame>
#include <QHash>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLineEdit>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QListWidget>
#include <QListWidgetItem>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QPushButton>
#include <QSaveFile>
#include <QSet>
#include <QSizePolicy>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <functional>
#include <memory>

namespace relayer::gui {
namespace {

// Same MIME type the file browsers put on their drags; shared by literal to
// avoid a cross-module dependency.
constexpr char kMappingDragMime[] = "application/x-relayer-files";

// One click on several rows must produce one progress window, not one window
// per row. A transfer carries a single destination, so rows are merged by
// (peer, destination) before starting; relayFile does the same at the task
// window boundary. Rows pointing elsewhere still get their own window.
struct TransferGroup {
    QString peer;
    QString targetDir;
    QList<TransferEntry> entries;
    QSet<QString> relativePaths;
    QStringList labels;
};

QString groupKey(const QString& peer, const QString& targetDir)
{
    return peer + QStringLiteral("\x1f") + targetDir;
}

void appendUnique(TransferGroup& group, const QList<TransferEntry>& entries)
{
    for (const TransferEntry& entry : entries) {
        if (group.relativePaths.contains(entry.relativePath))
            continue;
        group.relativePaths.insert(entry.relativePath);
        group.entries.append(entry);
    }
}

int groupFor(QList<TransferGroup>& groups, QHash<QString, int>& index,
             const QString& peer, const QString& targetDir)
{
    const QString key = groupKey(peer, targetDir);
    const int existing = index.value(key, -1);
    if (existing >= 0)
        return existing;
    TransferGroup group;
    group.peer = peer;
    group.targetDir = targetDir;
    const int added = groups.size();
    groups.append(group);
    index.insert(key, added);
    return added;
}

// One progress window per peer, even when the selected rows point at different
// directories. Groups with different roots (no common parent) stay separate.
void mergeGroupsByPeer(QList<TransferGroup>& groups)
{
    QHash<QString, QList<int>> byPeer;
    for (int i = 0; i < groups.size(); ++i)
        byPeer[groups.at(i).peer].append(i);

    QList<TransferGroup> merged;
    for (auto it = byPeer.constBegin(); it != byPeer.constEnd(); ++it) {
        const QList<int>& indices = it.value();
        if (indices.size() == 1) {
            merged.append(groups.at(indices.first()));
            continue;
        }
        QStringList dirs;
        dirs.reserve(indices.size());
        for (int index : indices)
            dirs.append(groups.at(index).targetDir);
        const QString parent = core::commonParentDir(dirs);
        if (parent.isEmpty()) {
            for (int index : indices)
                merged.append(groups.at(index));
            continue;
        }

        TransferGroup group;
        group.peer = it.key();
        group.targetDir = parent;
        for (int index : indices) {
            const TransferGroup& source = groups.at(index);
            const QString sub = QDir(parent).relativeFilePath(source.targetDir);
            for (const TransferEntry& entry : source.entries) {
                TransferEntry moved = entry;
                if (sub != QStringLiteral("."))
                    moved.relativePath = sub + QStringLiteral("/") + entry.relativePath;
                if (group.relativePaths.contains(moved.relativePath))
                    continue;
                group.relativePaths.insert(moved.relativePath);
                group.entries.append(moved);
            }
            group.labels.append(source.labels);
        }
        merged.append(group);
    }
    groups = merged;
}

// Table that accepts drops from the sibling file browsers. The actual row
// filling is delegated back to MappingWidget, which knows the column layout.
class MappingTable : public QTableWidget
{
    Q_OBJECT

public:
    explicit MappingTable(QWidget* parent = nullptr) : QTableWidget(parent)
    {
        setAcceptDrops(true);
        setSelectionBehavior(QAbstractItemView::SelectRows);
        setSelectionMode(QAbstractItemView::ExtendedSelection);
        setEditTriggers(QAbstractItemView::DoubleClicked
                        | QAbstractItemView::EditKeyPressed);
        setContextMenuPolicy(Qt::CustomContextMenu);
    }

signals:
    void filesDropped(int row, int column, const QMimeData* mime);

protected:
    void dragEnterEvent(QDragEnterEvent* event) override
    {
        if (event->mimeData()->hasFormat(QString::fromLatin1(kMappingDragMime)))
            event->acceptProposedAction();
        else
            QTableWidget::dragEnterEvent(event);
    }

    void dragMoveEvent(QDragMoveEvent* event) override
    {
        if (event->mimeData()->hasFormat(QString::fromLatin1(kMappingDragMime)))
            event->acceptProposedAction();
        else
            QTableWidget::dragMoveEvent(event);
    }

    void dropEvent(QDropEvent* event) override
    {
        if (!event->mimeData()->hasFormat(QString::fromLatin1(kMappingDragMime))) {
            QTableWidget::dropEvent(event);
            return;
        }
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        const QPoint pos = event->position().toPoint();
#else
        const QPoint pos = event->pos();
#endif
        const int row = rowAt(pos.y());
        // Columns can be reordered by the user; convert the visual position to
        // the logical column before treating it as 本地目录 / 远端目录.
        const int visual = horizontalHeader()->visualIndexAt(pos.x());
        const int column = horizontalHeader()->logicalIndex(visual);
        emit filesDropped(row, column, event->mimeData());
        event->acceptProposedAction();
    }
};

QJsonArray entriesToJson(const QList<MappingEntry>& entries)
{
    QJsonArray array;
    for (const MappingEntry& entry : entries) {
        QJsonObject object;
        object.insert(QStringLiteral("name"), entry.name);
        object.insert(QStringLiteral("type"), entry.type);
        object.insert(QStringLiteral("tags"), entry.tags);
        object.insert(QStringLiteral("localPath"), entry.localPath);
        object.insert(QStringLiteral("remotePath"), entry.remotePath);
        object.insert(QStringLiteral("remoteId"), entry.remoteId);
        array.append(object);
    }
    return array;
}

QList<MappingEntry> entriesFromJson(const QJsonArray& array)
{
    QList<MappingEntry> entries;
    for (const QJsonValue& value : array) {
        const QJsonObject object = value.toObject();
        MappingEntry entry;
        entry.name = object.value(QStringLiteral("name")).toString();
        entry.type = object.value(QStringLiteral("type")).toString();
        entry.tags = object.value(QStringLiteral("tags")).toString();
        entry.localPath = object.value(QStringLiteral("localPath")).toString();
        entry.remotePath = object.value(QStringLiteral("remotePath")).toString();
        entry.remoteId = object.value(QStringLiteral("remoteId")).toString();
        entries.append(entry);
    }
    return entries;
}

bool readMappingFile(QJsonObject* document, QString* error)
{
    QFile file(core::mappingFilePath());
    if (!file.exists())
        return false;
    if (!file.open(QIODevice::ReadOnly)) {
        if (error)
            *error = file.errorString();
        return false;
    }
    QJsonParseError parseError {};
    const QJsonDocument parsed = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !parsed.isObject()) {
        if (error)
            *error = parseError.errorString();
        return false;
    }
    *document = parsed.object();
    return true;
}

bool writeMappingFile(const QJsonObject& document, QString* error)
{
    QSaveFile file(core::mappingFilePath());
    if (!file.open(QIODevice::WriteOnly)) {
        if (error)
            *error = file.errorString();
        return false;
    }
    file.write(QJsonDocument(document).toJson(QJsonDocument::Indented));
    if (!file.commit()) {
        if (error)
            *error = file.errorString();
        return false;
    }
    return true;
}

// Serialises a remote directory tree by walking it one directory at a time,
// so concurrent ListDir responses cannot be confused with each other.
class RemoteExpander : public QObject
{
    Q_OBJECT

public:
    RemoteExpander(client::FileService* service, QString peerId, QString remoteRoot,
                   QString localRootName, QObject* parent = nullptr)
        : QObject(parent), m_service(service), m_peerId(std::move(peerId))
    {
        m_queue.append({ std::move(remoteRoot), std::move(localRootName) });
        connect(service, &client::FileService::remoteListed, this,
                &RemoteExpander::onListed);
    }

    void start() { next(); }

signals:
    void finished(const QList<TransferEntry>& entries, const QString& error);

private:
    void next()
    {
        if (m_queue.isEmpty()) {
            emit finished(m_entries, {});
            deleteLater();
            return;
        }
        const Pending pending = m_queue.takeFirst();
        m_currentPath = pending.path;
        m_currentPrefix = pending.prefix;
        m_service->listRemote(m_peerId, pending.path);
    }

    void onListed(const QString& peerId, const QString& path, bool ok,
                  const QString& error, const QList<FileEntry>& entries)
    {
        if (peerId != m_peerId || path != m_currentPath)
            return;
        if (!ok) {
            emit finished({}, error);
            deleteLater();
            return;
        }
        for (const FileEntry& entry : entries) {
            const QString childPath = core::joinPath(m_currentPath, entry.name);
            const QString relative = m_currentPrefix.isEmpty()
                    ? entry.name
                    : m_currentPrefix + QStringLiteral("/") + entry.name;
            m_entries.append({ childPath, relative, entry.isDir, entry.size, {}, {},
                               entry.permissions });
            if (entry.isDir)
                m_queue.append({ childPath, relative });
        }
        next();
    }

    struct Pending {
        QString path;
        QString prefix;
    };

    client::FileService* m_service;
    QString m_peerId;
    QString m_currentPath;
    QString m_currentPrefix;
    QList<Pending> m_queue;
    QList<TransferEntry> m_entries;
};

} // namespace

MappingWidget::MappingWidget(client::FileService* service, QWidget* parent)
    : QWidget(parent), m_service(service)
{
    auto* root = new QVBoxLayout(this);

    // Header row follows relayFile's ComparisonControl.ui: config combo,
    // load/new/copy/delete/save, then a search-replace pair on the right.
    auto* profileRow = new QHBoxLayout();
    m_profileCombo = new QComboBox(this);
    profileRow->addWidget(m_profileCombo, 1);
    auto* loadButton = new QPushButton(QStringLiteral("加载"), this);
    auto* addProfileButton = new QPushButton(QStringLiteral("新增"), this);
    auto* duplicateButton = new QPushButton(QStringLiteral("复制"), this);
    auto* deleteProfileButton = new QPushButton(QStringLiteral("删除"), this);
    m_saveButton = new QPushButton(QStringLiteral("保存"), this);
    profileRow->addWidget(loadButton);
    profileRow->addWidget(addProfileButton);
    profileRow->addWidget(duplicateButton);
    profileRow->addWidget(deleteProfileButton);
    profileRow->addWidget(m_saveButton);
    profileRow->addStretch(1);
    m_replaceFrom = new QLineEdit(this);
    m_replaceFrom->setFixedWidth(90);
    m_replaceFrom->setPlaceholderText(QStringLiteral("查找"));
    m_replaceTo = new QLineEdit(this);
    m_replaceTo->setFixedWidth(90);
    m_replaceTo->setPlaceholderText(QStringLiteral("替换为"));
    auto* replaceButton = new QPushButton(QStringLiteral("搜索替换"), this);
    profileRow->addWidget(m_replaceFrom);
    profileRow->addWidget(m_replaceTo);
    profileRow->addWidget(replaceButton);
    root->addLayout(profileRow);

    auto* body = new QHBoxLayout();
    // Frameless checkable QListWidget for the mark filter; slightly wider than
    // the original 80 px so longer tag names are not cut off.
    m_tagList = new QListWidget(this);
    m_tagList->setFrameShape(QFrame::NoFrame);
    m_tagList->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);
    m_tagList->setFixedWidth(110);
    m_tagList->setContextMenuPolicy(Qt::CustomContextMenu);
    body->addWidget(m_tagList);

    auto* dropTable = new MappingTable(this);
    m_table = dropTable;
    m_table->setColumnCount(6);
    m_table->setHorizontalHeaderLabels({ QStringLiteral("文件名"), QStringLiteral("类型"),
                                         QStringLiteral("标记"), QStringLiteral("本地目录"),
                                         QStringLiteral("远端目录"), QStringLiteral("远端ID") });
    m_table->verticalHeader()->setVisible(false);
    // Both column order and column width are user-draggable. Directory columns
    // stretch so no horizontal scroll bar appears.
    m_table->setColumnWidth(0, 200);   // 文件名
    m_table->setColumnWidth(1, 50);    // 类型
    m_table->setColumnWidth(2, 80);    // 标记
    m_table->setColumnWidth(5, 110);   // 远端ID
    auto* header = m_table->horizontalHeader();
    header->setSectionsMovable(true);
    header->setSectionResizeMode(0, QHeaderView::Interactive);
    header->setSectionResizeMode(1, QHeaderView::Interactive);
    header->setSectionResizeMode(2, QHeaderView::Interactive);
    header->setSectionResizeMode(5, QHeaderView::Interactive);
    header->setSectionResizeMode(3, QHeaderView::Stretch); // 本地目录
    header->setSectionResizeMode(4, QHeaderView::Stretch); // 远端目录
    body->addWidget(m_table, 1);
    root->addLayout(body, 1);

    auto* actionRow = new QHBoxLayout();
    auto* addRowButton = new QPushButton(QStringLiteral("添加行"), this);
    auto* removeRowButton = new QPushButton(QStringLiteral("删除行"), this);
    // Same two commands as the tag list's context menu, now one click away.
    // The tooltip makes it explicit that they act on the left-hand tags, not
    // on the table's row selection.
    auto* selectAllTagsButton = new QPushButton(
        MenuIcons::selectAll(), QStringLiteral("全选"), this);
    selectAllTagsButton->setToolTip(QStringLiteral("勾选左侧全部分类标记（显示全部）"));
    auto* unselectAllTagsButton = new QPushButton(
        MenuIcons::unselectAll(), QStringLiteral("取消全选"), this);
    unselectAllTagsButton->setToolTip(QStringLiteral("取消勾选左侧全部分类标记"));
    auto* uploadButton = new QPushButton(QStringLiteral("上传所选"), this);
    auto* downloadButton = new QPushButton(QStringLiteral("下载所选"), this);
    actionRow->addWidget(addRowButton);
    actionRow->addWidget(removeRowButton);
    actionRow->addWidget(selectAllTagsButton);
    actionRow->addWidget(unselectAllTagsButton);
    actionRow->addStretch(1);
    actionRow->addWidget(uploadButton);
    actionRow->addWidget(downloadButton);
    root->addLayout(actionRow);

    connect(m_profileCombo, &QComboBox::currentTextChanged,
            this, &MappingWidget::onProfileChanged);
    connect(loadButton, &QPushButton::clicked, this, [this] { loadTable(); });
    connect(addProfileButton, &QPushButton::clicked, this, &MappingWidget::addProfile);
    connect(duplicateButton, &QPushButton::clicked, this, &MappingWidget::duplicateProfile);
    connect(deleteProfileButton, &QPushButton::clicked, this, &MappingWidget::removeProfile);
    connect(m_saveButton, &QPushButton::clicked, this, &MappingWidget::saveProfile);
    connect(replaceButton, &QPushButton::clicked, this, &MappingWidget::replaceInPaths);
    connect(m_tagList, &QListWidget::itemChanged,
            this, &MappingWidget::onTagToggled);
    connect(m_tagList, &QListWidget::itemDoubleClicked, this,
            [](QListWidgetItem* item) {
                if (item)
                    item->setCheckState(item->checkState() == Qt::Checked
                                            ? Qt::Unchecked : Qt::Checked);
            });
    connect(m_tagList, &QListWidget::customContextMenuRequested,
            this, &MappingWidget::onTagContextMenu);
    connect(addRowButton, &QPushButton::clicked, this, &MappingWidget::addRow);
    connect(removeRowButton, &QPushButton::clicked, this, &MappingWidget::removeRow);
    connect(selectAllTagsButton, &QPushButton::clicked, this,
            [this] { setAllTagsChecked(Qt::Checked); });
    connect(unselectAllTagsButton, &QPushButton::clicked, this,
            [this] { setAllTagsChecked(Qt::Unchecked); });
    connect(uploadButton, &QPushButton::clicked, this, &MappingWidget::uploadSelected);
    connect(downloadButton, &QPushButton::clicked, this, &MappingWidget::downloadSelected);
    connect(m_table, &QTableWidget::cellChanged, this, &MappingWidget::onCellChanged);
    connect(m_table, &QTableWidget::customContextMenuRequested,
            this, &MappingWidget::onTableContextMenu);
    connect(dropTable, &MappingTable::filesDropped,
            this, &MappingWidget::fillDroppedEntries);

    loadProfiles();
}

void MappingWidget::loadProfiles()
{
    QJsonObject document;
    QString error;
    if (!readMappingFile(&document, &error)) {
        if (!error.isEmpty()) {
            // Keep the user's broken file instead of silently replacing it.
            const QString path = core::mappingFilePath();
            QFile::rename(path, path + QStringLiteral(".bad"));
            emit statusMessage(QStringLiteral("对照配置 JSON 解析失败，原文件已另存为 mappings.json.bad：%1")
                                   .arg(error));
        }
        // No mappings.json: start from the built-in default profile and let
        // writeProfiles() create the file. No legacy INI import by design
        // (no compatibility work before v1.0).
    }

    m_profiles.clear();
    m_profileEntries.clear();
    const QJsonArray profiles = document.value(QStringLiteral("profiles")).toArray();
    for (const QJsonValue& value : profiles) {
        const QJsonObject profile = value.toObject();
        const QString name = profile.value(QStringLiteral("name")).toString();
        if (name.isEmpty() || m_profiles.contains(name))
            continue;
        m_profiles.append(name);
        m_profileEntries.insert(name, entriesFromJson(
                                         profile.value(QStringLiteral("entries")).toArray()));
    }
    if (m_profiles.isEmpty()) {
        m_profiles << QStringLiteral("默认");
        m_profileEntries.insert(m_profiles.first(), {});
    }
    m_currentProfile = document.value(QStringLiteral("current")).toString();
    if (!m_profiles.contains(m_currentProfile))
        m_currentProfile = m_profiles.first();
    if (!QFile::exists(core::mappingFilePath()))
        writeProfiles();
    reloadProfileCombo();
    loadTable();
}

void MappingWidget::writeProfiles()
{
    QJsonArray profiles;
    for (const QString& name : m_profiles) {
        QJsonObject profile;
        profile.insert(QStringLiteral("name"), name);
        profile.insert(QStringLiteral("entries"),
                       entriesToJson(m_profileEntries.value(name)));
        profiles.append(profile);
    }
    QJsonObject document;
    document.insert(QStringLiteral("version"), 1);
    document.insert(QStringLiteral("current"), m_currentProfile);
    document.insert(QStringLiteral("profiles"), profiles);
    QString error;
    if (!writeMappingFile(document, &error))
        emit statusMessage(QStringLiteral("对照配置保存失败：%1").arg(error));
}

void MappingWidget::reloadProfileCombo(const QString& keep)
{
    const QString selected = keep.isEmpty() ? m_currentProfile : keep;
    m_profileCombo->blockSignals(true);
    m_profileCombo->clear();
    m_profileCombo->addItems(m_profiles);
    m_profileCombo->setCurrentText(selected);
    m_profileCombo->blockSignals(false);
}

void MappingWidget::onProfileChanged()
{
    const QString next = m_profileCombo->currentText();
    if (next.isEmpty() || next == m_currentProfile)
        return;
    if (m_dirty) {
        const int answer = QMessageBox::question(
            this, QStringLiteral("未保存的修改"),
            QStringLiteral("当前配置有未保存的修改，是否保存？"),
            QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel);
        if (answer == QMessageBox::Cancel) {
            reloadProfileCombo();
            return;
        }
        if (answer == QMessageBox::Save)
            saveProfile();
    }
    m_currentProfile = next;
    m_dirty = false;
    writeProfiles();
    loadTable();
}

void MappingWidget::saveProfile()
{
    const QList<MappingEntry> entries = tableEntries();
    m_profileEntries.insert(m_currentProfile, entries);
    m_dirty = false;
    writeProfiles();
    emit statusMessage(QStringLiteral("配置「%1」已保存（%2 条）")
                           .arg(m_currentProfile).arg(entries.size()));
}

void MappingWidget::replaceInPaths()
{
    const QString from = m_replaceFrom->text();
    if (from.isEmpty()) {
        emit statusMessage(QStringLiteral("请先填写查找内容"));
        return;
    }
    const QString to = m_replaceTo->text();
    int replaced = 0;
    m_table->blockSignals(true);
    for (int row = 0; row < m_table->rowCount(); ++row) {
        for (int column : { 3, 4 }) { // 本地目录 / 远端目录
            QTableWidgetItem* item = m_table->item(row, column);
            if (item && item->text().contains(from)) {
                item->setText(item->text().replace(from, to));
                ++replaced;
            }
        }
    }
    m_table->blockSignals(false);
    if (replaced == 0) {
        emit statusMessage(QStringLiteral("没有找到匹配的路径"));
        return;
    }
    m_dirty = true;
    rebuildTags();
    applyFilter();
    emit statusMessage(QStringLiteral("已替换 %1 处路径").arg(replaced));
}

void MappingWidget::persist()
{
    if (m_dirty)
        saveProfile();
}

void MappingWidget::addProfile()
{
    bool ok = false;
    const QString name = getWideText(this, QStringLiteral("新增配置"),
                                     QStringLiteral("配置名称："),
                                     QLineEdit::Normal, {}, &ok).trimmed();
    if (!ok || name.isEmpty())
        return;
    if (m_profiles.contains(name)) {
        QMessageBox::warning(this, QStringLiteral("新增配置"),
                             QStringLiteral("同名配置已存在"));
        return;
    }
    if (m_dirty)
        saveProfile();
    m_profiles.append(name);
    m_currentProfile = name;
    m_profileEntries.insert(name, QList<MappingEntry>{});
    setTableEntries({});
    writeProfiles();
    reloadProfileCombo(name);
    m_dirty = false;
    loadTable();
}

void MappingWidget::duplicateProfile()
{
    bool ok = false;
    const QString name = getWideText(this, QStringLiteral("复制配置"),
                                     QStringLiteral("新配置名称："), QLineEdit::Normal,
                                     m_currentProfile + QStringLiteral(" 副本"), &ok)
                             .trimmed();
    if (!ok || name.isEmpty())
        return;
    if (m_profiles.contains(name)) {
        QMessageBox::warning(this, QStringLiteral("复制配置"),
                             QStringLiteral("同名配置已存在"));
        return;
    }
    const QList<MappingEntry> entries = tableEntries();
    if (m_dirty)
        saveProfile();
    m_profiles.append(name);
    m_currentProfile = name;
    m_profileEntries.insert(name, entries);
    setTableEntries(entries);
    writeProfiles();
    reloadProfileCombo(name);
    m_dirty = false;
    loadTable();
}

void MappingWidget::removeProfile()
{
    if (m_profiles.size() == 1) {
        QMessageBox::warning(this, QStringLiteral("删除配置"),
                             QStringLiteral("至少需要保留一个配置"));
        return;
    }
    const int answer = QMessageBox::question(
        this, QStringLiteral("删除配置"),
        QStringLiteral("确定删除配置「%1」？").arg(m_currentProfile),
        QMessageBox::Yes | QMessageBox::No);
    if (answer != QMessageBox::Yes)
        return;
    m_profileEntries.remove(m_currentProfile);
    m_profiles.removeAll(m_currentProfile);
    m_currentProfile = m_profiles.first();
    writeProfiles();
    reloadProfileCombo();
    m_dirty = false;
    loadTable();
}

QList<MappingEntry> MappingWidget::tableEntries() const
{
    QList<MappingEntry> result;
    result.reserve(m_table->rowCount());
    for (int row = 0; row < m_table->rowCount(); ++row) {
        MappingEntry entry;
        auto text = [this, row](int column) {
            QTableWidgetItem* item = m_table->item(row, column);
            return item ? item->text() : QString();
        };
        entry.name = text(0);
        entry.type = text(1);
        entry.tags = text(2);
        entry.localPath = text(3);
        entry.remotePath = text(4);
        entry.remoteId = text(5);
        result.append(entry);
    }
    return result;
}

void MappingWidget::setTableEntries(const QList<MappingEntry>& entries)
{
    m_table->blockSignals(true);
    m_table->setRowCount(entries.size());
    for (int row = 0; row < entries.size(); ++row) {
        const MappingEntry& entry = entries.at(row);
        const QStringList values { entry.name, entry.type, entry.tags, entry.localPath,
                                   entry.remotePath, entry.remoteId };
        for (int column = 0; column < values.size(); ++column)
            m_table->setItem(row, column, new QTableWidgetItem(values.at(column)));
        makeReadOnly(row, 1); // type column
    }
    m_table->blockSignals(false);
}

void MappingWidget::loadTable()
{
    setTableEntries(m_profileEntries.value(m_currentProfile));
    m_dirty = false;
    rebuildTags();
    applyFilter();
}

void MappingWidget::rebuildTags()
{
    const QSet<QString> previous = m_visibleTags;
    const bool filtered = m_tagFiltering;
    QSet<QString> tags;
    for (const MappingEntry& entry : tableEntries()) {
        for (const QString& tag : entry.tags.split(',', Qt::SkipEmptyParts))
            tags.insert(tag.trimmed());
    }
    m_tagList->blockSignals(true);
    m_tagList->clear();
    const QStringList sorted = QStringList(tags.cbegin(), tags.cend());
    for (const QString& tag : sorted) {
        auto* item = new QListWidgetItem(tag, m_tagList);
        item->setFlags(Qt::ItemIsSelectable | Qt::ItemIsUserCheckable
                       | Qt::ItemIsEnabled);
        item->setCheckState(!filtered || previous.contains(tag)
                                ? Qt::Checked : Qt::Unchecked);
    }
    m_tagList->blockSignals(false);
    onTagToggled();
}

void MappingWidget::onTagToggled()
{
    QSet<QString> visible;
    int checked = 0;
    const int total = m_tagList->count();
    for (int i = 0; i < total; ++i) {
        QListWidgetItem* item = m_tagList->item(i);
        if (item->checkState() == Qt::Checked) {
            visible.insert(item->text());
            ++checked;
        }
    }
    // All checked (or no tags defined) means no filter. Unchecking everything
    // is a real filter that matches nothing, so the table must clear.
    m_tagFiltering = tagFilterActive(total, checked);
    m_visibleTags = visible;
    applyFilter();
}

void MappingWidget::onTagContextMenu(const QPoint& point)
{
    QMenu menu(m_tagList);
    QAction* all = menu.addAction(MenuIcons::selectAll(), QStringLiteral("全选"));
    menu.addAction(MenuIcons::unselectAll(), QStringLiteral("取消全选"));
    QAction* chosen = menu.exec(m_tagList->viewport()->mapToGlobal(point));
    if (!chosen)
        return;
    setAllTagsChecked(chosen == all ? Qt::Checked : Qt::Unchecked);
}

void MappingWidget::setAllTagsChecked(Qt::CheckState state)
{
    m_tagList->blockSignals(true);
    for (int i = 0; i < m_tagList->count(); ++i)
        m_tagList->item(i)->setCheckState(state);
    m_tagList->blockSignals(false);
    onTagToggled();
}

void MappingWidget::applyFilter()
{
    for (int row = 0; row < m_table->rowCount(); ++row) {
        QTableWidgetItem* item = m_table->item(row, 2);
        const bool show = rowMatchesTagFilter(item ? item->text() : QString(),
                                              m_visibleTags, m_tagFiltering);
        m_table->setRowHidden(row, !show);
    }
}

void MappingWidget::onCellChanged(int, int)
{
    m_dirty = true;
}

void MappingWidget::makeReadOnly(int row, int column)
{
    QTableWidgetItem* item = m_table->item(row, column);
    if (!item)
        return;
    item->setFlags(item->flags() & ~Qt::ItemIsEditable);
}

void MappingWidget::fillDroppedEntries(int dropRow, int dropColumn, const QMimeData* mime)
{
    if (!mime)
        return;
    const QJsonObject root = QJsonDocument::fromJson(
        mime->data(QString::fromLatin1(kMappingDragMime))).object();
    const QString sourceMode = root.value(QStringLiteral("sourceMode")).toString();

    // Column 3 = 本地目录, column 4 = 远端目录. A drop on either column fills
    // that column; a drop elsewhere follows the drag source's mode.
    int targetColumn = dropColumn;
    if (targetColumn != 3 && targetColumn != 4)
        targetColumn = sourceMode == QStringLiteral("remote") ? 4 : 3;

    int row = dropRow < 0 ? m_table->rowCount() : dropRow;
    int dropped = 0;
    for (const QJsonValue& value : root.value(QStringLiteral("entries")).toArray()) {
        const QJsonObject item = value.toObject();
        const QString sourcePath = item.value(QStringLiteral("sourcePath")).toString();
        const bool isDir = item.value(QStringLiteral("isDir")).toBool();
        if (sourcePath.isEmpty())
            continue;

        while (row >= m_table->rowCount())
            m_table->insertRow(m_table->rowCount());

        const QString name = core::fileNamePart(sourcePath);
        const QString dirPart = isDir ? sourcePath : core::parentPathPart(sourcePath);
        const QString mark = isDir ? QStringLiteral("Dir") :
                              (QFileInfo(name).suffix().isEmpty()
                                   ? QStringLiteral("File")
                                   : QFileInfo(name).suffix().toLower());

        // Dragging a folder only replaces the directory column the drop landed
        // on, leaving the row's file name / type / mark / peer untouched (that
        // is how you repoint an existing mapping at another folder). Dragging
        // a file replaces only the name, type/mark and the directory column
        // under the cursor — the other directory and the peer id are preserved.
        m_table->blockSignals(true);
        QTableWidgetItem* dirCell = m_table->item(row, targetColumn);
        if (!dirCell) {
            dirCell = new QTableWidgetItem();
            m_table->setItem(row, targetColumn, dirCell);
        }
        dirCell->setText(dirPart);
        if (!isDir) {
            m_table->setItem(row, 0, new QTableWidgetItem(name));
            m_table->setItem(row, 1, new QTableWidgetItem(QStringLiteral("File")));
            m_table->setItem(row, 2, new QTableWidgetItem(mark));
            makeReadOnly(row, 1); // type is derived, not user-editable
        }
        m_table->blockSignals(false);
        ++dropped;
        ++row;
    }
    m_dirty = true;
    rebuildTags();
    applyFilter();
    emit statusMessage(QStringLiteral("已从文件浏览拖入 %1 项到%2")
                           .arg(dropped)
                           .arg(targetColumn == 3 ? QStringLiteral("本地目录")
                                                  : QStringLiteral("远端目录")));
}

void MappingWidget::addRow()
{
    m_table->blockSignals(true);
    const int row = m_table->rowCount();
    m_table->insertRow(row);
    const QStringList values { QStringLiteral("新条目"), QStringLiteral("File"), {}, {}, {}, {} };
    for (int column = 0; column < values.size(); ++column)
        m_table->setItem(row, column, new QTableWidgetItem(values.at(column)));
    m_table->blockSignals(false);
    makeReadOnly(row, 1);
    m_dirty = true;
    m_table->setCurrentCell(row, 0);
}

void MappingWidget::removeRow()
{
    const int row = m_table->currentRow();
    if (row < 0)
        return;
    m_table->removeRow(row);
    m_dirty = true;
    rebuildTags();
}

// Visible selected rows, deduplicated and sorted by row index. Multi-selection
// in the table selects every cell of each row, so the same row appears many
// times in selectedItems(); a QSet collapses those. If nothing is selected we
// fall back to the current row so the plain "上传所选/下载所选" buttons still
// work with just a cursor placed on a row.
QList<int> MappingWidget::selectedRows() const
{
    QSet<int> rows;
    for (QTableWidgetItem* item : m_table->selectedItems())
        rows.insert(item->row());
    QList<int> result;
    for (int row : rows) {
        if (row >= 0 && !m_table->isRowHidden(row))
            result.append(row);
    }
    std::sort(result.begin(), result.end());
    if (result.isEmpty()) {
        const int row = m_table->currentRow();
        if (row >= 0 && !m_table->isRowHidden(row))
            result.append(row);
    }
    return result;
}

bool MappingWidget::uploadPlan(const MappingEntry& entry, MappingTransferPlan& plan)
{
    plan.peer = entry.remoteId.isEmpty() ? m_fallbackPeerId : entry.remoteId;
    if (plan.peer.isEmpty()) {
        emit statusMessage(QStringLiteral("对照条目未填写远端 ID，且未选择通信对象"));
        return false;
    }
    // The name column carries the file/folder name; the directory columns only
    // carry the parent directory. Older profiles stored a full path there, so
    // resolve both forms before building the transfer entries.
    const QString name = core::fileNamePart(entry.name);
    const QString localPath = core::resolvePathWithName(entry.localPath, name);
    if (localPath.isEmpty() || !QFileInfo::exists(localPath)) {
        emit statusMessage(QStringLiteral("本地路径不存在：%1").arg(localPath));
        return false;
    }
    const QString remotePath = core::resolvePathWithName(entry.remotePath, name);
    plan.targetDir = core::pathDirectory(entry.remotePath, name);
    const QString remoteName = core::fileNamePart(remotePath);
    if (plan.targetDir.isEmpty() || remoteName.isEmpty()) {
        emit statusMessage(QStringLiteral("远端路径不完整：%1").arg(remotePath));
        return false;
    }

    const bool isDir = entry.type.contains(QStringLiteral("Dir"), Qt::CaseInsensitive)
            || entry.type.contains(QStringLiteral("目录"));
    if (isDir) {
        plan.entries = FileService::expandLocalPaths({ localPath });
        const QString localName = core::fileNamePart(localPath);
        for (TransferEntry& item : plan.entries) {
            if (item.relativePath == localName) {
                item.relativePath = remoteName;
            } else if (item.relativePath.startsWith(localName + QStringLiteral("/"))) {
                item.relativePath = remoteName
                        + item.relativePath.mid(localName.size());
            }
        }
    } else {
        const QFileInfo info(localPath);
        plan.entries.append({ info.absoluteFilePath(), remoteName, false,
                              static_cast<quint64>(info.size()), {} });
    }
    plan.label = QStringLiteral("%1 → %2@%3").arg(localPath, remotePath, plan.peer);
    return true;
}

void MappingWidget::uploadSelected()
{
    const QList<int> rows = selectedRows();
    if (rows.isEmpty()) {
        emit statusMessage(QStringLiteral("请先选择一条对照条目"));
        return;
    }
    const QList<MappingEntry> all = tableEntries();
    QList<TransferGroup> groups;
    QHash<QString, int> index;
    int planned = 0;
    int failed = 0;
    for (int row : rows) {
        MappingTransferPlan plan;
        if (!uploadPlan(all.value(row), plan)) {
            ++failed;
            continue;
        }
        TransferGroup& group = groups[groupFor(groups, index, plan.peer, plan.targetDir)];
        appendUnique(group, plan.entries);
        group.labels.append(plan.label);
        ++planned;
    }

    mergeGroupsByPeer(groups);

    int started = 0;
    for (const TransferGroup& group : groups) {
        if (group.entries.isEmpty())
            continue;
        if (!m_service->pushEntries(group.peer, group.entries, group.targetDir,
                                    m_service->conflictPolicy()).isNull())
            ++started;
    }
    if (groups.size() == 1 && failed == 0 && started > 0) {
        emit statusMessage(QStringLiteral("已发起上传：%1")
                               .arg(groups.first().labels.join(QStringLiteral("；"))));
    } else {
        emit statusMessage(QStringLiteral("已发起 %1 项上传，%2 个传输任务%3")
                               .arg(planned).arg(started)
                               .arg(failed ? QStringLiteral("，%1 项未发起").arg(failed)
                                           : QString()));
    }
}

bool MappingWidget::downloadPlan(const MappingEntry& entry, MappingTransferPlan& plan)
{
    plan.peer = entry.remoteId.isEmpty() ? m_fallbackPeerId : entry.remoteId;
    if (plan.peer.isEmpty()) {
        emit statusMessage(QStringLiteral("对照条目未填写远端 ID，且未选择通信对象"));
        return false;
    }
    const QString name = core::fileNamePart(entry.name);
    plan.remotePath = core::resolvePathWithName(entry.remotePath, name);
    if (plan.remotePath.isEmpty()) {
        emit statusMessage(QStringLiteral("远端路径为空"));
        return false;
    }
    const QString localPath = core::resolvePathWithName(entry.localPath, name);
    plan.targetDir = core::pathDirectory(entry.localPath, name);
    plan.localName = core::fileNamePart(localPath);
    if (plan.targetDir.isEmpty() || plan.localName.isEmpty()) {
        emit statusMessage(QStringLiteral("本地路径不完整：%1").arg(localPath));
        return false;
    }

    plan.isDir = entry.type.contains(QStringLiteral("Dir"), Qt::CaseInsensitive)
            || entry.type.contains(QStringLiteral("目录"));
    if (!plan.isDir)
        plan.entries.append({ plan.remotePath, plan.localName, false, 0, {} });
    plan.label = QStringLiteral("%2@%1 → %3").arg(plan.peer, plan.remotePath, localPath);
    return true;
}

void MappingWidget::downloadSelected()
{
    const QList<int> rows = selectedRows();
    if (rows.isEmpty()) {
        emit statusMessage(QStringLiteral("请先选择一条对照条目"));
        return;
    }
    const QList<MappingEntry> all = tableEntries();

    // Directory rows need a remote listing before they can be turned into
    // entries. Hold the whole batch until every listing has landed, otherwise
    // a file row would open its own dialog while its sibling directory is
    // still being expanded.
    struct DirRequest {
        int group;
        QString peer;
        QString remotePath;
        QString localName;
    };
    auto groups = std::make_shared<QList<TransferGroup>>();
    auto index = std::make_shared<QHash<QString, int>>();
    QList<DirRequest> dirs;
    int planned = 0;
    int failed = 0;
    for (int row : rows) {
        MappingTransferPlan plan;
        if (!downloadPlan(all.value(row), plan)) {
            ++failed;
            continue;
        }
        const int group = groupFor(*groups, *index, plan.peer, plan.targetDir);
        if (plan.isDir) {
            dirs.append({ group, plan.peer, plan.remotePath, plan.localName });
        } else {
            TransferGroup& target = (*groups)[group];
            appendUnique(target, plan.entries);
            target.labels.append(plan.label);
        }
        ++planned;
    }

    auto startPulls = [this, groups, planned, failed]() {
        mergeGroupsByPeer(*groups);

        int started = 0;
        for (const TransferGroup& group : *groups) {
            if (group.entries.isEmpty())
                continue;
            if (!m_service->pullFiles(group.peer, group.entries, group.targetDir,
                                      m_service->conflictPolicy()).isNull())
                ++started;
        }
        if (groups->size() == 1 && failed == 0 && started > 0) {
            emit statusMessage(QStringLiteral("已发起下载：%1")
                                   .arg(groups->first().labels.join(QStringLiteral("；"))));
        } else {
            emit statusMessage(QStringLiteral("已发起 %1 项下载，%2 个传输任务%3")
                                   .arg(planned).arg(started)
                                   .arg(failed ? QStringLiteral("，%1 项未发起").arg(failed)
                                               : QString()));
        }
    };

    if (dirs.isEmpty()) {
        startPulls();
        return;
    }
    auto pending = std::make_shared<int>(dirs.size());
    for (const DirRequest& request : dirs) {
        auto* expander = new RemoteExpander(m_service, request.peer,
                                            request.remotePath, request.localName, this);
        connect(expander, &RemoteExpander::finished, this,
                [this, groups, request, startPulls, pending](
                        const QList<TransferEntry>& entries, const QString& error) {
                    if (!error.isEmpty()) {
                        emit statusMessage(QStringLiteral("远端目录展开失败：%1").arg(error));
                    } else if (entries.isEmpty()) {
                        emit statusMessage(QStringLiteral("远端目录为空：%1")
                                               .arg(request.localName));
                    } else {
                        appendUnique((*groups)[request.group], entries);
                        for (const TransferEntry& entry : entries)
                            (*groups)[request.group].labels.append(entry.relativePath);
                    }
                    if (--*pending == 0)
                        startPulls();
                });
        expander->start();
    }
}

void MappingWidget::roughCompareSelected()
{
    const QList<int> rows = selectedRows();
    if (rows.isEmpty()) {
        emit statusMessage(QStringLiteral("请先选择对照条目"));
        return;
    }
    if (m_fallbackPeerId.isEmpty()) {
        const QString reason = QStringLiteral("粗校验比对需要先选择通信对象");
        emit statusMessage(reason);
        QMessageBox::warning(this, QStringLiteral("粗校验比对"), reason);
        return;
    }

    const QList<MappingEntry> entries = tableEntries();
    QList<RoughCompareItem> items;
    QList<RoughCompareSkip> skipped;
    for (int row : rows) {
        const MappingEntry entry = entries.value(row);
        const QString displayName = core::fileNamePart(entry.name);
        const QString label = displayName.isEmpty()
                ? QStringLiteral("(未命名)")
                : displayName;
        auto skip = [&](const QString& reason) {
            skipped.append({ label, reason });
        };
        if (!entry.remoteId.isEmpty() && entry.remoteId != m_fallbackPeerId) {
            skip(QStringLiteral("远端ID（%1）与当前通信对象（%2）不一致")
                     .arg(entry.remoteId, m_fallbackPeerId));
            continue;
        }
        if (entry.type.contains(QStringLiteral("Dir"), Qt::CaseInsensitive)
            || entry.type.contains(QStringLiteral("目录"))) {
            skip(QStringLiteral("目录条目不支持粗校验比对"));
            continue;
        }
        const QString name = core::fileNamePart(entry.name);
        if (name.isEmpty()) {
            skip(QStringLiteral("未填写文件名"));
            continue;
        }
        const QString localPath = core::resolvePathWithName(entry.localPath, name);
        const QString peerPath = core::resolvePathWithName(entry.remotePath, name);
        if (localPath.isEmpty() || !QFileInfo::exists(localPath)) {
            skip(QStringLiteral("本地路径不存在：%1").arg(localPath));
            continue;
        }
        if (peerPath.isEmpty()) {
            skip(QStringLiteral("远端路径不完整"));
            continue;
        }
        RoughCompareItem item;
        item.label = name;
        item.localPath = localPath;
        item.peerPath = peerPath;
        item.peerId = m_fallbackPeerId;
        items.append(item);
    }

    if (items.isEmpty()) {
        QString reason = QStringLiteral("没有可比对的文件条目");
        for (const RoughCompareSkip& s : skipped)
            reason += QStringLiteral("\n%1：%2").arg(s.label, s.reason);
        emit statusMessage(reason);
        QMessageBox::warning(this, QStringLiteral("粗校验比对"), reason);
        return;
    }
    emit statusMessage(QStringLiteral("已提交 %1 项粗校验比对%2")
                           .arg(items.size()).arg(
                               skipped.isEmpty() ? QString()
                                                 : QStringLiteral("，跳过 %1 项").arg(skipped.size())));
    emit roughCompareRequested(items, skipped);
}

void MappingWidget::onTableContextMenu(const QPoint& point)
{
    const int clickedRow = m_table->indexAt(point).row();
    if (clickedRow >= 0 && m_table->currentRow() != clickedRow)
        m_table->setCurrentCell(clickedRow, m_table->currentColumn());

    const QList<QTableWidgetItem*> selected = m_table->selectedItems();
    const bool hasSelection = !selected.isEmpty();

    QMenu menu(m_table);
    auto addItem = [&menu](const QIcon& icon, const QString& text) {
        QAction* action = menu.addAction(text);
        action->setIcon(icon);
        return action;
    };
    QAction* upload = addItem(MenuIcons::upload(), QStringLiteral("上传选中"));
    QAction* download = addItem(MenuIcons::download(), QStringLiteral("下载选中"));
    QAction* roughCheck = addItem(MenuIcons::check(), QStringLiteral("粗校验比对"));
    menu.addSeparator();
    QAction* newRow = addItem(MenuIcons::newRow(), QStringLiteral("新行"));
    QAction* deleteRows = addItem(MenuIcons::del(), QStringLiteral("删除选中行"));
    QAction* openLocal = addItem(MenuIcons::openDir(),
                                 QStringLiteral("打开本地所在目录"));
    QAction* gotoLocal = addItem(MenuIcons::accessLocal(),
                                 QStringLiteral("在文件浏览中访问本地目录"));
    QAction* gotoRemote = addItem(MenuIcons::accessRemote(),
                                  QStringLiteral("在文件浏览中访问远端目录"));

    // Batch fill is only meaningful when more than one row is selected.
    QHash<QAction*, int> fillActions;
    QSet<int> selectedRows;
    for (QTableWidgetItem* item : selected)
        selectedRows.insert(item->row());
    if (selectedRows.size() > 1) {
        QMenu* fillMenu = menu.addMenu(MenuIcons::fillColumn(),
                                       QStringLiteral("批量填充列"));
        struct Column { int index; const char* label; };
        const QList<Column> columns {
            { 0, "文件名" }, { 2, "标记" }, { 3, "本地目录" },
            { 4, "远端目录" }, { 5, "远端ID" },
        };
        for (const Column& column : columns) {
            QAction* action = fillMenu->addAction(
                QString::fromUtf8(column.label));
            fillActions.insert(action, column.index);
        }
    }

    QAction* chosen = menu.exec(m_table->viewport()->mapToGlobal(point));
    if (!chosen)
        return;

    if (chosen == upload) {
        uploadSelected();
        return;
    }
    if (chosen == download) {
        downloadSelected();
        return;
    }
    if (chosen == roughCheck) {
        roughCompareSelected();
        return;
    }
    if (chosen == newRow) {
        addRow();
        return;
    }
    if (chosen == deleteRows) {
        if (!hasSelection)
            return;
        m_table->blockSignals(true);
        for (int row = m_table->rowCount() - 1; row >= 0; --row) {
            if (selectedRows.contains(row))
                m_table->removeRow(row);
        }
        m_table->blockSignals(false);
        m_dirty = true;
        rebuildTags();
        applyFilter();
        emit statusMessage(QStringLiteral("已删除 %1 行").arg(selectedRows.size()));
        return;
    }
    if (chosen == openLocal) {
        const int row = m_table->currentRow();
        QTableWidgetItem* item = row >= 0 ? m_table->item(row, 3) : nullptr;
        if (!item || item->text().trimmed().isEmpty())
            return;
        const QString path = item->text().trimmed();
        QDesktopServices::openUrl(QUrl::fromLocalFile(path));
        return;
    }
    if (chosen == gotoLocal || chosen == gotoRemote) {
        const int row = m_table->currentRow();
        QTableWidgetItem* item = row >= 0 ? m_table->item(row, chosen == gotoLocal ? 3 : 4)
                                          : nullptr;
        if (!item || item->text().trimmed().isEmpty())
            return;
        if (chosen == gotoLocal)
            emit exploreLocal(item->text().trimmed());
        else
            emit exploreRemote(item->text().trimmed(),
                               row >= 0 && m_table->item(row, 5)
                                   ? m_table->item(row, 5)->text().trimmed()
                                   : QString());
        return;
    }

    // Batch fill: identify which column action was triggered.
    if (fillActions.contains(chosen)) {
        const int column = fillActions.value(chosen);
        const QString label = chosen->text();
        bool ok = false;
        const QString value = getWideText(
            m_table, QStringLiteral("批量填充 %1").arg(label),
            QStringLiteral("将选中行的「%1」统一设为：").arg(label),
            QLineEdit::Normal, QString(), &ok);
        if (!ok)
            return;
        m_table->blockSignals(true);
        for (int row : selectedRows) {
            QTableWidgetItem* cell = m_table->item(row, column);
            if (!cell) {
                cell = new QTableWidgetItem();
                m_table->setItem(row, column, cell);
            }
            cell->setText(value);
        }
        m_table->blockSignals(false);
        m_dirty = true;
        rebuildTags();
        applyFilter();
    }
}

} // namespace relayer::gui

#include "mappingwidget.moc"
