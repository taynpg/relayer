#pragma once

#include "framecodec.h"
#include "messages.h"
#include "protocol.h"

#include <QElapsedTimer>
#include <QObject>
#include <QPointer>
#include <QTcpSocket>

namespace relayer::server {

using core::Channel;
using core::ErrorCode;
using core::Frame;
using core::FrameDecoder;
using core::MessageType;

class RelayServer;

// One ClientSession represents exactly one TCP connection. Each relayer client
// owns two of them (control and data); the registry pairs them by client id.
class ClientSession : public QObject
{
    Q_OBJECT

public:
    ClientSession(QTcpSocket* socket, RelayServer* server, quint64 internalId);

    quint64 internalId() const { return m_internalId; }
    QString clientId() const { return m_id; }
    QString displayName() const { return m_name; }
    Channel channel() const { return m_channel; }
    bool registered() const { return m_registered; }
    QString address() const;
    qint64 idleMs() const;

    void setIdentity(const QString& id, const QString& name, Channel channel);
    void markRegistered();
    void sendFrame(MessageType type, const QByteArray& payload);
    void closeWithError(ErrorCode code, const QString& detail = {});
    void close();

public slots:
    void onReadyRead();
    void onDisconnected();

signals:
    void closed(ClientSession* session);
    void log(const QString& message);

private:
    void handleFrame(const Frame& frame);
    void handleRegister(const QByteArray& payload);
    void handleSend(const QByteArray& payload, quint64 sequence);
    void sendError(ErrorCode code, const QString& detail, quint64 relatedSequence);
    void notifyClosed();

    QPointer<QTcpSocket> m_socket;
    RelayServer* m_server;
    quint64 m_internalId;
    quint64 m_nextSequence = 1;
    QByteArray m_challenge;
    QString m_id;
    QString m_name;
    Channel m_channel = Channel::Control;
    bool m_registered = false;
    bool m_closing = false;
    bool m_closedNotified = false;
    FrameDecoder m_decoder;
    QElapsedTimer m_lastActivity;
};

} // namespace relayer::server
