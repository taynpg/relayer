#pragma once

#include "relay_client.h"

#include <QMainWindow>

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
using core::PeerInfo;

// Phase 1 shell: connection controls, online peer list, log and link test.
// Later phases plug the file browsers, mapping table and task view into the
// tab widget and bottom splitter without changing the client core.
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
    void onConnected();
    void onDisconnected(const QString& reason);
    void onPeerListChanged(const QList<PeerInfo>& peers);
    void onEnvelopeReceived(const Envelope& envelope, Channel channel);
    void onError(const QString& message);
    void onLog(const QString& message);
    void runLinkTest();
    void updateControls();

private:
    void buildUi();
    void loadSettings();
    void saveConnection();
    void appendLog(const QString& message);

    client::RelayClient m_client;
    QString m_targetId;

    QComboBox* m_serverCombo = nullptr;
    QSpinBox* m_portSpin = nullptr;
    QLineEdit* m_idEdit = nullptr;
    QLineEdit* m_nameEdit = nullptr;
    QLineEdit* m_tokenEdit = nullptr;
    QTableWidget* m_peerTable = nullptr;
    QLabel* m_statusLabel = nullptr;
    QLabel* m_targetLabel = nullptr;
    QTextEdit* m_logView = nullptr;
    QPushButton* m_connectButton = nullptr;
    QPushButton* m_disconnectButton = nullptr;
    QPushButton* m_refreshButton = nullptr;
    QPushButton* m_testButton = nullptr;
};

} // namespace relayer::gui
