#include "relay_server.h"

#include "client_session.h"

#include <QHostAddress>

using namespace relayer::core;

namespace relayer::server {

RelayServer::RelayServer(QObject* parent)
    : QTcpServer(parent)
{
    m_heartbeatTimer = new QTimer(this);
    m_heartbeatTimer->setInterval(10'000);
    connect(m_heartbeatTimer, &QTimer::timeout, this, &RelayServer::checkHeartbeats);
    connect(&m_registry, &SessionRegistry::changed, this, &RelayServer::broadcastPeerList);
}

RelayServer::~RelayServer()
{
    stop();
}

bool RelayServer::start(const QHostAddress& address, quint16 port, QString* errorString)
{
    if (!listen(address, port)) {
        if (errorString)
            *errorString = errorStringOrFallback();
        return false;
    }
    m_stopping = false;
    m_heartbeatTimer->start();
    emit log(QStringLiteral("relayerd listening on %1:%2")
                 .arg(serverAddress().toString(), QString::number(serverPort())));
    emit log(m_token.isEmpty() ? QStringLiteral("authentication disabled (no --token)")
                               : QStringLiteral("authentication enabled (--token required)"));
    return true;
}

void RelayServer::stop()
{
    if (m_stopping && !isListening())
        return;
    m_stopping = true;
    m_heartbeatTimer->stop();

    const QList<ClientSession*> sessions = m_sessions.values();
    for (ClientSession* session : sessions) {
        session->sendFrame(MessageType::S2cError,
                           msg::encode(ErrorInfo { ErrorCode::ServerShuttingDown,
                                                   errorText(ErrorCode::ServerShuttingDown), 0 }));
        session->close();
    }
    close();
    emit log(QStringLiteral("relayerd stopped"));
}

void RelayServer::incomingConnection(qintptr socketDescriptor)
{
    if (m_stopping)
        return;

    auto* socket = new QTcpSocket(this);
    socket->setSocketDescriptor(socketDescriptor);
    if (socket->state() != QTcpSocket::ConnectedState) {
        socket->deleteLater();
        return;
    }

    auto* session = new ClientSession(socket, this, ++m_nextSessionId);
    m_sessions.insert(session->internalId(), session);
    connect(session, &ClientSession::closed, this, &RelayServer::onSessionClosed);
    connect(session, &ClientSession::log, this, &RelayServer::onSessionLog);
    emit log(QStringLiteral("connection from %1").arg(session->address()));
}

void RelayServer::onSessionClosed(ClientSession* session)
{
    if (!m_sessions.contains(session->internalId()))
        return;
    m_registry.remove(session);
    m_sessions.remove(session->internalId());
    emit log(QStringLiteral("[%1] disconnected").arg(session->clientId().isEmpty()
                                                     ? session->address()
                                                     : session->clientId()));
    session->deleteLater();
}

void RelayServer::onSessionLog(const QString& message)
{
    emit log(message);
}

void RelayServer::checkHeartbeats()
{
    for (ClientSession* session : m_sessions.values()) {
        if (session->idleMs() > kConnectionTimeoutMs) {
            emit log(QStringLiteral("[%1] heartbeat timeout, closing")
                         .arg(session->clientId().isEmpty() ? session->address()
                                                            : session->clientId()));
            session->close();
        }
    }
}

void RelayServer::broadcastPeerList()
{
    if (m_stopping)
        return;
    const QByteArray payload = msg::encode(m_registry.peerList());
    for (const RegisteredClient& entry : m_registry.clients()) {
        if (entry.control)
            entry.control->sendFrame(MessageType::S2cPeerList, payload);
    }
}

QString RelayServer::errorStringOrFallback() const
{
    const QString text = errorString();
    return text.isEmpty() ? QStringLiteral("failed to listen") : text;
}

} // namespace relayer::server
