#pragma once

#include "protocol.h"
#include "quick_check.h"

#include <QtCore/QList>
#include <QtCore/QStringList>
#include <QtCore/QUuid>

namespace relayer::core {

enum class ErrorCode : quint32 {
    BadRequest = 1,
    Unauthorized = 2,
    DuplicateId = 3,
    PeerOffline = 4,
    PeerHasNoDataChannel = 5,
    InvalidChannel = 6,
    ProtocolError = 7,
    ServerShuttingDown = 8,
};

struct Challenge {
    QByteArray nonce;
    bool authRequired = false; // false when the server has no token configured
};

struct Register {
    Channel channel = Channel::Control;
    QString id;
    QString clientVersion;
    quint32 capabilities = 0;
    QByteArray hmac;
};

struct RegisterAck {
    bool ok = false;
    QString error;
    QString serverVersion;
};

struct PeerInfo {
    QString id;
    QString address;
    bool hasDataChannel = false;
};

struct PeerList {
    QList<PeerInfo> peers;
};

struct Envelope {
    QString fromId;
    QString toId;
    PeerMessageType type = PeerMessageType::Invalid;
    QByteArray body;
};

// Routing prefix of an Envelope, parsed without touching (or copying) the body.
// The relay uses this to forward data frames verbatim when the sender's declared
// fromId already matches its registered identity.
struct EnvelopeRoute {
    QString fromId;
    QString toId;
    PeerMessageType type = PeerMessageType::Invalid;
};


struct ErrorInfo {
    ErrorCode code = ErrorCode::BadRequest;
    QString text;
    quint64 relatedSequence = 0;
};

struct HelloPayload {
    QString name;
    QString version;
};

struct EchoPayload {
    quint64 timestamp = 0;
    QByteArray data;
};

struct FileEntry {
    QString name;
    bool isDir = false;
    quint64 size = 0;
    qint64 modifiedMs = 0;
    // POSIX rwx permission bits (low 9 bits), 0 when unknown (e.g. an older
    // peer or a platform without Unix permissions). Optional trailing field.
    quint32 permissions = 0;
};

struct ListDirRequest {
    QString path;
    QString filter;
};

struct ListDirResponse {
    bool ok = false;
    QString error;
    QString path;         // echoes the request path (used to match responses)
    QList<FileEntry> entries;
    QString resolvedPath; // actual directory on the responder, e.g. its home
};

struct PathRequest {
    QString path;
};

struct PathResponse {
    bool ok = false;
    QString error;
    QString path;
};

struct RenameRequest {
    QString from;
    QString to;
};

struct FileInfoResponse {
    bool ok = false;
    QString error;
    QString path;
    FileEntry entry;
};

// Home directory plus drives on the responder, for the requester's remote
// path dropdown. An empty body on RootsRequest asks for this list.
struct RootsResponse {
    QStringList roots;
};

enum class TransferRole : quint8 {
    Push = 1,  // initiator sends the bytes
    Pull = 2,  // recipient sends the bytes back to the initiator
};

// Per-file progress within one transfer task, shown as rows in the dialog.
enum class TransferFileStatus : quint8 {
    Pending = 0,
    Transferring = 1,
    Done = 2,
    Skipped = 3,
    Failed = 4,
};

enum class ConflictPolicy : quint8 {
    Ask = 0,
    Overwrite = 1,
    Skip = 2,
    Rename = 3,
};

struct TransferEntry {
    QString sourcePath;
    QString relativePath;
    bool isDir = false;
    quint64 size = 0;
    // Initiator-side quick fingerprint and the mode used to compute it. The
    // mode travels with the entry so the passive peer hashes its target file
    // the exact same way; both sides always agree even near the size boundary.
    // Used when the initiator finds an existing target and asks its own user.
    QString fingerprint;
    relayer::core::FingerprintMode fingerprintMode = relayer::core::FingerprintMode::Samples;
    // Source-side POSIX rwx bits, applied by the receiver after the file is
    // written so Linux<->Linux transfers keep executable bits. Optional field.
    quint32 permissions = 0;
};

// The initiating side decides every file before any bytes are sent. The
// passive side only answers a metadata probe and then follows the resolutions
// carried by FileOffer. This keeps all prompts on the machine the user is
// operating and still guarantees the decision happens before FileData.
enum class TransferAction : quint8 {
    Send = 1,
    Skip = 2,
};

struct TransferResolution {
    QString relativePath;
    TransferAction action = TransferAction::Send;
    QString targetName; // used only for Rename: the new relative path
};

// Push initiator asks the passive peer to inspect target paths. This is a
// metadata probe only: the peer reports what exists and a rename candidate,
// but never shows UI or makes a conflict decision. The initiator applies its
// own policy and sends the final resolutions inside FileOffer.
struct TransferProbeEntry {
    QString relativePath;
    bool exists = false;
    quint64 size = 0;
    QString fingerprint;
    QString targetName;
};

struct TransferProbeRequest {
    QUuid id;
    QString targetDir;
    ConflictPolicy conflict = ConflictPolicy::Ask;
    QList<TransferEntry> entries;
};

struct TransferProbeResponse {
    QUuid id;
    QString targetDir;
    bool ok = false;
    QString error;
    QList<TransferProbeEntry> entries;
};

struct TransferOffer {
    QUuid id;
    TransferRole role = TransferRole::Push;
    QString targetDir;
    QList<TransferEntry> entries;
    ConflictPolicy conflict = ConflictPolicy::Ask;
    // Always filled by the initiator after its local/remote probe. The
    // passive side never prompts and simply follows these decisions.
    QList<TransferResolution> resolutions;
};

struct TransferAccept {
    QUuid id;
    bool accepted = false;
    QString reason;
    ConflictPolicy conflict = ConflictPolicy::Ask;
    // Echo of the initiator's decisions; the passive side has no prompts.
    QList<TransferResolution> resolutions;
};

struct TransferData {
    QUuid id;
    QString relativePath;
    quint64 offset = 0;
    quint64 totalSize = 0;
    QByteArray data;
    // Monotonic chunk sequence used for cumulative acks (sliding window).
    quint64 sequence = 0;
};

// Receiver -> sender, on the data channel. `ackedSequence` is cumulative: all
// chunks with sequence <= ackedSequence have been written to disk. The sender
// may release those window slots and send the next chunks.
struct TransferAck {
    QUuid id;
    quint64 ackedSequence = 0;
};

struct TransferEnd {
    QUuid id;
    bool ok = false;
    QString error;
    quint64 bytes = 0;
};

struct TransferCancel {
    QUuid id;
    QString reason;
};

// Background tasks run on the peer that owns the path. Results are delivered
// later through TaskResponse so the control channel stays free for browsing.
enum class TaskKind : quint8 {
    Sha256 = 1,         // result is the lowercase hex digest
    CompressDir = 2,    // result is the created <name>.layer path
    // Initiator-side rough check. options carries the FingerprintMode chosen
    // by the initiator (never a threshold), so both ends hash identically.
    // result is "<hex>:<size>" so the caller can show both fingerprints and
    // sizes in the comparison dialog.
    QuickCheck = 3,
    ExtractLayer = 4,   // result is the extracted root directory path
};

struct TaskRequest {
    QUuid id;
    TaskKind kind = TaskKind::Sha256;
    QString path;     // path on the executing peer
    QString options;  // JSON-encoded options, reserved for future kinds
};

struct TaskResponse {
    QUuid id;
    bool ok = false;
    QString error;
    QByteArray result;
    quint64 elapsedMs = 0;
};

QString errorText(ErrorCode code);

// Every encode() returns an empty QByteArray when a value violates a protocol
// limit; every decode() returns false on truncated or malformed input.
namespace msg {

QByteArray encode(const Challenge& value);
bool decode(const QByteArray& bytes, Challenge* out);

QByteArray encode(const Register& value);
bool decode(const QByteArray& bytes, Register* out);

QByteArray encode(const RegisterAck& value);
bool decode(const QByteArray& bytes, RegisterAck* out);

QByteArray encode(const PeerInfo& value);
bool decode(const QByteArray& bytes, PeerInfo* out);

QByteArray encode(const PeerList& value);
bool decode(const QByteArray& bytes, PeerList* out);

QByteArray encode(const Envelope& value);
bool decode(const QByteArray& bytes, Envelope* out);
// Zero-copy variant: out->body is a view into `bytes`, valid while `bytes`
// (and the buffer it views) is alive. For the data-channel hot path only.
bool decodeView(const QByteArray& bytes, Envelope* out);
bool decodeEnvelopeRoute(const QByteArray& bytes, EnvelopeRoute* out);

QByteArray encode(const ErrorInfo& value);
bool decode(const QByteArray& bytes, ErrorInfo* out);

QByteArray encodeTimestamp(quint64 value);
bool decodeTimestamp(const QByteArray& bytes, quint64* out);

QByteArray encode(const HelloPayload& value);
bool decode(const QByteArray& bytes, HelloPayload* out);

QByteArray encode(const EchoPayload& value);
bool decode(const QByteArray& bytes, EchoPayload* out);

QByteArray encode(const FileEntry& value);
bool decode(const QByteArray& bytes, FileEntry* out);

QByteArray encode(const ListDirRequest& value);
bool decode(const QByteArray& bytes, ListDirRequest* out);

QByteArray encode(const ListDirResponse& value);
bool decode(const QByteArray& bytes, ListDirResponse* out);

QByteArray encode(const PathRequest& value);
bool decode(const QByteArray& bytes, PathRequest* out);

QByteArray encode(const PathResponse& value);
bool decode(const QByteArray& bytes, PathResponse* out);

QByteArray encode(const RenameRequest& value);
bool decode(const QByteArray& bytes, RenameRequest* out);

QByteArray encode(const FileInfoResponse& value);
bool decode(const QByteArray& bytes, FileInfoResponse* out);

QByteArray encode(const RootsResponse& value);
bool decode(const QByteArray& bytes, RootsResponse* out);

QByteArray encode(const TransferEntry& value);
bool decode(const QByteArray& bytes, TransferEntry* out);

QByteArray encode(const TransferProbeEntry& value);
bool decode(const QByteArray& bytes, TransferProbeEntry* out);

QByteArray encode(const TransferProbeRequest& value);
bool decode(const QByteArray& bytes, TransferProbeRequest* out);

QByteArray encode(const TransferProbeResponse& value);
bool decode(const QByteArray& bytes, TransferProbeResponse* out);

QByteArray encode(const TransferOffer& value);
bool decode(const QByteArray& bytes, TransferOffer* out);

QByteArray encode(const TransferResolution& value);
bool decode(const QByteArray& bytes, TransferResolution* out);

QByteArray encode(const TransferAccept& value);
bool decode(const QByteArray& bytes, TransferAccept* out);

QByteArray encode(const TransferData& value);
bool decode(const QByteArray& bytes, TransferData* out);
// Zero-copy variant: out->data is a view into `bytes`. Valid while the
// enclosing Envelope body buffer is alive during synchronous handling.
bool decodeView(const QByteArray& bytes, TransferData* out);

QByteArray encode(const TransferAck& value);
bool decode(const QByteArray& bytes, TransferAck* out);

QByteArray encode(const TransferEnd& value);
bool decode(const QByteArray& bytes, TransferEnd* out);

QByteArray encode(const TransferCancel& value);
bool decode(const QByteArray& bytes, TransferCancel* out);

QByteArray encode(const TaskRequest& value);
bool decode(const QByteArray& bytes, TaskRequest* out);

QByteArray encode(const TaskResponse& value);
bool decode(const QByteArray& bytes, TaskResponse* out);

} // namespace msg
} // namespace relayer::core
