#pragma once

#include "checkablecombobox.h"
#include "file_service.h"

#include <QStringList>
#include <QTableView>
#include <QTimer>
#include <QWidget>

class QComboBox;
class QLineEdit;
class QMenu;
class QPushButton;
class QStandardItemModel;
class QDropEvent;
class QDragEnterEvent;
class QDragEvent;

namespace relayer::gui {

class FileBrowserWidget;

// Small subclass needed to put our own MIME payload on drags and to accept
// drops from the sibling browser (or from the desktop file manager).
class FileTableView : public QTableView
{
    Q_OBJECT

public:
    explicit FileTableView(FileBrowserWidget* browser, QWidget* parent = nullptr);

    void setBrowser(FileBrowserWidget* browser) { m_browser = browser; }

protected:
    void startDrag(Qt::DropActions supportedActions) override;
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dragMoveEvent(QDragMoveEvent* event) override;
    void dropEvent(QDropEvent* event) override;

private:
    FileBrowserWidget* m_browser;
};

// One class, two instances: Local reads/writes this machine directly; Remote
// sends the exact same requests to the currently selected peer.
class FileBrowserWidget : public QWidget
{
    Q_OBJECT

public:
    enum class Mode { Local, Remote };

    explicit FileBrowserWidget(Mode mode, client::FileService* service,
                               QWidget* parent = nullptr);

    Mode mode() const { return m_mode; }
    QString modeKey() const { return m_mode == Mode::Local ? QStringLiteral("local")
                                                           : QStringLiteral("remote"); }
    QString peerId() const { return m_peerId; }
    void setPeerId(const QString& peerId);
    QString currentPath() const { return m_currentPath; }
    QList<core::TransferEntry> selectedTransferEntries() const;
    client::FileService* service() const { return m_service; }

public slots:
    void navigateTo(const QString& path);
    void refresh();
    void goHome();
    void goUp();
    // Drop all displayed entries/state without issuing any network request.
    void clear();

signals:
    void statusMessage(const QString& message);
    void uploadRequested(const QStringList& sourcePaths);
    void downloadRequested(const QList<core::TransferEntry>& entries);
    // peerId is empty for a local task, otherwise it runs on that peer.
    // options is a JSON payload used by layer tasks (sources/name).
    void taskRequested(core::TaskKind kind, const QString& path,
                       const QString& options, const QString& peerId);
    // One selected file; MainWindow asks for the counterpart path and runs a
    // rough-check comparison with the initiator's chosen FingerprintMode.
    void roughCompareRequested(const QString& path, quint64 size);

private slots:
    void onVisit();
    void onFilterToggled(bool checked);
    void onFilterChanged();
    void onResetFilter();
    void onDoubleClicked(const QModelIndex& index);
    void onContextMenu(const QPoint& point);
    void onNewFolder();
    void onRename();
    void onDelete();
    void onDetails();
    void onCopyFullPath();
    void onOpenInExplorer();
    void onUpload();
    void onDownload();
    void onSha256();
    void onRoughCompare();
    void onCompress();
    void onExtract();
    void onRemoteListed(const QString& peerId, const QString& path, bool ok,
                        const QString& error, const QList<core::FileEntry>& entries,
                        const QString& resolvedPath);
    void onRemoteRootsReceived(const QString& peerId, const QStringList& roots);
    void onPathOperationDone(const QString& peerId, core::PeerMessageType type,
                             bool ok, const QString& error, const QString& path);
    void onHeaderClicked(int logicalIndex);

private:
    void buildUi();
    void fillPathRoots();
    void cacheEntries(const QList<core::FileEntry>& entries);
    void rebuildView();
    void updateExtensionOptions();
    QString fullPath(const QString& name) const;
    int selectedRow() const;
    core::FileEntry entryAtRow(int row) const;

    Mode m_mode;
    client::FileService* m_service;
    QString m_peerId;
    QString m_currentPath;
    QComboBox* m_pathCombo = nullptr;
    QPushButton* m_filterButton = nullptr;
    QWidget* m_filterWidget = nullptr;
    QLineEdit* m_searchEdit = nullptr;
    CheckableComboBox* m_extCombo = nullptr;
    QTimer* m_filterTimer = nullptr;
    QStandardItemModel* m_model = nullptr;
    FileTableView* m_view = nullptr;
    QMenu* m_contextMenu = nullptr;

    // Full listing of the current directory (cached; filtering is local).
    QList<core::FileEntry> m_allEntries;
    QString m_filterName;
    QStringList m_filterExts;
    int m_sortColumn = 1; // name column (column 0 is the icon)
    Qt::SortOrder m_sortOrder = Qt::AscendingOrder;
    bool m_updatingView = false;
};

} // namespace relayer::gui
