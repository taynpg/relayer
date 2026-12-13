#pragma once

#include "file_service.h"
#include "path_util.h"

#include <QList>
#include <QSet>
#include <QString>
#include <QWidget>

class QComboBox;
class QLineEdit;
class QMimeData;
class QListWidget;
class QListWidgetItem;
class QPushButton;
class QTableWidget;
class QPoint;

namespace relayer::gui {

using client::FileService;
using core::ConflictPolicy;
using core::FileEntry;
using core::TransferEntry;

struct MappingEntry {
    QString name;
    QString type = QStringLiteral("File"); // "File" or "Dir"
    QString tags;                          // comma-separated labels for filtering
    QString localPath;                     // full path including file/folder name
    QString remotePath;
    QString remoteId;                      // empty means use the current peer
};

struct MappingProfile {
    QString name;
    QList<MappingEntry> entries;
};

// Stores reusable local/remote path pairs in profiles and turns one selected
// row into a push or pull transfer. Remote ids may override the current peer.
class MappingWidget : public QWidget
{
    Q_OBJECT

public:
    explicit MappingWidget(client::FileService* service, QWidget* parent = nullptr);

    void setFallbackPeerId(const QString& id) { m_fallbackPeerId = id; }
    void persist();

signals:
    void statusMessage(const QString& message);
    // Ask the main window to navigate a file browser to a path.
    void exploreLocal(const QString& path);
    void exploreRemote(const QString& path, const QString& peerId);

private slots:
    void onProfileChanged();
    void addProfile();
    void duplicateProfile();
    void removeProfile();
    void saveProfile();
    void replaceInPaths();
    void onTagToggled();
    void onTagContextMenu(const QPoint& point);
    void addRow();
    void removeRow();
    void uploadSelected();
    void downloadSelected();
    void onCellChanged(int row, int column);
    void onTableContextMenu(const QPoint& point);

private:
    void loadProfiles();
    void reloadProfileCombo(const QString& keep = {});
    void loadTable();
    QList<MappingEntry> tableEntries() const;
    void setTableEntries(const QList<MappingEntry>& entries);
    void rebuildTags();
    void applyFilter();
    void collectRemoteTree(const QString& peerId, const QString& remotePath,
                           const QString& localName, const QString& localDir);
    // Single-row transfer workers; return true when a transfer was started.
    bool uploadRow(const MappingEntry& entry);
    bool downloadRow(const MappingEntry& entry);
    // Visible selected rows (deduplicated/sorted); falls back to the current row.
    QList<int> selectedRows() const;
    // Fill rows from a file-browser drag: column 3 = local dir, 4 = remote dir.
    void fillDroppedEntries(int dropRow, int dropColumn, const QMimeData* mime);
    void makeReadOnly(int row, int column);

    client::FileService* m_service;
    QString m_fallbackPeerId;
    QStringList m_profiles;
    QString m_currentProfile;
    bool m_dirty = false;

    QComboBox* m_profileCombo = nullptr;
    QLineEdit* m_replaceFrom = nullptr;
    QLineEdit* m_replaceTo = nullptr;
    QListWidget* m_tagList = nullptr;
    QSet<QString> m_visibleTags; // empty means no tag filter
    QTableWidget* m_table = nullptr;
    QPushButton* m_saveButton = nullptr;
};

} // namespace relayer::gui
