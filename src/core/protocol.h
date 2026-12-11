#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QString>
#include <QtCore/QtGlobal>

namespace relayer::core {

// Wire format: every frame starts with a fixed 24-byte big-endian header:
//
//   offset  size  field
//   0       4     magic  ("RLYR", 0x524C5952)
//   4       2     version
//   6       2     message type
//   8       4     payload length
//   12      8     sequence number (per connection, starts at 1)
//   20      4     reserved (must be 0)
//
// Payload layout is defined per message type in messages.h. All multi-byte
// integers and string lengths are big-endian so the protocol is independent
// of host byte order.

inline constexpr quint32 kMagic = 0x524C5952u;
inline constexpr quint16 kProtocolVersion = 1;
inline constexpr qsizetype kHeaderSize = 24;
inline constexpr quint32 kMaxPayloadSize = 64u * 1024u * 1024u;
inline constexpr quint32 kMaxStringBytes = 4096;
inline constexpr quint16 kDefaultPort = 9123;
inline constexpr int kHeartbeatIntervalMs = 15'000;
inline constexpr int kConnectionTimeoutMs = 45'000;
inline constexpr int kChunkSize = 256 * 1024;

enum class Channel : quint8 {
    Control = 1,
    Data = 2,
};

enum class MessageType : quint16 {
    Invalid = 0,

    S2cChallenge = 10,       // server -> client, random nonce
    C2sRegister = 11,        // client -> server, identity + HMAC(nonce)
    S2cRegisterAck = 12,     // server -> client, ok/error

    C2sPing = 20,            // both directions carry a client timestamp
    S2cPong = 21,

    C2sPeerListRequest = 30, // control channel only
    S2cPeerList = 31,
    S2cPeerJoined = 32,
    S2cPeerLeft = 33,

    C2sSend = 40,            // relay an envelope to another client
    S2cDeliver = 41,

    S2cError = 50,
    C2sBye = 60,
};

// Peer-level message types travel inside a RelayEnvelope. The server never
// inspects them; it only routes by toId on the same channel kind.
enum class PeerMessageType : quint16 {
    Invalid = 0,
    Hello = 1,
    EchoRequest = 2,
    EchoResponse = 3,

    ListDirRequest = 10,
    ListDirResponse = 11,
    CreateDirRequest = 12,
    CreateDirResponse = 13,
    RenameRequest = 14,
    RenameResponse = 15,
    DeleteRequest = 16,
    DeleteResponse = 17,
    FileInfoRequest = 18,
    FileInfoResponse = 19,

    FileOffer = 20,
    FileAccept = 21,
    FileData = 22,
    FileEnd = 23,
    FileCancel = 24,

    TaskRequest = 30,
    TaskResponse = 31,

    Error = 99,
};

struct Frame {
    MessageType type = MessageType::Invalid;
    quint64 sequence = 0;
    QByteArray payload;
};

// Returns an empty byte array if the payload exceeds kMaxPayloadSize.
QByteArray encodeFrame(const Frame& frame);

QString typeName(MessageType type);
QString typeName(PeerMessageType type);
QString typeName(Channel channel);
QString applicationVersion();

} // namespace relayer::core
