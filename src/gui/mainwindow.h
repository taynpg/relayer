#pragma once

#include "file_service.h"
#include "filebrowserwidget.h"
#include "mappingwidget.h"
#include "pluginwidget.h"
#include "relay_client.h"
#include "task_service.h"
#include "taskwidget.h"
#include "checkwaitdialog.h"
#include "conflictdialog.h"
#include "transferdialog.h"

#include <QCloseEvent>
#include <QHash>
#include <QMainWindow>
#include <QSplitter>
#include <QUuid>

class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;
class QTableWidget;
class QTextEdit;

namespace relayer::gui {

using core::Channel;
using core::Envelope;
using core::ConflictPolicy;
using core::PeerInfo;
using core::TransferEntry;
using core::TransferOffer;

// One row in the rough-compare result dialog.
struct RoughCompareResult {
    QString label;
    QString status; // 一致 / 不一致 / 校验失败 / 已跳过
    QString detail;
};

// Connection panel + log/tabs on top; exactly two instances of the same
// FileBrowserWidget class at the bottom (Local and Remote).
class MainWindow : public QMainWindow
{
    Q_OBJECT

public:
    explicit MainWindow(QWidget* parent = nullptr);

private slots:
    void connectToServer();
    void disconnectFromServer();
    void refreshPeers();
    void showAboutQt();
    void showSettings();
    void selectPeer(int row, int column);
    void showPeerContextMenu(const QPoint& point);
    void communicateWithCurrentPeer();
    void onConnected();
    void onDisconnected(const QString& reason);
    void onPeerListChanged(const QList<PeerInfo>& peers);
    void onEnvelopeReceived(const Envelope& envelope, Channel channel);
    void onError(const QString& message);
    void onLog(const QString& message);
    void runLinkTest();
    void updateControls();
    void onUploadRequested(const QStringList& sourcePaths);
    void onDownloadRequested(const QList<TransferEntry>& entries);
    void onStatusMessage(const QString& message);
    void onTransferCreated(const QUuid& id, const TransferOffer& offer, bool outgoing);
    void onTransferAccepted(const QUuid& id, bool accepted, const QString& reason);
    void onTransferProgress(const QUuid& id, const QString& file, quint64 done,
                            quint64 total, double speed);
    void onTransferFinished(const QUuid& id, bool ok, const QString& error);
    void onConflictPrompt(const QUuid& id, const QString& relativePath,
                          const QString& incomingFingerprint, quint64 incomingSize,
                          const QString& localFingerprint, quint64 localSize);
    void onConflictPromptBatch(const QUuid& id, const QList<client::ConflictItem>& conflicts);
    void onCheckStarted(const QUuid& id, const QString& description);
    void onCheckProgress(const QUuid& id, int done, int total);
    void onCheckFinished(const QUuid& id);
    void onRoughCheckTaskFinished(const QUuid& id, bool ok,
                                  const QString& resultOrError, quint64 elapsedMs);

private:
    struct RoughCompare {
        QUuid batchId;
        QUuid localTask;
        QUuid peerTask;
        QString label;
        QString localPath;
        QString peerPath;
        QString peerId; // empty when the counterpart is this machine
        quint64 localSize = 0;
        quint64 peerSize = 0;
        core::FingerprintMode mode = core::FingerprintMode::Samples;
        QString localFingerprint;
        QString peerFingerprint;
        QString localError;
        QString peerError;
        bool localDone = false;
        bool peerDone = false;
    };

    struct RoughCompareBatch {
        int total = 0;
        int finished = 0;
        QList<RoughCompareResult> results;
    };

    void buildUi();
    void loadSettings();
    void restoreWindowGeometry();
    void saveConnection();
    void appendLog(const QString& message);
    void startRoughCheck(const QString& selectedPath, bool fromLocalBrowser);
    void launchRoughCompareBatch(const QList<RoughCompareItem>& items,
                                 const QList<RoughCompareSkip>& skipped);
    void launchRoughCompare(const QString& localPath, const QString& peerPath,
                            const QString& peerId, core::FingerprintMode mode,
                            const QString& label = {}, const QUuid& batchId = {});
    void finishRoughCompare(const QUuid& compareId);
    void showRoughCheckResult(const QUuid& batchId);

protected:
    void closeEvent(QCloseEvent* event) override;

    client::RelayClient m_client;
    client::FileService m_service;
    client::TaskService m_taskService;
    QString m_clientId;
    QString m_targetId;
    FileBrowserWidget* m_localBrowser = nullptr;
    FileBrowserWidget* m_remoteBrowser = nullptr;
    MappingWidget* m_mappingWidget = nullptr;
    TaskWidget* m_taskWidget = nullptr;
    PluginWidget* m_pluginWidget = nullptr;
    QHash<QUuid, TransferDialog*> m_dialogs;
    QHash<QUuid, CheckWaitDialog*> m_checkDialogs;
    QHash<QUuid, RoughCompare> m_roughCompares;
    QHash<QUuid, QUuid> m_roughCompareTasks; // task id -> compare id
    QHash<QUuid, RoughCompareBatch> m_roughCompareBatches; // batch id -> batch

    QComboBox* m_serverCombo = nullptr;
    QSpinBox* m_portSpin = nullptr;
    QLineEdit* m_tokenEdit = nullptr;
    QTableWidget* m_peerTable = nullptr;
    QLabel* m_targetLabel = nullptr;
    QSplitter* m_rootSplit = nullptr;
    QSplitter* m_topSplit = nullptr;
    QSplitter* m_bottomSplit = nullptr;
    QTextEdit* m_logView = nullptr;
    QPushButton* m_connectButton = nullptr;
    QPushButton* m_disconnectButton = nullptr;
    QPushButton* m_refreshButton = nullptr;
};

} // namespace relayer::gui
