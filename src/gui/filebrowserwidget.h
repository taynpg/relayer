#pragma once

#include "file_service.h"

#include <QFileIconProvider>
#include <QStringList>
#include <QTableView>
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

signals:
    void statusMessage(const QString& message);
    void uploadRequested(const QStringList& sourcePaths);
    void downloadRequested(const QList<core::TransferEntry>& entries);
    // peerId is empty for a local task, otherwise it runs on that peer.
    void taskRequested(core::TaskKind kind, const QString& path,
                       const QString& peerId);

private slots:
    void onVisit();
    void onFilterToggled();
    void onApplyFilter();
    void onDoubleClicked(const QModelIndex& index);
    void onContextMenu(const QPoint& point);
    void onNewFolder();
    void onRename();
    void onDelete();
    void onDetails();
    void onUpload();
    void onDownload();
    void onSha256();
    void onCompress();
    void onRemoteListed(const QString& peerId, const QString& path, bool ok,
                        const QString& error, const QList<core::FileEntry>& entries);
    void onPathOperationDone(const QString& peerId, core::PeerMessageType type,
                             bool ok, const QString& error, const QString& path);

private:
    void buildUi();
    void loadHistory();
    void saveHistory();
    void showEntries(const QList<core::FileEntry>& entries);
    QString fullPath(const QString& name) const;
    int selectedRow() const;
    core::FileEntry entryAtRow(int row) const;

    Mode m_mode;
    client::FileService* m_service;
    QString m_peerId;
    QString m_currentPath;
    QString m_filter;
    QStringList m_history;
    QFileIconProvider m_icons;
    QComboBox* m_pathCombo = nullptr;
    QLineEdit* m_filterEdit = nullptr;
    QPushButton* m_filterButton = nullptr;
    QStandardItemModel* m_model = nullptr;
    FileTableView* m_view = nullptr;
    QMenu* m_contextMenu = nullptr;
};

} // namespace relayer::gui
