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
inline constexpr quint16 kDefaultPort = 9868;
inline constexpr int kHeartbeatIntervalMs = 15'000;
inline constexpr int kConnectionTimeoutMs = 45'000;
// Larger chunks amortise per-frame encode/decode, socket writes, disk writes
// and ack round-trips. With a 1 MiB chunk the relay still sees bounded frames
// (well under the 64 MiB payload cap), but does a quarter of the work per MB.
inline constexpr int kChunkSize = 4 * 1024 * 1024;
// Sliding-window flow control: a sender keeps at most this many chunks in
// flight until the receiver acknowledges them. 28 * 4 MiB = 112 MiB in flight
// per transfer: bounded (well under a whole large file, and below the relay's
// 96 MiB per-socket backstop) while giving enough pipelining to saturate a
// loopback link. Larger windows hit the relay backstop and stall the transfer.
// Receiver batches acknowledgements: one cumulative ACK per this many chunks.
// A per-chunk ACK made the event loop relay two tiny frames per 4 MiB block
// and capped loopback throughput far below the wire's capacity.
inline constexpr int kAckEveryChunks = 8;
inline constexpr int kTransferWindowChunks = 28;
// Fail a transfer if the receiver stops acknowledging entirely. A slow disk
// can easily pause longer than the old 15 s limit; 60 s still detects a dead
// peer without killing a large transfer that is merely writing slowly.
inline constexpr int kAckTimeoutMs = 60'000;
// A push initiator first asks the passive peer for destination metadata. An
// old peer (or a peer that silently dropped the probe) would otherwise leave
// the transfer stuck at 0% forever, so fail it with a version hint instead.
inline constexpr int kProbeTimeoutMs = 10'000;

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
    FileAck = 25,       // receiver -> sender: cumulative chunk ack (flow control)
    // Push initiator asks the peer for target-file metadata only. The peer
    // never prompts or decides; all conflict UI stays on the initiator.
    FileProbeRequest = 26,
    FileProbeResponse = 27,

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
