#pragma once

#include "session_registry.h"

#include <QHash>
#include <QTcpServer>
#include <QTimer>

namespace relayer::server {

class ClientSession;

class RelayServer : public QTcpServer
{
    Q_OBJECT

public:
    explicit RelayServer(QObject* parent = nullptr);
    ~RelayServer() override;

    void setToken(QString token) { m_token = std::move(token); }
    QString token() const { return m_token; }

    bool start(const QHostAddress& address, quint16 port, QString* errorString = nullptr);
    void stop();

    int clientCount() const { return m_registry.clients().size(); }
    SessionRegistry& registry() { return m_registry; }
    const SessionRegistry& registry() const { return m_registry; }

signals:
    void log(const QString& message);

protected:
    void incomingConnection(qintptr socketDescriptor) override;

private slots:
    void onSessionClosed(ClientSession* session);
    void onSessionLog(const QString& message);
    void checkHeartbeats();

private:
    void broadcastPeerList();
    QString errorStringOrFallback() const;

    SessionRegistry m_registry;
    QHash<quint64, ClientSession*> m_sessions;
    QString m_token;
    quint64 m_nextSessionId = 1;
    QTimer* m_heartbeatTimer = nullptr;
    bool m_stopping = false;
};

} // namespace relayer::server
