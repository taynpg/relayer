#include "client_session.h"

#include "auth.h"
#include "relay_server.h"
#include "session_registry.h"

#include <QtCore/QMetaObject>

using namespace relayer::core;

namespace relayer::server {

namespace {
// Hard backstop: even with end-to-end acks, a broken/malicious peer that never
// reads could still grow a socket's queued bytes. Refuse to relay more once a
// connection is this far behind and drop it, rather than buffer without bound.
constexpr qint64 kMaxQueuedWriteBytes = 160 * 1024 * 1024;
} // namespace

ClientSession::ClientSession(QTcpSocket* socket, RelayServer* server, quint64 internalId)
    : m_socket(socket)
    , m_server(server)
    , m_internalId(internalId)
{
    socket->setParent(this);
    // Match relayFile's transport tuning: a larger kernel buffer avoids the
    // tiny-window throughput ceiling, and disabling Nagle keeps small control
    // frames (acks, cancel, end) from stalling behind unacked data segments.
    socket->setSocketOption(QAbstractSocket::SendBufferSizeSocketOption, 8 * 1024 * 1024);
    socket->setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, 8 * 1024 * 1024);
    socket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
    connect(socket, &QTcpSocket::readyRead, this, &ClientSession::onReadyRead);
    connect(socket, &QTcpSocket::disconnected, this, &ClientSession::onDisconnected);

    m_lastActivity.start();
    m_challenge = randomNonce();
    Challenge challenge;
    challenge.nonce = m_challenge;
    challenge.authRequired = !server->token().isEmpty();
    sendFrame(MessageType::S2cChallenge, msg::encode(challenge));
}

QString ClientSession::address() const
{
    if (!m_socket)
        return {};
    return QStringLiteral("%1:%2").arg(m_socket->peerAddress().toString(),
                                        QString::number(m_socket->peerPort()));
}

qint64 ClientSession::idleMs() const
{
    return m_lastActivity.elapsed();
}

void ClientSession::setIdentity(const QString& id, Channel channel)
{
    m_id = id;
    m_channel = channel;
}

void ClientSession::markRegistered()
{
    m_registered = true;
    m_challenge.clear();
}

void ClientSession::sendFrame(MessageType type, const QByteArray& payload)
{
    if (!m_socket || m_closing)
        return;
    Frame frame;
    frame.type = type;
    frame.sequence = m_nextSequence++;
    frame.payload = payload;
    const QByteArray bytes = encodeFrame(frame);
    if (bytes.isEmpty()) {
        emit log(QStringLiteral("frame too large to send, type=%1").arg(typeName(type)));
        return;
    }
    // Control/management frames are tiny and must always be deliverable; only
    // gate the bulk data frames that can actually pile up. The peer's acks
    // normally keep this near zero, so hitting the cap means it stopped reading.
    const bool bulk = (type == MessageType::S2cDeliver);
    if (bulk && m_socket->bytesToWrite() + bytes.size() > kMaxQueuedWriteBytes) {
        emit log(QStringLiteral("[%1] 转发积压超限(%2 B)，断线以保护中转服务")
                     .arg(m_id.isEmpty() ? address() : m_id)
                     .arg(m_socket->bytesToWrite()));
        close();
        return;
    }
    m_socket->write(bytes);
}

void ClientSession::sendError(ErrorCode code, const QString& detail, quint64 relatedSequence)
{
    ErrorInfo info;
    info.code = code;
    info.text = detail.isEmpty() ? errorText(code) : detail;
    info.relatedSequence = relatedSequence;
    sendFrame(MessageType::S2cError, msg::encode(info));
    emit log(QStringLiteral("[%1] error: %2").arg(m_id.isEmpty() ? address() : m_id, info.text));
}

void ClientSession::closeWithError(ErrorCode code, const QString& detail)
{
    sendError(code, detail, 0);
    close();
}

void ClientSession::close()
{
    if (m_closing)
        return;
    m_closing = true;
    if (m_socket) {
        m_socket->flush();
        m_socket->disconnectFromHost();
        if (m_socket->state() == QTcpSocket::UnconnectedState)
            QMetaObject::invokeMethod(this, &ClientSession::notifyClosed, Qt::QueuedConnection);
    } else {
        notifyClosed();
    }
}

void ClientSession::notifyClosed()
{
    if (m_closedNotified)
        return;
    m_closedNotified = true;
    emit closed(this);
}

void ClientSession::onReadyRead()
{
    if (!m_socket || m_closing)
        return;

    while (m_socket->bytesAvailable() > 0) {
        m_decoder.feed(m_socket->readAll()); // rvalue -> move overload
        Frame frame;
        while (m_decoder.next(&frame)) {
            m_lastActivity.restart();
            handleFrame(frame);
            if (m_closing)
                return;
        }
    }

    if (m_decoder.hasError())
        closeWithError(ErrorCode::ProtocolError, m_decoder.errorString());
}

void ClientSession::onDisconnected()
{
    notifyClosed();
}

void ClientSession::handleFrame(const Frame& frame)
{
    if (!m_registered && frame.type != MessageType::C2sRegister) {
        closeWithError(ErrorCode::Unauthorized, QStringLiteral("register required"));
        return;
    }

    switch (frame.type) {
    case MessageType::C2sRegister:
        if (m_registered) {
            sendError(ErrorCode::BadRequest, QStringLiteral("already registered"), frame.sequence);
            return;
        }
        handleRegister(frame.payload);
        break;

    case MessageType::C2sPing:
        sendFrame(MessageType::S2cPong, frame.payload);
        break;

    case MessageType::C2sPeerListRequest:
        if (m_channel != Channel::Control) {
            sendError(ErrorCode::InvalidChannel, QStringLiteral("peer list is control-only"), frame.sequence);
            return;
        }
        sendFrame(MessageType::S2cPeerList, msg::encode(m_server->registry().peerList()));
        break;

    case MessageType::C2sSend:
        handleSend(frame.payload, frame.sequence);
        break;

    case MessageType::C2sBye:
        close();
        break;

    default:
        sendError(ErrorCode::BadRequest,
                  QStringLiteral("unexpected message %1").arg(typeName(frame.type)),
                  frame.sequence);
        break;
    }
}

void ClientSession::handleRegister(const QByteArray& payload)
{
    Register reg;
    if (m_challenge.isEmpty() || !msg::decode(payload, &reg)) {
        closeWithError(ErrorCode::BadRequest, QStringLiteral("malformed register"));
        return;
    }

    const QString id = reg.id.trimmed();
    if (id.isEmpty() || id.size() > 128) {
        closeWithError(ErrorCode::BadRequest, QStringLiteral("invalid client id"));
        return;
    }

    // Token authentication is optional: an unconfigured server accepts any
    // client, and only verifies the HMAC when it has a token of its own.
    if (!m_server->token().isEmpty()) {
        const QByteArray expected = makeTokenHmac(m_challenge, m_server->token());
        if (!constantTimeEquals(reg.hmac, expected)) {
            closeWithError(ErrorCode::Unauthorized);
            return;
        }
    }

    setIdentity(id, reg.channel);
    if (!m_server->registry().add(this)) {
        closeWithError(ErrorCode::DuplicateId);
        return;
    }

    markRegistered();
    sendFrame(MessageType::S2cRegisterAck,
              msg::encode(RegisterAck { true, {}, applicationVersion() }));
    emit log(QStringLiteral("[%1] registered (%2, %3)")
                 .arg(id, typeName(reg.channel), address()));
}

void ClientSession::handleSend(const QByteArray& payload, quint64 sequence)
{
    // Only the routing prefix is needed. Decoding the whole Envelope copied the
    // 4 MiB body, re-encoding copied it again, then encodeFrame copied a third
    // time — three 4 MiB copies per chunk on the relay hot path alone.
    EnvelopeRoute route;
    if (!msg::decodeEnvelopeRoute(payload, &route)) {
        sendError(ErrorCode::BadRequest, QStringLiteral("malformed envelope"), sequence);
        return;
    }
    // A client may address itself: the server loops the frame back on the same
    // channel, which lets a peer browse its own files through the relay.
    if (route.toId.isEmpty() || route.type == PeerMessageType::Invalid) {
        sendError(ErrorCode::BadRequest, QStringLiteral("invalid envelope target"), sequence);
        return;
    }

    ClientSession* target = m_server->registry().find(route.toId, m_channel);
    if (!target) {
        const ErrorCode code = m_server->registry().contains(route.toId)
                ? ErrorCode::PeerHasNoDataChannel
                : ErrorCode::PeerOffline;
        sendError(code, {}, sequence);
        return;
    }

    // The recipient must never be able to trust a self-declared fromId. When
    // the declared id already matches this session's registered id (the normal
    // case), the payload is already correct — forward it verbatim with zero
    // body copies. Only a spoofed fromId needs the slow re-encode path.
    if (route.fromId == m_id) {
        target->sendFrame(MessageType::S2cDeliver, payload);
        return;
    }
    Envelope envelope;
    if (!msg::decode(payload, &envelope)) {
        sendError(ErrorCode::BadRequest, QStringLiteral("malformed envelope"), sequence);
        return;
    }
    envelope.fromId = m_id;
    target->sendFrame(MessageType::S2cDeliver, msg::encode(envelope));
}

} // namespace relayer::server
