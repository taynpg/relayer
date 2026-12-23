#pragma once

#include "file_service.h"
#include "path_util.h"

#include <QHash>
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

// Tag-filter state kept as small pure helpers so the edge cases (all checked,
// none checked, no tags at all) can be tested without constructing the widget.
// No tags or all tags checked means "show everything"; any unchecked tag turns
// filtering on, and zero checked tags then hides every row.
inline bool tagFilterActive(int totalTags, int checkedTags)
{
    return totalTags > 0 && checkedTags != totalTags;
}

inline bool rowMatchesTagFilter(const QString& rowTags,
                                const QSet<QString>& visibleTags,
                                bool filterActive)
{
    if (!filterActive)
        return true;
    for (const QString& tag : rowTags.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
        if (visibleTags.contains(tag.trimmed()))
            return true;
    }
    return false;
}

// One selected mapping row resolved into transfer inputs. Several rows with
// the same peer and destination are merged into a single transfer so the
// user sees one dialog with one row per file (relayFile's batch interaction).
struct MappingTransferPlan {
    QString peer;
    QString targetDir;
    QList<TransferEntry> entries;
    QString label;
    bool isDir = false;
    QString remotePath;  // directory rows: expand after selection
    QString localName;
};

// One mapping row resolved for a batch rough comparison.
struct RoughCompareItem {
    QString label;     // file name shown in the result dialog
    QString localPath; // full local file path
    QString peerPath;  // full remote file path
    QString peerId;
};

// A mapping row that could not be prepared for rough comparison.
struct RoughCompareSkip {
    QString label;  // file name shown in the result dialog
    QString reason; // why it was skipped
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
    // One-click rough comparison of every selected mapping row. Rows that
    // cannot be compared are reported in skipped with a human-readable reason.
    void roughCompareRequested(const QList<RoughCompareItem>& items,
                               const QList<RoughCompareSkip>& skipped);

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
    void roughCompareSelected();
    void onCellChanged(int row, int column);
    void onTableContextMenu(const QPoint& point);

private:
    void loadProfiles();
    // Serialise every profile to mappings.json (pretty-printed, UTF-8).
    void writeProfiles();
    void reloadProfileCombo(const QString& keep = {});
    void loadTable();
    QList<MappingEntry> tableEntries() const;
    void setTableEntries(const QList<MappingEntry>& entries);
    void rebuildTags();
    void applyFilter();
    // Check/uncheck every tag in the left-hand filter list. Shared by the
    // list's context menu and the two buttons in the action row so both entry
    // points stay identical.
    void setAllTagsChecked(Qt::CheckState state);
    // Resolve one selected row without starting a transfer. The caller groups
    // plans by (peer, destination) and starts one transfer per group.
    bool uploadPlan(const MappingEntry& entry, MappingTransferPlan& plan);
    bool downloadPlan(const MappingEntry& entry, MappingTransferPlan& plan);
    // Visible selected rows (deduplicated/sorted); falls back to the current row.
    QList<int> selectedRows() const;
    // Fill rows from a file-browser drag: column 3 = local dir, 4 = remote dir.
    void fillDroppedEntries(int dropRow, int dropColumn, const QMimeData* mime);
    void makeReadOnly(int row, int column);

    client::FileService* m_service;
    QString m_fallbackPeerId;
    QStringList m_profiles;
    QHash<QString, QList<MappingEntry>> m_profileEntries;
    QString m_currentProfile;
    bool m_dirty = false;

    QComboBox* m_profileCombo = nullptr;
    QLineEdit* m_replaceFrom = nullptr;
    QLineEdit* m_replaceTo = nullptr;
    QListWidget* m_tagList = nullptr;
    QSet<QString> m_visibleTags; // checked tags; meaningful only when m_tagFiltering
    bool m_tagFiltering = false; // false = show all rows regardless of m_visibleTags
    QTableWidget* m_table = nullptr;
    QPushButton* m_saveButton = nullptr;
};

} // namespace relayer::gui
