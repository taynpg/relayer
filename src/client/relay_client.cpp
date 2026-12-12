#include "relay_client.h"

#include "auth.h"

#include <QtCore/QDateTime>

using namespace relayer::core;

namespace relayer::client {

RelayClient::RelayClient(QObject* parent)
    : QObject(parent)
{
    m_heartbeatTimer.setInterval(kHeartbeatIntervalMs);
    connect(&m_heartbeatTimer, &QTimer::timeout, this, &RelayClient::onHeartbeat);
    m_reconnectTimer.setSingleShot(true);
    connect(&m_reconnectTimer, &QTimer::timeout, this, &RelayClient::onReconnectTimer);
}

RelayClient::~RelayClient()
{
    m_desiredConnection = false;
    disconnectFromServer();
}

void RelayClient::connectToServer(const QString& host, quint16 port, const QString& id,
                                  const QString& token)
{
    closeLinks({}, false);
    m_reconnectTimer.stop();

    m_host = host;
    m_port = port;
    m_id = id.trimmed();
    m_token = token;
    m_lastError.clear();
    m_desiredConnection = !m_id.isEmpty();

    if (!m_desiredConnection) {
        emit errorOccurred(QStringLiteral("client id must not be empty"));
        return;
    }

    for (Channel channel : { Channel::Control, Channel::Data }) {
        Link& current = link(channel);
        auto* socket = new QTcpSocket(this);
        // Match the relay's socket tuning. Without a large send buffer an 8 MiB
        // window is chopped into kernel-default-sized writes, each needing its
        // own event-loop turn; Nagle also delays small acks behind data.
        socket->setSocketOption(QAbstractSocket::SendBufferSizeSocketOption, 4 * 1024 * 1024);
        socket->setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, 4 * 1024 * 1024);
        socket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
        current.socket = socket;
        current.decoder = FrameDecoder();
        current.challenge.clear();
        current.registered = false;
        current.nextSequence = 1;

        if (channel == Channel::Control) {
            connect(socket, &QTcpSocket::readyRead, this, &RelayClient::onControlReadyRead);
            connect(socket, &QTcpSocket::disconnected, this, &RelayClient::onControlDisconnected);
        } else {
            connect(socket, &QTcpSocket::readyRead, this, &RelayClient::onDataReadyRead);
            connect(socket, &QTcpSocket::disconnected, this, &RelayClient::onDataDisconnected);
        }
        socket->connectToHost(m_host, m_port);
    }

    m_heartbeatTimer.start();
    emit log(QStringLiteral("connecting to %1:%2 as %3").arg(m_host, QString::number(m_port), m_id));
}

void RelayClient::disconnectFromServer()
{
    m_desiredConnection = false;
    m_reconnectTimer.stop();
    closeLinks(QStringLiteral("disconnected"), false);
}

bool RelayClient::isConnected() const
{
    return m_control.registered && m_data.registered;
}

bool RelayClient::isChannelReady(Channel channel) const
{
    const Link& current = channel == Channel::Control ? m_control : m_data;
    return current.registered && current.socket && current.socket->state() == QTcpSocket::ConnectedState;
}

QString RelayClient::serverAddress() const
{
    return QStringLiteral("%1:%2").arg(m_host, QString::number(m_port));
}

void RelayClient::requestPeerList()
{
    if (isChannelReady(Channel::Control))
        sendFrame(Channel::Control, MessageType::C2sPeerListRequest, {});
}

bool RelayClient::sendTo(const QString& toId, PeerMessageType type, const QByteArray& body,
                         Channel channel)
{
    if (!isChannelReady(channel) || toId.isEmpty() || type == PeerMessageType::Invalid)
        return false;

    Envelope envelope;
    envelope.fromId = m_id;
    envelope.toId = toId;
    envelope.type = type;
    envelope.body = body;
    const QByteArray payload = msg::encode(envelope);
    if (payload.isEmpty())
        return false;
    return sendFrame(channel, MessageType::C2sSend, payload);
}

void RelayClient::processChannel(Channel channel)
{
    Link& current = link(channel);
    if (!current.socket)
        return;

    while (current.socket->bytesAvailable() > 0) {
        current.decoder.feed(current.socket->readAll());
        Frame frame;
        while (current.decoder.next(&frame)) {
            handleFrame(channel, frame);
            if (!current.socket)
                return;
        }
    }

    if (current.decoder.hasError())
        fail(QStringLiteral("protocol error (%1): %2")
                 .arg(typeName(channel), current.decoder.errorString()));
}

void RelayClient::handleFrame(Channel channel, const Frame& frame)
{
    Link& current = link(channel);
    switch (frame.type) {
    case MessageType::S2cChallenge: {
        Challenge challenge;
        if (!msg::decode(frame.payload, &challenge)) {
            fail(QStringLiteral("malformed challenge"));
            return;
        }
        current.challenge = challenge.nonce;
        Register reg;
        reg.channel = channel;
        reg.id = m_id;
        reg.clientVersion = applicationVersion();
        // Only authenticate when the server actually requires a token.
        reg.hmac = challenge.authRequired ? makeTokenHmac(challenge.nonce, m_token)
                                          : QByteArray();
        const QByteArray payload = msg::encode(reg);
        if (payload.isEmpty() || !sendFrame(channel, MessageType::C2sRegister, payload))
            fail(QStringLiteral("failed to send register"));
        break;
    }

    case MessageType::S2cRegisterAck: {
        RegisterAck ack;
        if (!msg::decode(frame.payload, &ack)) {
            fail(QStringLiteral("malformed register ack"));
            return;
        }
        if (!ack.ok) {
            fail(ack.error.isEmpty() ? QStringLiteral("registration rejected") : ack.error);
            return;
        }
        if (current.registered)
            return;
        current.registered = true;
        emit log(QStringLiteral("%1 channel registered").arg(typeName(channel)));
        if (!m_emittedConnected && isConnected()) {
            m_emittedConnected = true;
            emit connected();
            requestPeerList();
        }
        break;
    }

    case MessageType::S2cPeerList: {
        PeerList list;
        if (!msg::decode(frame.payload, &list)) {
            emit errorOccurred(QStringLiteral("malformed peer list"));
            return;
        }
        m_peers = list.peers;
        emit peerListChanged(m_peers);
        break;
    }

    case MessageType::S2cDeliver: {
        Envelope envelope;
        if (!msg::decode(frame.payload, &envelope)) {
            emit errorOccurred(QStringLiteral("malformed envelope"));
            return;
        }
        emit envelopeReceived(envelope, channel);
        break;
    }

    case MessageType::S2cError: {
        ErrorInfo info;
        if (!msg::decode(frame.payload, &info)) {
            fail(QStringLiteral("malformed server error"));
            return;
        }
        m_lastError = info.text;
        emit errorOccurred(info.text);
        emit log(QStringLiteral("server error: %1").arg(info.text));
        if (info.code == ErrorCode::Unauthorized || info.code == ErrorCode::DuplicateId
            || info.code == ErrorCode::ProtocolError || info.code == ErrorCode::BadRequest)
            fail(info.text);
        break;
    }

    case MessageType::S2cPong:
        break;

    default:
        emit log(QStringLiteral("unexpected server frame %1").arg(typeName(frame.type)));
        break;
    }
}

bool RelayClient::sendFrame(Channel channel, MessageType type, const QByteArray& payload)
{
    Link& current = link(channel);
    if (!current.socket || current.socket->state() != QTcpSocket::ConnectedState)
        return false;
    Frame frame;
    frame.type = type;
    frame.sequence = current.nextSequence++;
    frame.payload = payload;
    const QByteArray bytes = encodeFrame(frame);
    if (bytes.isEmpty())
        return false;
    current.socket->write(bytes);
    return true;
}

void RelayClient::onSocketDisconnected(Channel channel)
{
    if (!m_desiredConnection)
        return;
    closeLinks(QStringLiteral("connection lost (%1)").arg(typeName(channel)), true);
}

void RelayClient::onHeartbeat()
{
    if (!m_desiredConnection)
        return;
    for (Channel channel : { Channel::Control, Channel::Data }) {
        if (isChannelReady(channel))
            sendFrame(channel, MessageType::C2sPing, msg::encodeTimestamp(quint64(QDateTime::currentMSecsSinceEpoch())));
    }
}

void RelayClient::onReconnectTimer()
{
    if (m_desiredConnection)
        connectToServer(m_host, m_port, m_id, m_token);
}

void RelayClient::fail(const QString& reason, bool allowReconnect)
{
    m_lastError = reason;
    emit errorOccurred(reason);
    emit log(QStringLiteral("connection failed: %1").arg(reason));
    closeLinks(reason, allowReconnect);
}

void RelayClient::closeLinks(const QString& reason, bool allowReconnect)
{
    const bool wasConnected = m_emittedConnected;
    m_heartbeatTimer.stop();

    for (Channel channel : { Channel::Control, Channel::Data }) {
        Link& current = link(channel);
        if (current.socket) {
            QTcpSocket* socket = current.socket.data();
            disconnect(socket, nullptr, this, nullptr);
            socket->abort();
            socket->deleteLater();
            current.socket.clear();
        }
        current.decoder = FrameDecoder();
        current.challenge.clear();
        current.registered = false;
        current.nextSequence = 1;
    }

    m_peers.clear();
    m_emittedConnected = false;
    if (!allowReconnect)
        m_desiredConnection = false;

    if (wasConnected)
        emit disconnected(reason);

    if (allowReconnect && m_desiredConnection && !m_reconnectTimer.isActive())
        m_reconnectTimer.start(3000);
}

} // namespace relayer::client
