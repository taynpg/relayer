#include "messages.h"

#include <QtCore/QDataStream>
#include <QtCore/QIODevice>

namespace relayer::core {
namespace {

constexpr quint32 kMaxPeers = 4096;
constexpr quint32 kMaxEntries = 100000;
constexpr quint32 kMaxRoots = 64;

// QDataStream is non-copyable, so these small holders create it in place.
struct Reader {
    explicit Reader(const QByteArray& bytes) : in(bytes), source(&bytes)
    {
        in.setByteOrder(QDataStream::BigEndian);
    }
    QDataStream in;
    const QByteArray* source = nullptr;
};

// Decode a length-prefixed blob as a view into the source buffer instead of a
// deep copy. The view is valid as long as `source` lives; hot-path callers
// consume it synchronously before the source frame is released.
bool readBlobView(QDataStream& in, const QByteArray& source, QByteArray* out)
{
    quint32 length = 0;
    in >> length;
    if (length > kMaxPayloadSize || !in.device())
        return false;
    const qint64 pos = in.device()->pos();
    if (pos < 0 || pos + static_cast<qint64>(length) > source.size())
        return false;
    *out = QByteArray::fromRawData(source.constData() + static_cast<qsizetype>(pos),
                                   static_cast<qsizetype>(length));
    in.skipRawData(static_cast<int>(length));
    return in.status() == QDataStream::Ok;
}

struct Writer {
    explicit Writer(QByteArray* bytes, qsizetype reserve = 0)
        : out(bytes, QIODevice::WriteOnly)
    {
        out.setByteOrder(QDataStream::BigEndian);
        if (reserve > 0)
            bytes->reserve(reserve);
    }
    QDataStream out;
};

bool writeString(QDataStream& out, const QString& value)
{
    const QByteArray bytes = value.toUtf8();
    if (static_cast<quint32>(bytes.size()) > kMaxStringBytes)
        return false;
    out << static_cast<quint32>(bytes.size());
    if (!bytes.isEmpty())
        out.writeRawData(bytes.constData(), bytes.size());
    return out.status() == QDataStream::Ok;
}

bool readString(QDataStream& in, QString* out)
{
    quint32 length = 0;
    in >> length;
    if (length > kMaxStringBytes)
        return false;
    QByteArray bytes;
    bytes.resize(static_cast<qsizetype>(length));
    if (length > 0 && in.readRawData(bytes.data(), static_cast<int>(length)) != static_cast<int>(length))
        return false;
    *out = QString::fromUtf8(bytes);
    return in.status() == QDataStream::Ok;
}

bool writeBlob(QDataStream& out, const QByteArray& value)
{
    out << static_cast<quint32>(value.size());
    if (!value.isEmpty())
        out.writeRawData(value.constData(), value.size());
    return out.status() == QDataStream::Ok;
}

bool readBlob(QDataStream& in, QByteArray* out)
{
    quint32 length = 0;
    in >> length;
    if (length > kMaxPayloadSize)
        return false;
    out->resize(static_cast<qsizetype>(length));
    if (length > 0 && in.readRawData(out->data(), static_cast<int>(length)) != static_cast<int>(length))
        return false;
    return in.status() == QDataStream::Ok;
}

template <typename T>
bool writeEntryList(QDataStream& out, const QList<T>& entries)
{
    if (entries.size() > static_cast<qsizetype>(kMaxEntries))
        return false;
    out << static_cast<quint32>(entries.size());
    for (const T& entry : entries) {
        const QByteArray encoded = msg::encode(entry);
        if (encoded.isEmpty())
            return false;
        out << static_cast<quint32>(encoded.size());
        out.writeRawData(encoded.constData(), encoded.size());
    }
    return out.status() == QDataStream::Ok;
}

template <typename T>
bool readEntryList(QDataStream& in, QList<T>* out)
{
    quint32 count = 0;
    in >> count;
    if (count > kMaxEntries)
        return false;
    out->clear();
    out->reserve(count);
    for (quint32 i = 0; i < count; ++i) {
        quint32 length = 0;
        in >> length;
        if (length > kMaxStringBytes * 8)
            return false;
        QByteArray encoded;
        encoded.resize(static_cast<qsizetype>(length));
        if (length > 0
            && in.readRawData(encoded.data(), static_cast<int>(length)) != static_cast<int>(length))
            return false;
        T entry;
        if (!msg::decode(encoded, &entry))
            return false;
        out->append(std::move(entry));
    }
    return in.status() == QDataStream::Ok;
}

bool writeStringList(QDataStream& out, const QStringList& values)
{
    if (values.size() > static_cast<qsizetype>(kMaxRoots))
        return false;
    out << static_cast<quint32>(values.size());
    for (const QString& value : values) {
        if (!writeString(out, value))
            return false;
    }
    return out.status() == QDataStream::Ok;
}

bool readStringList(QDataStream& in, QStringList* out)
{
    quint32 count = 0;
    in >> count;
    if (count > kMaxRoots)
        return false;
    out->clear();
    out->reserve(static_cast<qsizetype>(count));
    for (quint32 i = 0; i < count; ++i) {
        QString value;
        if (!readString(in, &value))
            return false;
        out->append(value);
    }
    return in.status() == QDataStream::Ok;
}

// Optional trailing permission field: older peers omit it, so an absent field
// simply means "unknown" instead of failing the decode of the whole message.
quint32 readOptionalPermissions(QDataStream& in)
{
    if (in.status() != QDataStream::Ok || in.atEnd())
        return 0;
    quint32 bits = 0;
    in >> bits;
    if (in.status() != QDataStream::Ok)
        return 0;
    return bits & 0777u;
}

} // namespace

QString errorText(ErrorCode code)
{
    switch (code) {
    case ErrorCode::BadRequest: return QStringLiteral("bad request");
    case ErrorCode::Unauthorized: return QStringLiteral("token authentication failed");
    case ErrorCode::DuplicateId: return QStringLiteral("client id already in use");
    case ErrorCode::PeerOffline: return QStringLiteral("target client is offline");
    case ErrorCode::PeerHasNoDataChannel: return QStringLiteral("target client has no data channel");
    case ErrorCode::InvalidChannel: return QStringLiteral("message not allowed on this channel");
    case ErrorCode::ProtocolError: return QStringLiteral("protocol error");
    case ErrorCode::ServerShuttingDown: return QStringLiteral("server is shutting down");
    }
    return QStringLiteral("unknown error");
}

namespace msg {

QByteArray encode(const Challenge& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    stream.out << value.authRequired;
    if (!writeBlob(stream.out, value.nonce))
        return {};
    return stream.out.status() == QDataStream::Ok ? bytes : QByteArray {};
}

bool decode(const QByteArray& bytes, Challenge* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    stream.in >> out->authRequired;
    return readBlob(stream.in, &out->nonce) && out->nonce.size() >= 16
            && stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const Register& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    stream.out << static_cast<quint8>(value.channel);
    if (!writeString(stream.out, value.id) || !writeString(stream.out, value.clientVersion))
        return {};
    stream.out << value.capabilities;
    if (!writeBlob(stream.out, value.hmac) || stream.out.status() != QDataStream::Ok)
        return {};
    return bytes;
}

bool decode(const QByteArray& bytes, Register* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    quint8 channel = 0;
    stream.in >> channel;
    if (channel != static_cast<quint8>(Channel::Control)
        && channel != static_cast<quint8>(Channel::Data))
        return false;
    out->channel = static_cast<Channel>(channel);
    if (!readString(stream.in, &out->id) || !readString(stream.in, &out->clientVersion))
        return false;
    stream.in >> out->capabilities;
    return readBlob(stream.in, &out->hmac) && stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const RegisterAck& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    stream.out << value.ok;
    if (!writeString(stream.out, value.error) || !writeString(stream.out, value.serverVersion)
        || stream.out.status() != QDataStream::Ok)
        return {};
    return bytes;
}

bool decode(const QByteArray& bytes, RegisterAck* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    stream.in >> out->ok;
    return readString(stream.in, &out->error) && readString(stream.in, &out->serverVersion)
        && stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const PeerInfo& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    if (!writeString(stream.out, value.id) || !writeString(stream.out, value.address))
        return {};
    stream.out << value.hasDataChannel;
    return stream.out.status() == QDataStream::Ok ? bytes : QByteArray {};
}

bool decode(const QByteArray& bytes, PeerInfo* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    if (!readString(stream.in, &out->id) || !readString(stream.in, &out->address))
        return false;
    stream.in >> out->hasDataChannel;
    return stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const PeerList& value)
{
    if (value.peers.size() > static_cast<qsizetype>(kMaxPeers))
        return {};
    QByteArray bytes;
    Writer stream(&bytes);
    stream.out << static_cast<quint32>(value.peers.size());
    for (const PeerInfo& peer : value.peers) {
        const QByteArray encoded = encode(peer);
        if (encoded.isEmpty())
            return {};
        stream.out << static_cast<quint32>(encoded.size());
        stream.out.writeRawData(encoded.constData(), encoded.size());
    }
    return stream.out.status() == QDataStream::Ok ? bytes : QByteArray {};
}

bool decode(const QByteArray& bytes, PeerList* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    quint32 count = 0;
    stream.in >> count;
    if (count > kMaxPeers)
        return false;
    out->peers.clear();
    out->peers.reserve(count);
    for (quint32 i = 0; i < count; ++i) {
        quint32 length = 0;
        stream.in >> length;
        if (length > kMaxStringBytes * 4)
            return false;
        QByteArray encoded;
        encoded.resize(static_cast<qsizetype>(length));
        if (length > 0
            && stream.in.readRawData(encoded.data(), static_cast<int>(length)) != static_cast<int>(length))
            return false;
        PeerInfo peer;
        if (!decode(encoded, &peer))
            return false;
        out->peers.append(std::move(peer));
    }
    return stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const Envelope& value)
{
    QByteArray bytes;
    Writer stream(&bytes, kHeaderSize + 32 + value.body.size());
    if (!writeString(stream.out, value.fromId) || !writeString(stream.out, value.toId))
        return {};
    if (value.type == PeerMessageType::Invalid)
        return {};
    stream.out << static_cast<quint16>(value.type);
    if (!writeBlob(stream.out, value.body) || stream.out.status() != QDataStream::Ok)
        return {};
    return bytes;
}

bool decode(const QByteArray& bytes, Envelope* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    if (!readString(stream.in, &out->fromId) || !readString(stream.in, &out->toId))
        return false;
    quint16 type = 0;
    stream.in >> type;
    out->type = static_cast<PeerMessageType>(type);
    return readBlob(stream.in, &out->body) && stream.in.status() == QDataStream::Ok;
}

bool decodeView(const QByteArray& bytes, Envelope* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    if (!readString(stream.in, &out->fromId) || !readString(stream.in, &out->toId))
        return false;
    quint16 type = 0;
    stream.in >> type;
    out->type = static_cast<PeerMessageType>(type);
    return readBlobView(stream.in, bytes, &out->body) && stream.in.status() == QDataStream::Ok;
}

bool decodeEnvelopeRoute(const QByteArray& bytes, EnvelopeRoute* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    if (!readString(stream.in, &out->fromId) || !readString(stream.in, &out->toId))
        return false;
    quint16 type = 0;
    stream.in >> type;
    out->type = static_cast<PeerMessageType>(type);
    return stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const ErrorInfo& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    stream.out << static_cast<quint32>(value.code) << value.relatedSequence;
    if (!writeString(stream.out, value.text) || stream.out.status() != QDataStream::Ok)
        return {};
    return bytes;
}

bool decode(const QByteArray& bytes, ErrorInfo* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    quint32 code = 0;
    stream.in >> code >> out->relatedSequence;
    out->code = static_cast<ErrorCode>(code);
    return readString(stream.in, &out->text) && stream.in.status() == QDataStream::Ok;
}

QByteArray encodeTimestamp(quint64 value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    stream.out << value;
    return stream.out.status() == QDataStream::Ok ? bytes : QByteArray {};
}

bool decodeTimestamp(const QByteArray& bytes, quint64* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    stream.in >> *out;
    return stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const HelloPayload& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    if (!writeString(stream.out, value.name) || !writeString(stream.out, value.version))
        return {};
    return bytes;
}

bool decode(const QByteArray& bytes, HelloPayload* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    return readString(stream.in, &out->name) && readString(stream.in, &out->version)
        && stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const EchoPayload& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    stream.out << value.timestamp;
    if (!writeBlob(stream.out, value.data) || stream.out.status() != QDataStream::Ok)
        return {};
    return bytes;
}

bool decode(const QByteArray& bytes, EchoPayload* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    stream.in >> out->timestamp;
    return readBlob(stream.in, &out->data) && stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const FileEntry& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    if (!writeString(stream.out, value.name))
        return {};
    stream.out << value.isDir << value.size << value.modifiedMs
               << (value.permissions & 0777u);
    return stream.out.status() == QDataStream::Ok ? bytes : QByteArray {};
}

bool decode(const QByteArray& bytes, FileEntry* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    if (!readString(stream.in, &out->name))
        return false;
    stream.in >> out->isDir >> out->size >> out->modifiedMs;
    out->permissions = readOptionalPermissions(stream.in);
    return stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const ListDirRequest& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    if (!writeString(stream.out, value.path) || !writeString(stream.out, value.filter))
        return {};
    return bytes;
}

bool decode(const QByteArray& bytes, ListDirRequest* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    return readString(stream.in, &out->path) && readString(stream.in, &out->filter)
        && stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const ListDirResponse& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    stream.out << value.ok;
    if (!writeString(stream.out, value.error) || !writeString(stream.out, value.path)
        || !writeEntryList(stream.out, value.entries)
        || !writeString(stream.out, value.resolvedPath))
        return {};
    return bytes;
}

bool decode(const QByteArray& bytes, ListDirResponse* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    stream.in >> out->ok;
    return readString(stream.in, &out->error) && readString(stream.in, &out->path)
        && readEntryList(stream.in, &out->entries)
        && readString(stream.in, &out->resolvedPath) && stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const PathRequest& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    if (!writeString(stream.out, value.path))
        return {};
    return bytes;
}

bool decode(const QByteArray& bytes, PathRequest* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    return readString(stream.in, &out->path) && stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const PathResponse& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    stream.out << value.ok;
    if (!writeString(stream.out, value.error) || !writeString(stream.out, value.path))
        return {};
    return bytes;
}

bool decode(const QByteArray& bytes, PathResponse* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    stream.in >> out->ok;
    return readString(stream.in, &out->error) && readString(stream.in, &out->path)
        && stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const RenameRequest& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    if (!writeString(stream.out, value.from) || !writeString(stream.out, value.to))
        return {};
    return bytes;
}

bool decode(const QByteArray& bytes, RenameRequest* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    return readString(stream.in, &out->from) && readString(stream.in, &out->to)
        && stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const FileInfoResponse& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    stream.out << value.ok;
    if (!writeString(stream.out, value.error) || !writeString(stream.out, value.path))
        return {};
    const QByteArray entry = encode(value.entry);
    if (entry.isEmpty())
        return {};
    stream.out << static_cast<quint32>(entry.size());
    stream.out.writeRawData(entry.constData(), entry.size());
    return stream.out.status() == QDataStream::Ok ? bytes : QByteArray {};
}

bool decode(const QByteArray& bytes, FileInfoResponse* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    stream.in >> out->ok;
    if (!readString(stream.in, &out->error) || !readString(stream.in, &out->path))
        return false;
    quint32 length = 0;
    stream.in >> length;
    if (length > kMaxStringBytes)
        return false;
    QByteArray encoded;
    encoded.resize(static_cast<qsizetype>(length));
    if (length > 0 && stream.in.readRawData(encoded.data(), static_cast<int>(length)) != static_cast<int>(length))
        return false;
    return decode(encoded, &out->entry) && stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const RootsResponse& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    if (!writeStringList(stream.out, value.roots))
        return {};
    return bytes;
}

bool decode(const QByteArray& bytes, RootsResponse* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    return readStringList(stream.in, &out->roots) && stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const TransferEntry& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    if (!writeString(stream.out, value.sourcePath) || !writeString(stream.out, value.relativePath)
        || !writeString(stream.out, value.fingerprint))
        return {};
    stream.out << value.isDir << value.size
               << static_cast<quint8>(value.fingerprintMode)
               << (value.permissions & 0777u);
    return stream.out.status() == QDataStream::Ok ? bytes : QByteArray {};
}

bool decode(const QByteArray& bytes, TransferEntry* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    if (!readString(stream.in, &out->sourcePath) || !readString(stream.in, &out->relativePath)
        || !readString(stream.in, &out->fingerprint))
        return false;
    quint8 mode = 0;
    stream.in >> out->isDir >> out->size >> mode;
    // Unknown modes fall back to sampling rather than rejecting the entry.
    out->fingerprintMode = mode == static_cast<quint8>(FingerprintMode::FullHash)
            ? FingerprintMode::FullHash
            : FingerprintMode::Samples;
    out->permissions = readOptionalPermissions(stream.in);
    return stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const TransferResolution& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    if (!writeString(stream.out, value.relativePath)
        || !writeString(stream.out, value.targetName))
        return {};
    stream.out << static_cast<quint8>(value.action);
    return stream.out.status() == QDataStream::Ok ? bytes : QByteArray {};
}

bool decode(const QByteArray& bytes, TransferResolution* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    if (!readString(stream.in, &out->relativePath)
        || !readString(stream.in, &out->targetName))
        return false;
    quint8 action = 0;
    stream.in >> action;
    if (action != static_cast<quint8>(TransferAction::Send)
        && action != static_cast<quint8>(TransferAction::Skip))
        return false;
    out->action = static_cast<TransferAction>(action);
    return stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const TransferProbeEntry& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    if (!writeString(stream.out, value.relativePath)
        || !writeString(stream.out, value.fingerprint)
        || !writeString(stream.out, value.targetName))
        return {};
    stream.out << value.exists << value.size;
    return bytes;
}

bool decode(const QByteArray& bytes, TransferProbeEntry* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    if (!readString(stream.in, &out->relativePath)
        || !readString(stream.in, &out->fingerprint)
        || !readString(stream.in, &out->targetName))
        return false;
    stream.in >> out->exists >> out->size;
    return stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const TransferProbeRequest& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    stream.out << value.id << static_cast<quint8>(value.conflict);
    if (!writeString(stream.out, value.targetDir)
        || !writeEntryList(stream.out, value.entries))
        return {};
    return bytes;
}

bool decode(const QByteArray& bytes, TransferProbeRequest* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    quint8 conflict = 0;
    stream.in >> out->id >> conflict;
    out->conflict = static_cast<ConflictPolicy>(conflict);
    return readString(stream.in, &out->targetDir)
            && readEntryList(stream.in, &out->entries)
            && stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const TransferProbeResponse& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    stream.out << value.id << value.ok;
    if (!writeString(stream.out, value.error)
        || !writeString(stream.out, value.targetDir)
        || !writeEntryList(stream.out, value.entries))
        return {};
    return bytes;
}

bool decode(const QByteArray& bytes, TransferProbeResponse* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    stream.in >> out->id >> out->ok;
    return readString(stream.in, &out->error)
            && readString(stream.in, &out->targetDir)
            && readEntryList(stream.in, &out->entries)
            && stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const TransferOffer& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    stream.out << value.id << static_cast<quint8>(value.role);
    if (!writeString(stream.out, value.targetDir)) {
        return {};
    }
    stream.out << static_cast<quint8>(value.conflict);
    if (!writeEntryList(stream.out, value.entries)
        || !writeEntryList(stream.out, value.resolutions))
        return {};
    return bytes;
}

bool decode(const QByteArray& bytes, TransferOffer* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    quint8 role = 0;
    quint8 conflict = 0;
    stream.in >> out->id >> role;
    if (role != static_cast<quint8>(TransferRole::Push)
        && role != static_cast<quint8>(TransferRole::Pull))
        return false;
    out->role = static_cast<TransferRole>(role);
    if (!readString(stream.in, &out->targetDir))
        return false;
    stream.in >> conflict;
    out->conflict = static_cast<ConflictPolicy>(conflict);
    return readEntryList(stream.in, &out->entries)
            && readEntryList(stream.in, &out->resolutions)
            && stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const TransferAccept& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    stream.out << value.id << value.accepted << static_cast<quint8>(value.conflict);
    if (!writeString(stream.out, value.reason)
        || !writeEntryList(stream.out, value.resolutions))
        return {};
    return bytes;
}

bool decode(const QByteArray& bytes, TransferAccept* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    quint8 conflict = 0;
    stream.in >> out->id >> out->accepted >> conflict;
    out->conflict = static_cast<ConflictPolicy>(conflict);
    return readString(stream.in, &out->reason)
            && readEntryList(stream.in, &out->resolutions)
            && stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const TransferData& value)
{
    QByteArray bytes;
    Writer stream(&bytes, 64 + value.data.size());
    stream.out << value.id;
    if (!writeString(stream.out, value.relativePath))
        return {};
    stream.out << value.offset << value.totalSize;
    if (!writeBlob(stream.out, value.data))
        return {};
    stream.out << value.sequence;
    return bytes;
}

bool decode(const QByteArray& bytes, TransferData* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    stream.in >> out->id;
    if (!readString(stream.in, &out->relativePath))
        return false;
    stream.in >> out->offset >> out->totalSize;
    if (!readBlob(stream.in, &out->data))
        return false;
    // `sequence` was added with window flow control. Peers on an older build
    // omit it: keep their data (sequence stays 0) rather than dropping the
    // whole chunk. They simply get no ack-driven window, which is fine.
    if (stream.in.status() == QDataStream::Ok)
        stream.in >> out->sequence;
    return true;
}

bool decodeView(const QByteArray& bytes, TransferData* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    stream.in >> out->id;
    if (!readString(stream.in, &out->relativePath))
        return false;
    stream.in >> out->offset >> out->totalSize;
    if (!readBlobView(stream.in, bytes, &out->data))
        return false;
    if (stream.in.status() == QDataStream::Ok)
        stream.in >> out->sequence;
    return true;
}

QByteArray encode(const TransferAck& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    stream.out << value.id << value.ackedSequence;
    return bytes;
}

bool decode(const QByteArray& bytes, TransferAck* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    stream.in >> out->id >> out->ackedSequence;
    return stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const TransferEnd& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    stream.out << value.id << value.ok << value.bytes;
    if (!writeString(stream.out, value.error))
        return {};
    return bytes;
}

bool decode(const QByteArray& bytes, TransferEnd* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    stream.in >> out->id >> out->ok >> out->bytes;
    return readString(stream.in, &out->error) && stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const TransferCancel& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    stream.out << value.id;
    if (!writeString(stream.out, value.reason))
        return {};
    return bytes;
}

bool decode(const QByteArray& bytes, TransferCancel* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    stream.in >> out->id;
    return readString(stream.in, &out->reason) && stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const TaskRequest& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    stream.out << value.id << static_cast<quint8>(value.kind);
    if (!writeString(stream.out, value.path) || !writeString(stream.out, value.options))
        return {};
    return bytes;
}

bool decode(const QByteArray& bytes, TaskRequest* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    quint8 kind = 0;
    stream.in >> out->id >> kind;
    if (kind != static_cast<quint8>(TaskKind::Sha256)
        && kind != static_cast<quint8>(TaskKind::CompressDir)
        && kind != static_cast<quint8>(TaskKind::QuickCheck)
        && kind != static_cast<quint8>(TaskKind::ExtractLayer))
        return false;
    out->kind = static_cast<TaskKind>(kind);
    if (!readString(stream.in, &out->path) || !readString(stream.in, &out->options))
        return false;
    return stream.in.status() == QDataStream::Ok;
}

QByteArray encode(const TaskResponse& value)
{
    QByteArray bytes;
    Writer stream(&bytes);
    stream.out << value.id << value.ok;
    if (!writeString(stream.out, value.error) || !writeBlob(stream.out, value.result))
        return {};
    stream.out << value.elapsedMs;
    return bytes;
}

bool decode(const QByteArray& bytes, TaskResponse* out)
{
    if (!out)
        return false;
    Reader stream(bytes);
    stream.in >> out->id >> out->ok;
    if (!readString(stream.in, &out->error) || !readBlob(stream.in, &out->result))
        return false;
    stream.in >> out->elapsedMs;
    return stream.in.status() == QDataStream::Ok;
}

} // namespace msg
} // namespace relayer::core
