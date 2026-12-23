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
// A TCP connect to a host that accepts neither nor refuses (e.g. Windows
// loopback with no listener) can sit in ConnectingState indefinitely and
// never emit connected/disconnected. Without a deadline the retry counter
// would stall forever at "1/3" because no signal restarts the retry timer.
inline constexpr int kConnectPhaseTimeoutMs = 8'000;
// Auto-reconnect after the server drops (e.g. an unattended relayd restart).
// 0 attempts means "retry forever"; a successful connection resets the count.
inline constexpr bool kDefaultAutoReconnect = true;
inline constexpr int kDefaultReconnectIntervalMs = 3000;
inline constexpr int kDefaultReconnectAttempts = 0;
// Chunk size: 512 KiB keeps relay frames well under the 64 MiB payload cap
// while bounding per-transfer memory. The zero-copy path makes chunk size a
// throughput non-issue (512 KiB / 1 MiB / 4 MiB all saturate loopback), so a
// smaller chunk buys a finer-grained flow-control window for free.
inline constexpr int kChunkSize = 512 * 1024;
// Sliding-window flow control. The receiver acknowledges every chunk so the
// sender may safely shrink the window to kMinTransferWindowChunks without
// deadlocking (no need to wait for a batch boundary). The sender adapts the
// window at runtime with AIMD: start small so a slow link (e.g. 500 KB/s)
// never queues a large backlog in the relay, grow by kWindowGrowStepChunks
// while acks return quickly, halve when an ack is slow. Max 64 * 512 KiB =
// 32 MiB in flight is enough to saturate loopback and stays well below the
// relay's 160 MiB per-socket backstop.
inline constexpr int kAckEveryChunks = 1;
inline constexpr int kMinTransferWindowChunks = 2;   // 1 MiB starting window
inline constexpr int kMaxTransferWindowChunks = 64;  // 32 MiB ceiling
inline constexpr int kWindowGrowStepChunks = 4;
// RTT of consecutive acks: at/below grow threshold the link has headroom;
// above shrink threshold it is congested. The gap in between is a hysteresis
// band that holds the current window steady.
inline constexpr qint64 kWindowGrowMaxRttMs = 50;
inline constexpr qint64 kWindowShrinkMinRttMs = 250;

// One AIMD step. `ackRttMs` is the time between consecutive cumulative acks;
// a negative value (no measurement yet) leaves the window unchanged. Result
// is clamped to [kMinTransferWindowChunks, kMaxTransferWindowChunks].
inline int nextAdaptiveWindow(int current, qint64 ackRttMs)
{
    int next = current;
    if (ackRttMs >= 0 && ackRttMs <= kWindowGrowMaxRttMs)
        next = current + kWindowGrowStepChunks;
    else if (ackRttMs > kWindowShrinkMinRttMs)
        next = current / 2;
    return qBound(kMinTransferWindowChunks, next, kMaxTransferWindowChunks);
}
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
    // Abort a whole batch while it is still being checked. The receiver stops
    // any in-flight fingerprint scan and ignores every later message for that
    // transfer id, so neither side keeps hashing or answers probes for it.
    FileAbandon = 28,

    TaskRequest = 30,
    TaskResponse = 31,

    // A browser asks the peer for its own path starting points (home + drives)
    // so a remote browser never mixes the peer's paths with local ones.
    RootsRequest = 40,
    RootsResponse = 41,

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
// Semantic release version, e.g. "0.4.0". Wire messages keep this form so a
// peer's version remains easy to compare and parse.
QString applicationVersion();
// Short git commit embedded at build time, or "unknown" outside a worktree.
QString buildRevision();
// Human-facing version used in titles/banners: "0.4.0 469fc5c".
QString versionWithRevision();

} // namespace relayer::core
