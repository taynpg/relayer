#pragma once

#include "framecodec.h"
#include "messages.h"
#include "protocol.h"

#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTcpSocket>
#include <QTimer>

namespace relayer::client {

using core::Channel;
using core::Envelope;
using core::Frame;
using core::FrameDecoder;
using core::MessageType;
using core::PeerInfo;
using core::PeerMessageType;

// The address box accepts IP addresses and host names alike: the host string
// goes straight to QTcpSocket::connectToHost(QString, ...), which resolves it
// through the OS (DNS / NetBIOS / mDNS). When resolution fails, say so
// explicitly instead of the generic "connection lost" so a mistyped or
// unsupported name (e.g. a .local name without an mDNS resolver) is obvious.
inline QString hostResolutionError(const QString& host)
{
    return QStringLiteral("无法解析服务器地址 \"%1\"：请检查名称拼写，或改用 IP 地址；"
                          "xxx.local 名称需要系统支持 mDNS 解析")
        .arg(host);
}

// Owns the two TCP connections (control + data) toward one relay server.
// File payloads never travel on the control socket; the two channels are
// independent both in framing sequence numbers and in Qt signal delivery.
class RelayClient : public QObject
{
    Q_OBJECT

public:
    explicit RelayClient(QObject* parent = nullptr);
    ~RelayClient() override;

    void connectToServer(const QString& host, quint16 port, const QString& id,
                         const QString& token);
    void disconnectFromServer();

    // Auto-reconnect policy, applied on the next connection attempt and on any
    // later drop. `maxAttempts == 0` retries forever; a successful connection
    // resets the counter so a long-lived session can reconnect again later.
    void setReconnectPolicy(bool enabled, int intervalMs, int maxAttempts);
    bool reconnectEnabled() const { return m_reconnectEnabled; }
    int reconnectIntervalMs() const { return m_reconnectIntervalMs; }
    int reconnectMaxAttempts() const { return m_reconnectMaxAttempts; }
    int reconnectAttempts() const { return m_reconnectAttempts; }

    // Deadline for the connect+handshake phase. A socket stuck in
    // ConnectingState never emits disconnected, so without this watchdog the
    // retry counter would freeze. Primarily exposed so tests can use a short
    // timeout; normal use keeps core::kConnectPhaseTimeoutMs.
    void setConnectTimeoutMs(int ms) { m_connectWatchdogInterval = qBound(200, ms, 60'000); }
    int connectTimeoutMs() const { return m_connectWatchdogInterval; }

    bool isConnected() const;
    bool isChannelReady(Channel channel) const;
    QString clientId() const { return m_id; }
    QString serverAddress() const;
    QList<PeerInfo> peers() const { return m_peers; }
    QString lastError() const { return m_lastError; }

    void requestPeerList();
    bool sendTo(const QString& toId, PeerMessageType type, const QByteArray& body,
                Channel channel = Channel::Control);
    // Zero-copy file-chunk send: assembles envelope + TransferData + frame
    // header into one buffer with a single reserve, avoiding the three deep
    // copies of the generic sendTo/encode/encodeFrame chain.
    bool sendFileData(const QString& toId, const QUuid& id, const QString& relativePath,
                      quint64 offset, quint64 totalSize, const QByteArray& data, quint64 sequence);

signals:
    void connected();
    void disconnected(const QString& reason);
    void peerListChanged(const QList<PeerInfo>& peers);
    void envelopeReceived(const Envelope& envelope, Channel channel);
    void errorOccurred(const QString& message);
    void log(const QString& message);

private slots:
    void onControlReadyRead() { processChannel(Channel::Control); }
    void onDataReadyRead() { processChannel(Channel::Data); }
    void onControlDisconnected() { onSocketDisconnected(Channel::Control); }
    void onDataDisconnected() { onSocketDisconnected(Channel::Data); }
    void onHeartbeat();
    void onReconnectTimer();
    void onConnectTimeout();

private:
    struct Link {
        QPointer<QTcpSocket> socket;
        FrameDecoder decoder;
        QByteArray challenge;
        bool registered = false;
        quint64 nextSequence = 1;
    };

    void processChannel(Channel channel);
    void handleFrame(Channel channel, const Frame& frame);
    bool sendFrame(Channel channel, MessageType type, const QByteArray& payload);
    void establishLinks();
    void tryReconnect();
    void onSocketDisconnected(Channel channel);
    void fail(const QString& reason, bool allowReconnect = false);
    void closeLinks(const QString& reason, bool allowReconnect);
    Link& link(Channel channel) { return channel == Channel::Control ? m_control : m_data; }

    QString m_host;
    quint16 m_port = 0;
    QString m_id;
    QString m_token;
    QString m_lastError;
    Link m_control;
    Link m_data;
    QList<PeerInfo> m_peers;
    QTimer m_heartbeatTimer;
    QTimer m_reconnectTimer;
    QTimer m_connectWatchdog;
    int m_connectWatchdogInterval = core::kConnectPhaseTimeoutMs;
    bool m_desiredConnection = false;
    bool m_emittedConnected = false;
    bool m_reconnectEnabled = core::kDefaultAutoReconnect;
    int m_reconnectIntervalMs = core::kDefaultReconnectIntervalMs;
    int m_reconnectMaxAttempts = core::kDefaultReconnectAttempts;
    int m_reconnectAttempts = 0;
};

} // namespace relayer::client
