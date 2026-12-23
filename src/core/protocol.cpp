#include "protocol.h"

#include <QtCore/QDataStream>
#include <QtCore/QIODevice>

namespace relayer::core {

QByteArray encodeFrame(const Frame& frame)
{
    if (static_cast<quint64>(frame.payload.size()) > kMaxPayloadSize)
        return {};

    QByteArray bytes;
    bytes.reserve(kHeaderSize + frame.payload.size());
    QDataStream out(&bytes, QIODevice::WriteOnly);
    out.setByteOrder(QDataStream::BigEndian);
    out << kMagic
        << kProtocolVersion
        << static_cast<quint16>(frame.type)
        << static_cast<quint32>(frame.payload.size())
        << frame.sequence
        << static_cast<quint32>(0);
    out.writeRawData(frame.payload.constData(), frame.payload.size());
    return bytes;
}

QString typeName(MessageType type)
{
    switch (type) {
    case MessageType::S2cChallenge: return QStringLiteral("S2C_CHALLENGE");
    case MessageType::C2sRegister: return QStringLiteral("C2S_REGISTER");
    case MessageType::S2cRegisterAck: return QStringLiteral("S2C_REGISTER_ACK");
    case MessageType::C2sPing: return QStringLiteral("C2S_PING");
    case MessageType::S2cPong: return QStringLiteral("S2C_PONG");
    case MessageType::C2sPeerListRequest: return QStringLiteral("C2S_PEER_LIST_REQ");
    case MessageType::S2cPeerList: return QStringLiteral("S2C_PEER_LIST");
    case MessageType::S2cPeerJoined: return QStringLiteral("S2C_PEER_JOINED");
    case MessageType::S2cPeerLeft: return QStringLiteral("S2C_PEER_LEFT");
    case MessageType::C2sSend: return QStringLiteral("C2S_SEND");
    case MessageType::S2cDeliver: return QStringLiteral("S2C_DELIVER");
    case MessageType::S2cError: return QStringLiteral("S2C_ERROR");
    case MessageType::C2sBye: return QStringLiteral("C2S_BYE");
    case MessageType::Invalid: break;
    }
    return QStringLiteral("INVALID");
}

QString typeName(PeerMessageType type)
{
    switch (type) {
    case PeerMessageType::Hello: return QStringLiteral("HELLO");
    case PeerMessageType::EchoRequest: return QStringLiteral("ECHO_REQ");
    case PeerMessageType::EchoResponse: return QStringLiteral("ECHO_RESP");
    case PeerMessageType::ListDirRequest: return QStringLiteral("LIST_DIR_REQ");
    case PeerMessageType::ListDirResponse: return QStringLiteral("LIST_DIR_RESP");
    case PeerMessageType::CreateDirRequest: return QStringLiteral("MKDIR_REQ");
    case PeerMessageType::CreateDirResponse: return QStringLiteral("MKDIR_RESP");
    case PeerMessageType::RenameRequest: return QStringLiteral("RENAME_REQ");
    case PeerMessageType::RenameResponse: return QStringLiteral("RENAME_RESP");
    case PeerMessageType::DeleteRequest: return QStringLiteral("DELETE_REQ");
    case PeerMessageType::DeleteResponse: return QStringLiteral("DELETE_RESP");
    case PeerMessageType::FileInfoRequest: return QStringLiteral("FILE_INFO_REQ");
    case PeerMessageType::FileInfoResponse: return QStringLiteral("FILE_INFO_RESP");
    case PeerMessageType::FileOffer: return QStringLiteral("FILE_OFFER");
    case PeerMessageType::FileAccept: return QStringLiteral("FILE_ACCEPT");
    case PeerMessageType::FileData: return QStringLiteral("FILE_DATA");
    case PeerMessageType::FileEnd: return QStringLiteral("FILE_END");
    case PeerMessageType::FileCancel: return QStringLiteral("FILE_CANCEL");
    case PeerMessageType::FileAck: return QStringLiteral("FILE_ACK");
    case PeerMessageType::FileProbeRequest: return QStringLiteral("FILE_PROBE_REQ");
    case PeerMessageType::FileProbeResponse: return QStringLiteral("FILE_PROBE_RESP");
    case PeerMessageType::FileAbandon: return QStringLiteral("FILE_ABANDON");
    case PeerMessageType::TaskRequest: return QStringLiteral("TASK_REQ");
    case PeerMessageType::TaskResponse: return QStringLiteral("TASK_RESP");
    case PeerMessageType::RootsRequest: return QStringLiteral("ROOTS_REQ");
    case PeerMessageType::RootsResponse: return QStringLiteral("ROOTS_RESP");
    case PeerMessageType::Error: return QStringLiteral("PEER_ERROR");
    case PeerMessageType::Invalid: break;
    }
    // Print the numeric value for unknown peer types: an older peer will
    // decode a newer message as UNKNOWN(26) instead of a misleading INVALID,
    // which makes version mismatches obvious in the log.
    return QStringLiteral("UNKNOWN(%1)").arg(static_cast<int>(type));
}

QString typeName(Channel channel)
{
    switch (channel) {
    case Channel::Control: return QStringLiteral("control");
    case Channel::Data: return QStringLiteral("data");
    }
    return QStringLiteral("unknown");
}

QString applicationVersion()
{
    // Defined by relayer_core's PUBLIC compile definition from project(VERSION)
    // in CMakeLists.txt. Wire messages keep the semantic version so a peer's
    // version remains easy to compare; UI banners add buildRevision() below.
#ifndef RELAYER_VERSION
#define RELAYER_VERSION "0.0.0"
#endif
    return QStringLiteral(RELAYER_VERSION);
}

QString buildRevision()
{
#ifndef RELAYER_COMMIT
#define RELAYER_COMMIT "unknown"
#endif
    return QStringLiteral(RELAYER_COMMIT);
}

QString versionWithRevision()
{
    const QString revision = buildRevision();
    return revision.isEmpty() ? applicationVersion()
                              : QStringLiteral("%1 %2").arg(applicationVersion(), revision);
}

} // namespace relayer::core
