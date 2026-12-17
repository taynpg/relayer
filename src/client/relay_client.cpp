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
    m_connectWatchdog.setSingleShot(true);
    connect(&m_connectWatchdog, &QTimer::timeout, this, &RelayClient::onConnectTimeout);
}

RelayClient::~RelayClient()
{
    m_desiredConnection = false;
    disconnectFromServer();
}

void RelayClient::setReconnectPolicy(bool enabled, int intervalMs, int maxAttempts)
{
    m_reconnectEnabled = enabled;
    m_reconnectIntervalMs = qBound(500, intervalMs, 10 * 60 * 1000);
    m_reconnectMaxAttempts = qBound(0, maxAttempts, 999);
    // Disabling while a retry is pending must take effect immediately.
    if (!enabled)
        m_reconnectTimer.stop();
    else if (m_reconnectTimer.isActive())
        m_reconnectTimer.setInterval(m_reconnectIntervalMs);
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
    m_reconnectAttempts = 0;

    if (!m_desiredConnection) {
        emit errorOccurred(QStringLiteral("client id must not be empty"));
        return;
    }

    establishLinks();
    emit log(QStringLiteral("connecting to %1:%2 as %3").arg(m_host, QString::number(m_port), m_id));
}

void RelayClient::establishLinks()
{
    for (Channel channel : { Channel::Control, Channel::Data }) {
        Link& current = link(channel);
        auto* socket = new QTcpSocket(this);
        // Match the relay's socket tuning. Without a large send buffer an 8 MiB
        // window is chopped into kernel-default-sized writes, each needing its
        // own event-loop turn; Nagle also delays small acks behind data.
        socket->setSocketOption(QAbstractSocket::SendBufferSizeSocketOption, 8 * 1024 * 1024);
        socket->setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, 8 * 1024 * 1024);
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
    // A socket that never connects (Windows leaves loopback connects with no
    // listener stuck in ConnectingState) emits neither connected nor
    // disconnected. The watchdog forces that attempt to fail so retries keep
    // advancing instead of freezing at "1/3" forever.
    m_connectWatchdog.start(m_connectWatchdogInterval);
}

void RelayClient::disconnectFromServer()
{
    m_desiredConnection = false;
    m_reconnectTimer.stop();
    m_connectWatchdog.stop();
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

bool RelayClient::sendFileData(const QString& toId, const QUuid& id,
                               const QString& relativePath, quint64 offset,
                               quint64 totalSize, const QByteArray& data, quint64 sequence)
{
    Link& current = m_data;
    if (!isChannelReady(Channel::Data) || toId.isEmpty())
        return false;

    // One allocation for the whole wire frame: 24-byte header + envelope
    // prefix + TransferData prefix + raw chunk. writeRawData appends straight
    // into the reserved buffer, so the 4 MiB chunk is copied exactly once
    // (into the socket by QTcpSocket::write).
    const QByteArray from = m_id.toUtf8();
    const QByteArray to = toId.toUtf8();
    const QByteArray path = relativePath.toUtf8();
    const qsizetype headerSize = core::kHeaderSize;
    const qsizetype estimate = headerSize + 8 + from.size() + 4 + to.size() + 2
            + 4 + static_cast<qsizetype>(sizeof(QUuid)) + 4 + path.size() + 8 + 8 + 4
            + data.size() + 8;

    QByteArray wire;
    wire.reserve(estimate);
    QDataStream out(&wire, QIODevice::WriteOnly | QIODevice::Append);
    out.setByteOrder(QDataStream::BigEndian);

    // Frame header (filled after we know the payload length).
    out << core::kMagic << core::kProtocolVersion
        << static_cast<quint16>(MessageType::C2sSend)
        << static_cast<quint32>(0) << current.nextSequence
        << static_cast<quint32>(0);

    // Envelope prefix: fromId, toId, type (body blob length written below).
    out << static_cast<quint32>(from.size());
    out.writeRawData(from.constData(), from.size());
    out << static_cast<quint32>(to.size());
    out.writeRawData(to.constData(), to.size());
    out << static_cast<quint16>(PeerMessageType::FileData);
    const qsizetype bodyLenOffset = wire.size();
    out << static_cast<quint32>(0); // body length placeholder

    // TransferData body.
    out << id;
    out << static_cast<quint32>(path.size());
    out.writeRawData(path.constData(), path.size());
    out << offset << totalSize;
    out << static_cast<quint32>(data.size());
    out.writeRawData(data.constData(), data.size());
    out << sequence;

    // Patch frame payload length and Envelope body length in place.
    const quint32 bodyLen = static_cast<quint32>(wire.size()
                                                 - bodyLenOffset - 4);
    const quint32 payloadLen = static_cast<quint32>(wire.size() - headerSize);
    auto patchU32 = [&wire](qsizetype at, quint32 value) {
        wire[at] = static_cast<char>((value >> 24) & 0xFF);
        wire[at + 1] = static_cast<char>((value >> 16) & 0xFF);
        wire[at + 2] = static_cast<char>((value >> 8) & 0xFF);
        wire[at + 3] = static_cast<char>(value & 0xFF);
    };
    patchU32(8, payloadLen);
    patchU32(bodyLenOffset, bodyLen);

    current.socket->write(wire);
    return true;
}

void RelayClient::processChannel(Channel channel)
{
    Link& current = link(channel);
    if (!current.socket)
        return;

    while (current.socket->bytesAvailable() > 0) {
        current.decoder.feed(current.socket->readAll()); // rvalue -> move overload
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
        if (isConnected())
            m_connectWatchdog.stop();
        if (!m_emittedConnected && isConnected()) {
            m_emittedConnected = true;
            if (m_reconnectAttempts > 0)
                emit log(QStringLiteral("reconnected to %1:%2 after %3 attempt(s)")
                             .arg(m_host, QString::number(m_port))
                             .arg(m_reconnectAttempts));
            m_reconnectAttempts = 0;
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
        // View decoding avoids copying the 4 MiB file body. envelopeReceived
        // is a direct, synchronous signal: handlers consume the view before
        // the decoder buffer is reused on the next feed().
        if (!msg::decodeView(frame.payload, &envelope)) {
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

    // A host name that the OS cannot resolve still disconnects like any other
    // failure; without this check the only clue is "connection lost". Make
    // name-resolution failures explicit, since the address box accepts host
    // names (NetBIOS, DNS, mDNS) as well as literal IPs.
    QTcpSocket* socket = link(channel).socket.data();
    if (socket && socket->error() == QAbstractSocket::HostNotFoundError) {
        fail(hostResolutionError(m_host), true);
        return;
    }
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
    tryReconnect();
}

void RelayClient::onConnectTimeout()
{
    if (!m_desiredConnection || isConnected())
        return;
    // The connect attempt produced neither a successful handshake nor a
    // disconnected signal (e.g. Windows loopback with no listener). Treat it
    // exactly like a dropped connection: abort the half-open sockets and let
    // closeLinks() schedule/advance the next retry.
    emit log(QStringLiteral("连接超时：%1:%2 未在 %3 ms 内完成握手")
                 .arg(m_host, QString::number(m_port))
                 .arg(m_connectWatchdogInterval));
    closeLinks(QStringLiteral("connect timeout"), true);
}

void RelayClient::tryReconnect()
{
    if (!m_desiredConnection || !m_reconnectEnabled)
        return;
    // Attempts are counted per outage; a successful connection resets them.
    // maxAttempts == 0 means keep trying for as long as the user wants a
    // connection (unattended CLI use case).
    if (m_reconnectMaxAttempts > 0 && m_reconnectAttempts >= m_reconnectMaxAttempts) {
        m_desiredConnection = false;
        const QString reason = QStringLiteral("自动重连失败：已尝试 %1 次，仍未连上 %2:%3")
                                   .arg(m_reconnectMaxAttempts)
                                   .arg(m_host, QString::number(m_port));
        emit errorOccurred(reason);
        emit log(reason);
        return;
    }

    ++m_reconnectAttempts;
    emit log(QStringLiteral("自动重连 %1/%2 → %3:%4")
                 .arg(m_reconnectAttempts)
                 .arg(m_reconnectMaxAttempts > 0
                          ? QString::number(m_reconnectMaxAttempts)
                          : QStringLiteral("∞"))
                 .arg(m_host, QString::number(m_port)));
    establishLinks();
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
    m_connectWatchdog.stop();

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

    if (allowReconnect && m_desiredConnection && m_reconnectEnabled
        && !m_reconnectTimer.isActive())
        m_reconnectTimer.start(m_reconnectIntervalMs);
}

} // namespace relayer::client
