#include "file_service.h"

#include "layer_archive.h"
#include "path_util.h"
#include "protocol.h"
#include "quick_check.h"

#include <QtCore/QDataStream>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QDirIterator>
#include <QtCore/QFileInfo>
#include <QtCore/QMetaMethod>
#include <QtCore/QMetaObject>
#include <QtCore/QTimer>

#include <algorithm>

using namespace relayer::core;

namespace relayer::client {

namespace {
// Coalesce progress signals to at most ~10 updates/sec. With 1 MiB chunks a
// loopback transfer can finish a chunk in a few milliseconds; emitting per
// chunk makes the dialog's speed labels flicker and burns event-loop cycles.
constexpr qint64 kProgressEmitIntervalMs = 150;

// Decide the initiator's rough-check mode for an entry. Pure and instant, so
// it runs synchronously and travels on the wire even while the (slow) hash is
// still being computed frame by frame.
void stampFingerprintMode(TransferEntry& entry, quint64 threshold)
{
    if (entry.isDir || entry.sourcePath.isEmpty())
        return;
    entry.fingerprintMode = fingerprintModeForSize(entry.size, threshold);
}

// Compute one entry's fingerprint. Split from mode selection so a large batch
// can be hashed across event-loop frames without blocking the GUI. The size is
// written back from the file actually hashed: the listing snapshot may be
// stale if the source changed after the user selected it, and the fingerprint
// digest already folds in that same size, so keeping them in sync matters.
void fillFingerprint(TransferEntry& entry)
{
    if (entry.isDir || entry.sourcePath.isEmpty())
        return;
    entry.fingerprint = quickFingerprint(entry.sourcePath, &entry.size, entry.fingerprintMode);
}

quint64 totalSizeOf(const QList<TransferEntry>& entries)
{
    quint64 total = 0;
    for (const TransferEntry& entry : entries) {
        if (!entry.isDir)
            total += entry.size;
    }
    return total;
}

const char* policyName(ConflictPolicy policy)
{
    switch (policy) {
    case ConflictPolicy::Ask:
        return "询问";
    case ConflictPolicy::Overwrite:
        return "覆盖同名";
    case ConflictPolicy::Skip:
        return "跳过同名";
    case ConflictPolicy::Rename:
        return "自动重命名";
    }
    return "未知";
}

// An empty remote path denotes the peer's home directory. Without this the
// remote "home" button would resolve to the process working directory.
QString resolveRemotePath(const QString& path)
{
    return path.isEmpty() ? QDir::homePath() : path;
}

// Resolve symlinks/junctions and "."/".." so two spellings of the same local
// path compare equal. canonicalFilePath() is empty when the target does not
// exist yet (a destination), so fall back to a cleaned absolute path.
QString normaliseLocalPath(const QString& path)
{
    const QFileInfo info(path);
    const QString canonical = info.canonicalFilePath();
    return canonical.isEmpty() ? QDir::cleanPath(info.absoluteFilePath()) : canonical;
}

bool sameLocalPath(const QString& lhs, const QString& rhs)
{
    const QString a = normaliseLocalPath(lhs);
    const QString b = normaliseLocalPath(rhs);
#ifdef Q_OS_WIN
    return a.compare(b, Qt::CaseInsensitive) == 0;
#else
    return a == b;
#endif
}

// True when `path` is `dir` itself or lives underneath it.
bool pathInsideDir(const QString& path, const QString& dir)
{
    const QString p = normaliseLocalPath(path);
    const QString d = normaliseLocalPath(dir);
    if (p == d)
        return true;
    const QString prefix = d.endsWith(QLatin1Char('/')) ? d : d + QLatin1Char('/');
#ifdef Q_OS_WIN
    return p.startsWith(prefix, Qt::CaseInsensitive);
#else
    return p.startsWith(prefix);
#endif
}

// Only transfer frames are handed to the loopback peer; directory browsing
// and path operations are answered by the primary service on both ends.
bool isTransferMessage(PeerMessageType type)
{
    switch (type) {
    case PeerMessageType::FileOffer:
    case PeerMessageType::FileAccept:
    case PeerMessageType::FileData:
    case PeerMessageType::FileEnd:
    case PeerMessageType::FileCancel:
    case PeerMessageType::FileAbandon:
    case PeerMessageType::FileProbeRequest:
    case PeerMessageType::FileProbeResponse:
        return true;
    default:
        return false;
    }
}

// Expand remote directories selected for a pull before starting the transfer.
// The file browser only lists one level, so a folder selection carries a single
// isDir entry; without expansion the peer would skip it and only the empty
// directory would be created on the initiator. Walks run one ListDir at a time
// so concurrent responses cannot be confused with each other.
class RemotePullExpander : public QObject
{
    Q_OBJECT

public:
    RemotePullExpander(FileService* service, QString peerId,
                       const QList<TransferEntry>& entries, QObject* parent)
        : QObject(parent), m_service(service), m_peerId(std::move(peerId))
    {
        for (const TransferEntry& entry : entries) {
            if (!entry.isDir) {
                m_entries.append(entry);
                continue;
            }
            // Keep the directory itself so empty folders and directory modes
            // are still reproduced on the receiver.
            m_entries.append(entry);
            QString relative = entry.relativePath;
            relative.replace(QLatin1Char('\\'), QLatin1Char('/'));
            while (relative.startsWith(QLatin1Char('/')))
                relative.remove(0, 1);
            m_queue.append({ entry.sourcePath, relative });
        }
        connect(service, &FileService::remoteListed, this,
                &RemotePullExpander::onListed);
        m_timer.setSingleShot(true);
        connect(&m_timer, &QTimer::timeout, this, [this]() {
            m_waiting = false;
            emit finished({}, QStringLiteral("展开远端目录超时"));
            deleteLater();
        });
    }

    void start() { next(); }

signals:
    void finished(const QList<TransferEntry>& entries, const QString& error);

private:
    struct Pending {
        QString path;
        QString prefix;
    };

    void next()
    {
        m_timer.stop();
        m_waiting = false;
        if (m_queue.isEmpty()) {
            emit finished(m_entries, {});
            deleteLater();
            return;
        }
        const Pending pending = m_queue.takeFirst();
        m_currentPath = pending.path;
        m_currentPrefix = pending.prefix;
        m_waiting = true;
        m_timer.start(kExpandTimeoutMs);
        m_service->listRemote(m_peerId, pending.path);
    }

    void onListed(const QString& peerId, const QString& path, bool ok,
                  const QString& error, const QList<FileEntry>& listed,
                  const QString& resolvedPath)
    {
        Q_UNUSED(resolvedPath)
        if (!m_waiting || peerId != m_peerId || path != m_currentPath)
            return;
        m_waiting = false;
        m_timer.stop();
        if (!ok) {
            emit finished({}, error);
            deleteLater();
            return;
        }
        for (const FileEntry& entry : listed) {
            const QString childPath = joinPath(m_currentPath, entry.name);
            const QString relative = m_currentPrefix.isEmpty()
                    ? entry.name
                    : m_currentPrefix + QStringLiteral("/") + entry.name;
            TransferEntry child;
            child.sourcePath = childPath;
            child.relativePath = relative;
            child.isDir = entry.isDir;
            child.size = entry.isDir ? 0 : entry.size;
            child.permissions = entry.permissions;
            m_entries.append(child);
            if (entry.isDir)
                m_queue.append({ childPath, relative });
        }
        next();
    }

    static constexpr int kExpandTimeoutMs = 30000;
    FileService* m_service;
    QString m_peerId;
    QString m_currentPath;
    QString m_currentPrefix;
    QList<Pending> m_queue;
    QList<TransferEntry> m_entries;
    QTimer m_timer;
    bool m_waiting = false;
};
} // namespace

FileService::FileService(RelayClient* client, QObject* parent)
    : FileService(client, false, parent)
{
}

FileService::FileService(RelayClient* client, bool isLoopbackPeer, QObject* parent)
    : QObject(parent)
    , m_client(client)
{
    if (!isLoopbackPeer && client) {
        m_loopbackPeer = new FileService(client, true, this);
        // The loopback half owns the receiving side; its completion and final
        // per-file states are the ones callers care about for a self-transfer.
        connect(m_loopbackPeer, &FileService::transferFinished,
                this, [this](const QUuid& id, bool, const QString&) {
                    // Drop the sender husk left behind by a self-transfer.
                    if (auto sender = m_transfers.find(id); sender != m_transfers.end()) {
                        closeFile(*sender);
                        m_transfers.erase(sender);
                    }
                });
        connect(m_loopbackPeer, &FileService::transferFinished,
                this, &FileService::transferFinished);
        connect(m_loopbackPeer, &FileService::transferFileState,
                this, &FileService::transferFileState);
        // For a self-transfer the dialog must follow the writing half's real
        // progress, not the sender's "bytes left the socket" count.
        connect(m_loopbackPeer, &FileService::transferProgress,
                this, &FileService::transferProgress);
        connect(m_loopbackPeer, &FileService::log, this, &FileService::log);
    }
    // Periodically detect transfers whose receiver has stopped acknowledging.
    // Only the primary (sender-capable) instance runs the watchdog.
    if (!isLoopbackPeer) {
        // The probe stage has a shorter deadline than the ack stage, so drive
        // both from the faster tick rather than waiting a full ack interval.
        m_ackWatchdog.setInterval(qMin(core::kAckTimeoutMs, core::kProbeTimeoutMs) / 3);
        connect(&m_ackWatchdog, &QTimer::timeout, this, &FileService::checkAckTimeouts);
        m_ackWatchdog.start();
    }
}

FileService::~FileService()
{
    for (TransferState& state : m_transfers)
        closeFile(state);
}

void FileService::setConflictPolicy(ConflictPolicy policy)
{
    m_conflictPolicy = policy;
    if (m_loopbackPeer)
        m_loopbackPeer->setConflictPolicy(policy);
}

void FileService::setFingerprintThreshold(quint64 bytes)
{
    m_fingerprintThreshold = bytes;
    if (m_loopbackPeer)
        m_loopbackPeer->setFingerprintThreshold(bytes);
}

QList<FileEntry> FileService::listLocal(const QString& path, const QString& filter,
                                        QString* error)
{
    QDir directory(path);
    if (!directory.exists()) {
        if (error)
            *error = QStringLiteral("目录不存在：%1").arg(path);
        return {};
    }

    QStringList nameFilters;
    const QString trimmed = filter.trimmed();
    if (!trimmed.isEmpty()) {
        if (trimmed.contains('*') || trimmed.contains('?'))
            nameFilters << trimmed;
        else
            nameFilters << QStringLiteral("*%1*").arg(trimmed);
    }

    const QFileInfoList infos = directory.entryInfoList(
        nameFilters,
        QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::Readable,
        QDir::Name | QDir::DirsFirst);

    QList<FileEntry> result;
    result.reserve(infos.size());
    for (const QFileInfo& info : infos)
        result.append(localEntry(info.absoluteFilePath(), nullptr));
    return result;
}

FileEntry FileService::localEntry(const QString& path, bool* ok)
{
    const QFileInfo info(path);
    if (ok)
        *ok = info.exists();
    FileEntry entry;
    entry.name = info.fileName();
    entry.isDir = info.isDir();
    entry.size = info.isDir() ? 0 : static_cast<quint64>(info.size());
    entry.modifiedMs = info.exists() ? info.lastModified().toMSecsSinceEpoch() : 0;
    entry.permissions = info.exists() ? core::filePermissions(info, info.isDir()) : 0;
    return entry;
}

QList<TransferEntry> FileService::expandLocalPaths(const QStringList& paths)
{
    QList<TransferEntry> result;
    for (const QString& path : paths) {
        const QFileInfo info(path);
        if (!info.exists())
            continue;

        if (!info.isDir()) {
            result.append({ info.absoluteFilePath(), info.fileName(), false,
                            static_cast<quint64>(info.size()), {}, {},
                            core::filePermissions(info, false) });
            continue;
        }

        result.append({ info.absoluteFilePath(), info.fileName(), true, 0, {}, {},
                        core::filePermissions(info, true) });
        QDirIterator iterator(info.absoluteFilePath(),
                              QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::Readable,
                              QDirIterator::Subdirectories);
        while (iterator.hasNext()) {
            iterator.next();
            const QFileInfo child = iterator.fileInfo();
            const QString relative = info.fileName() + QStringLiteral("/")
                    + QDir(info.absoluteFilePath()).relativeFilePath(child.absoluteFilePath());
            result.append({ child.absoluteFilePath(), relative, child.isDir(),
                            child.isDir() ? 0 : static_cast<quint64>(child.size()), {}, {},
                            core::filePermissions(child, child.isDir()) });
        }
    }

    std::stable_sort(result.begin(), result.end(),
                     [](const TransferEntry& lhs, const TransferEntry& rhs) {
                         return lhs.isDir && !rhs.isDir;
                     });
    return result;
}

void FileService::onEnvelopeReceived(const Envelope& envelope, Channel channel)
{
    // Frames a client sends to itself come back from the server with fromId
    // rewritten to this client's id. Hand only transfer frames to the loopback
    // half; the primary half ignores its own offers so each id has exactly one
    // sender and one receiver, just like a real two-client transfer.
    if (m_loopbackPeer && isSelfTransfer(envelope.fromId)
        && isTransferMessage(envelope.type))
        m_loopbackPeer->onEnvelopeReceived(envelope, channel);

    // A batch we abandoned is tombstoned: no later reply for that id may
    // restart any work. Every transfer payload starts with the transfer QUuid,
    // so it can be peeked without knowing the concrete message type. FileAbandon
    // itself must still get through (it is idempotent and stops the peer).
    if (isTransferMessage(envelope.type) && envelope.type != PeerMessageType::FileAbandon) {
        QUuid transferId;
        QDataStream peek(envelope.body);
        peek.setByteOrder(QDataStream::BigEndian);
        peek >> transferId;
        if (peek.status() == QDataStream::Ok && m_abandonedTransfers.contains(transferId))
            return;
    }

    switch (envelope.type) {
    case PeerMessageType::ListDirRequest: {
        ListDirRequest request;
        if (msg::decode(envelope.body, &request))
            respondList(envelope.fromId, request);
        break;
    }
    case PeerMessageType::CreateDirRequest:
    case PeerMessageType::DeleteRequest: {
        PathRequest request;
        if (msg::decode(envelope.body, &request))
            respondPath(envelope.fromId, envelope.type, request.path);
        break;
    }
    case PeerMessageType::RenameRequest: {
        RenameRequest request;
        if (msg::decode(envelope.body, &request))
            respondRename(envelope.fromId, request);
        break;
    }
    case PeerMessageType::FileInfoRequest: {
        PathRequest request;
        if (msg::decode(envelope.body, &request))
            respondInfo(envelope.fromId, request.path);
        break;
    }
    case PeerMessageType::RootsRequest:
        respondRoots(envelope.fromId);
        break;
    case PeerMessageType::FileProbeRequest: {
        TransferProbeRequest request;
        if (msg::decode(envelope.body, &request))
            handleProbeRequest(envelope.fromId, request);
        break;
    }
    case PeerMessageType::FileProbeResponse: {
        TransferProbeResponse response;
        if (msg::decode(envelope.body, &response))
            handleProbeResponse(envelope.fromId, response);
        break;
    }
    case PeerMessageType::FileOffer: {
        TransferOffer offer;
        if (msg::decode(envelope.body, &offer))
            handleOffer(envelope.fromId, offer);
        break;
    }
    case PeerMessageType::FileAccept: {
        TransferAccept accept;
        if (msg::decode(envelope.body, &accept))
            handleAccept(envelope.fromId, accept);
        break;
    }
    case PeerMessageType::FileData: {
        TransferData data;
        // View decode: data.data points into the frame's decoder buffer. The
        // whole handle->write->ack chain runs synchronously inside this call,
        // so the view stays valid until the byte is on disk.
        if (msg::decodeView(envelope.body, &data))
            handleData(envelope.fromId, data);
        break;
    }
    case PeerMessageType::FileAck: {
        // An ack belongs to the sending half. On a self-transfer it is not
        // forwarded to the loopback receiver, so it lands here where the
        // sender state with weAreSender=true lives.
        TransferAck ack;
        if (msg::decode(envelope.body, &ack))
            handleAck(envelope.fromId, ack);
        break;
    }
    case PeerMessageType::FileEnd: {
        TransferEnd end;
        if (msg::decode(envelope.body, &end))
            handleEnd(envelope.fromId, end);
        break;
    }
    case PeerMessageType::FileCancel: {
        TransferCancel cancel;
        if (msg::decode(envelope.body, &cancel))
            handleCancel(envelope.fromId, cancel);
        break;
    }
    case PeerMessageType::FileAbandon: {
        TransferCancel cancel;
        if (msg::decode(envelope.body, &cancel))
            handleAbandon(envelope.fromId, cancel);
        break;
    }
    case PeerMessageType::ListDirResponse: {
        ListDirResponse response;
        if (msg::decode(envelope.body, &response)) {
            emit remoteListed(envelope.fromId, response.path, response.ok,
                              response.error, response.entries, response.resolvedPath);
        } else {
            emit log(QStringLiteral("malformed ListDirResponse"));
        }
        break;
    }
    case PeerMessageType::CreateDirResponse:
    case PeerMessageType::DeleteResponse:
    case PeerMessageType::RenameResponse: {
        PathResponse response;
        if (msg::decode(envelope.body, &response)) {
            emit pathOperationDone(envelope.fromId, envelope.type, response.ok,
                                   response.error, response.path);
        }
        break;
    }
    case PeerMessageType::FileInfoResponse: {
        FileInfoResponse response;
        if (msg::decode(envelope.body, &response)) {
            emit fileInfoReceived(envelope.fromId, response.ok, response.error,
                                  response.entry);
        }
        break;
    }
    case PeerMessageType::RootsResponse: {
        RootsResponse response;
        if (msg::decode(envelope.body, &response))
            emit remoteRootsReceived(envelope.fromId, response.roots);
        break;
    }
    default:
        break;
    }
}

void FileService::listRemote(const QString& peerId, const QString& path, const QString& filter)
{
    if (peerId.isEmpty())
        return;
    m_client->sendTo(peerId, PeerMessageType::ListDirRequest,
                     msg::encode(ListDirRequest { path, filter }), Channel::Control);
}

void FileService::requestRemoteRoots(const QString& peerId)
{
    if (peerId.isEmpty())
        return;
    m_client->sendTo(peerId, PeerMessageType::RootsRequest, {}, Channel::Control);
}

void FileService::createRemoteDir(const QString& peerId, const QString& path)
{
    m_client->sendTo(peerId, PeerMessageType::CreateDirRequest,
                     msg::encode(PathRequest { path }), Channel::Control);
}

void FileService::renameRemote(const QString& peerId, const QString& from, const QString& to)
{
    m_client->sendTo(peerId, PeerMessageType::RenameRequest,
                     msg::encode(RenameRequest { from, to }), Channel::Control);
}

void FileService::deleteRemote(const QString& peerId, const QString& path)
{
    m_client->sendTo(peerId, PeerMessageType::DeleteRequest,
                     msg::encode(PathRequest { path }), Channel::Control);
}

void FileService::requestFileInfo(const QString& peerId, const QString& path)
{
    m_client->sendTo(peerId, PeerMessageType::FileInfoRequest,
                     msg::encode(PathRequest { path }), Channel::Control);
}

void FileService::respondList(const QString& peerId, const ListDirRequest& request)
{
    const QString path = resolveRemotePath(request.path);
    QString error;
    ListDirResponse response;
    response.path = request.path; // echo the caller's path, not the resolved one
    response.resolvedPath = path; // tell the caller where it really landed
    response.entries = listLocal(path, request.filter, &error);
    response.ok = error.isEmpty();
    response.error = error;
    m_client->sendTo(peerId, PeerMessageType::ListDirResponse,
                     msg::encode(response), Channel::Control);
}

void FileService::respondPath(const QString& peerId, PeerMessageType type, const QString& path)
{
    const bool isCreate = type == PeerMessageType::CreateDirRequest;
    PathResponse response;
    response.path = path;
    if (isCreate) {
        response.ok = QDir().mkpath(path);
        if (!response.ok)
            response.error = QStringLiteral("无法创建目录：%1").arg(path);
    } else {
        const QFileInfo info(path);
        response.ok = info.isDir() ? QDir(path).removeRecursively() : QFile::remove(path);
        if (!response.ok)
            response.error = QStringLiteral("无法删除：%1").arg(path);
    }
    m_client->sendTo(peerId,
                     isCreate ? PeerMessageType::CreateDirResponse
                              : PeerMessageType::DeleteResponse,
                     msg::encode(response), Channel::Control);
}

void FileService::respondRename(const QString& peerId, const RenameRequest& request)
{
    PathResponse response;
    response.path = request.to;
    response.ok = QFile::rename(request.from, request.to);
    if (!response.ok)
        response.error = QStringLiteral("重命名失败：%1").arg(request.from);
    m_client->sendTo(peerId, PeerMessageType::RenameResponse,
                     msg::encode(response), Channel::Control);
}

void FileService::respondInfo(const QString& peerId, const QString& path)
{
    bool ok = false;
    FileInfoResponse response;
    response.path = path;
    response.entry = localEntry(path, &ok);
    response.ok = ok;
    if (!ok)
        response.error = QStringLiteral("路径不存在：%1").arg(path);
    m_client->sendTo(peerId, PeerMessageType::FileInfoResponse,
                     msg::encode(response), Channel::Control);
}

void FileService::respondRoots(const QString& peerId)
{
    // Always report this process's own roots: the requesting browser may be on
    // a different OS (e.g. Linux browsing a Windows peer's C:/, D:/).
    RootsResponse response;
    response.roots = localPathRoots();
    m_client->sendTo(peerId, PeerMessageType::RootsResponse,
                     msg::encode(response), Channel::Control);
}

QUuid FileService::pushFiles(const QString& peerId, const QStringList& sourcePaths,
                             const QString& targetDir, ConflictPolicy policy)
{
    return pushEntries(peerId, expandLocalPaths(sourcePaths), targetDir, policy);
}

QUuid FileService::pushEntries(const QString& peerId, const QList<TransferEntry>& entries,
                               const QString& targetDir, ConflictPolicy policy)
{
    if (entries.isEmpty()) {
        emit log(QStringLiteral("没有可上传的文件"));
        return {};
    }

    const QString resolvedTarget = resolveRemotePath(targetDir);

    // Selecting yourself as the peer means source and destination live on the
    // same machine. Refuse a batch that would read and write the same path
    // before any frame is sent, so it cannot clobber its own source.
    if (isSelfTransfer(peerId)) {
        const QString conflict = selfTransferConflict(resolvedTarget, entries);
        if (!conflict.isEmpty()) {
            emit log(conflict);
            emit transferRejected(conflict);
            return {};
        }
    }

    TransferOffer offer;
    offer.id = QUuid::createUuid();
    offer.role = TransferRole::Push;
    offer.targetDir = resolvedTarget;
    offer.conflict = policy;
    offer.entries = entries;
    // Mode is instant and travels on the wire so both sides hash the same way.
    // The slow fingerprint itself is computed frame by frame after the dialog
    // is up (see below), so a large batch never freezes the GUI.
    for (TransferEntry& entry : offer.entries)
        stampFingerprintMode(entry, m_fingerprintThreshold);

    TransferState state;
    state.id = offer.id;
    state.peerId = peerId;
    state.targetDir = resolvedTarget;
    state.entries = offer.entries;
    state.weAreSender = true;
    state.outgoing = true;
    state.role = TransferRole::Push;
    state.awaitingAccept = true;
    state.awaitingProbeResponse = true;
    state.probeBased = true;
    state.conflict = policy;
    state.totalBytes = totalSizeOf(offer.entries);
    state.timer.start();
    m_transfers.insert(offer.id, state);

    emit transferCreated(offer.id, offer, true);
    announceFiles(state);

    // Hash our source files in frames before probing the peer. The fingerprint
    // rides on the offer; the peer's probe response carries the target-side
    // fingerprint computed with the same mode, so both are ready by precheck.
    const QUuid pushId = offer.id;
    startCheck(pushId, pushId.isNull() ? 0 : state.entries.size(),
               QStringLiteral("正在校验本地文件…"),
               [this, pushId](int index) {
                   auto cur = m_transfers.find(pushId);
                   if (cur == m_transfers.end())
                       return false;
                   fillFingerprint(cur->entries[index]);
                   return true;
               },
               [this, pushId](bool completed) {
                   if (!completed)
                       return;
                   auto cur = m_transfers.find(pushId);
                   if (cur == m_transfers.end() || cur->cancelled)
                       return;
                   // Ask the passive peer what is already at the destination.
                   // Metadata only; this side prompts its own user. The wait
                   // dialog stays up until precheck resolves (see beginPrecheck).
                   beginRemoteProbe(pushId);
               });
    return offer.id;
}

QUuid FileService::pullFiles(const QString& peerId, const QList<TransferEntry>& entries,
                             const QString& targetDir, ConflictPolicy policy)
{
    if (entries.isEmpty())
        return {};

    const bool selfPull = isSelfTransfer(peerId);
    // Self-pull entries name local files on this machine; reject the batch if
    // the destination resolves back onto a source (or inside a source dir).
    if (selfPull) {
        const QString conflict = selfTransferConflict(targetDir, entries);
        if (!conflict.isEmpty()) {
            emit log(conflict);
            emit transferRejected(conflict);
            return {};
        }
    }

    const auto startPull = [this, peerId, targetDir, policy, selfPull](
                                   const QList<TransferEntry>& resolved) -> QUuid {
        if (resolved.isEmpty()) {
            emit log(QStringLiteral("没有可下载的文件"));
            return {};
        }
        TransferOffer offer;
        offer.id = QUuid::createUuid();
        offer.role = TransferRole::Pull;
        offer.targetDir = targetDir;
        offer.conflict = policy;
        offer.entries = resolved;
        // For a self-pull the entries name local files. Hash them in frames so
        // the receiving half can run the same rough check without freezing the GUI.
        if (selfPull) {
            for (TransferEntry& entry : offer.entries)
                stampFingerprintMode(entry, m_fingerprintThreshold);
        }

        TransferState state;
        state.id = offer.id;
        state.peerId = peerId;
        state.targetDir = targetDir;
        state.entries = offer.entries;
        state.weAreSender = false;
        state.outgoing = true;
        state.role = TransferRole::Pull;
        state.awaitingAccept = true;
        state.conflict = policy;
        state.totalBytes = totalSizeOf(offer.entries);
        state.timer.start();
        m_transfers.insert(offer.id, state);

        emit transferCreated(offer.id, offer, true);
        announceFiles(state);
        // The pull initiator is the receiver: precheck local targets first, then
        // send the offer with decisions. Nothing is requested until then. For a
        // self-pull, hash the source files first so incoming fingerprints match.
        const QUuid pullId = offer.id;
        auto runPullPrecheck = [this, pullId](bool completed) {
            if (!completed)
                return;
            auto cur = m_transfers.find(pullId);
            if (cur == m_transfers.end() || cur->cancelled)
                return;
            beginPrecheck(pullId, true); // wait dialog already open from source hashing
        };
        if (selfPull) {
            startCheck(pullId, state.entries.size(), QStringLiteral("正在校验本地文件…"),
                       [this, pullId](int index) {
                           auto cur = m_transfers.find(pullId);
                           if (cur == m_transfers.end())
                               return false;
                           fillFingerprint(cur->entries[index]);
                           return true;
                       },
                       runPullPrecheck);
        } else {
            beginPrecheck(pullId);
        }
        return offer.id;
    };

    bool hasDir = false;
    for (const TransferEntry& entry : entries) {
        if (entry.isDir) {
            hasDir = true;
            break;
        }
    }
    if (!hasDir)
        return startPull(entries);

    if (selfPull) {
        // Expand local directories under the same relative prefix as the entry.
        QList<TransferEntry> resolved;
        for (const TransferEntry& entry : entries) {
            if (!entry.isDir) {
                resolved.append(entry);
                continue;
            }
            const QList<TransferEntry> expanded = expandLocalPaths({ entry.sourcePath });
            for (TransferEntry child : expanded) {
                if (child.relativePath != entry.relativePath)
                    child.relativePath = entry.relativePath + QStringLiteral("/")
                            + child.relativePath;
                resolved.append(child);
            }
        }
        return startPull(resolved);
    }

    // A remote directory must be expanded through ListDir before the offer is
    // built, so the sender knows every file to stream and the receiver's
    // precheck/conflict dialog sees one row per file.
    emit log(QStringLiteral("正在展开远端目录，准备下载…"));
    auto* expander = new RemotePullExpander(this, peerId, entries, this);
    connect(expander, &RemotePullExpander::finished, this,
            [this, startPull](const QList<TransferEntry>& resolved, const QString& error) {
                if (!error.isEmpty()) {
                    const QString message = QStringLiteral("展开远端目录失败：%1").arg(error);
                    emit log(message);
                    emit transferRejected(message);
                    return;
                }
                startPull(resolved);
            });
    expander->start();
    return {};
}

bool FileService::isSelfTransfer(const QString& peerId) const
{
    return m_client && !peerId.isEmpty() && peerId == m_client->clientId();
}

QString FileService::selfTransferConflict(const QString& targetDir,
                                          const QList<TransferEntry>& entries) const
{
    const QString base = QDir::cleanPath(resolveRemotePath(targetDir));
    for (const TransferEntry& entry : entries) {
        if (entry.sourcePath.isEmpty() || entry.relativePath.isEmpty())
            continue;
        const QString dest = QDir::cleanPath(base + QStringLiteral("/") + entry.relativePath);
        if (sameLocalPath(entry.sourcePath, dest)) {
            return QStringLiteral("拒绝自传输：目标与源是同一个文件（夹）：%1").arg(entry.sourcePath);
        }
        // Copying a directory into a subdirectory of itself would nest a
        // duplicate copy (and keep growing on repeated runs).
        if (entry.isDir && pathInsideDir(dest, entry.sourcePath)) {
            return QStringLiteral("拒绝自传输：目标目录位于源目录内部：%1 → %2")
                    .arg(entry.sourcePath, dest);
        }
    }
    return {};
}

bool FileService::isAwaitingConflict(const QUuid& id) const
{
    auto it = m_transfers.constFind(id);
    return it != m_transfers.constEnd() && it->prechecking;
}

void FileService::applyResolutions(TransferState& state,
                                   const QList<TransferResolution>& resolutions)
{
    state.skippedFiles.clear();
    state.renames.clear();
    for (const TransferResolution& res : resolutions) {
        if (res.action == TransferAction::Skip)
            state.skippedFiles.insert(res.relativePath);
        if (!res.targetName.isEmpty())
            state.renames.insert(res.relativePath, res.targetName);
    }
}

QList<TransferResolution> FileService::completeResolutions(
        const QList<TransferEntry>& entries,
        const QList<TransferResolution>& supplied) const
{
    QList<TransferResolution> result = supplied;
    QSet<QString> seen;
    for (const TransferResolution& res : result)
        seen.insert(res.relativePath);
    for (const TransferEntry& entry : entries) {
        if (seen.contains(entry.relativePath))
            continue;
        TransferResolution res;
        res.relativePath = entry.relativePath;
        res.action = TransferAction::Send;
        result.append(res);
        seen.insert(entry.relativePath);
    }
    return result;
}

void FileService::beginRemoteProbe(const QUuid& id)
{
    auto it = m_transfers.find(id);
    if (it == m_transfers.end() || !it->weAreSender || !it->probeBased
        || !it->awaitingProbeResponse)
        return;

    TransferProbeRequest request;
    request.id = id;
    request.targetDir = it->targetDir;
    request.conflict = it->conflict;
    for (const TransferEntry& entry : it->entries) {
        TransferEntry probeEntry;
        probeEntry.relativePath = entry.relativePath;
        probeEntry.isDir = entry.isDir;
        probeEntry.size = entry.size;
        // Carry the initiator-chosen mode so the passive peer hashes its target
        // file the same way, independent of the target file's own size.
        probeEntry.fingerprintMode = entry.fingerprintMode;
        request.entries.append(probeEntry);
    }
    emit log(QStringLiteral("检查 %1 的目标文件（同名策略：%2）")
                 .arg(it->peerId, QString::fromUtf8(policyName(it->conflict))));
    m_client->sendTo(it->peerId, PeerMessageType::FileProbeRequest,
                     msg::encode(request), Channel::Control);
}

void FileService::handleProbeRequest(const QString& peerId,
                                     const TransferProbeRequest& request)
{
    // A self-transfer's echo belongs to the loopback receiver. The primary
    // half owns the sender state with this id and must not answer twice.
    auto own = m_transfers.constFind(request.id);
    if (own != m_transfers.constEnd() && own->weAreSender)
        return;
    respondProbe(peerId, request);
}

void FileService::respondProbe(const QString& peerId, const TransferProbeRequest& request)
{
    // Inspect targets frame by frame: a large batch of local hashes used to
    // block this side's event loop too. The request's entries are copied into
    // the lambda so they stay alive across frames.
    auto response = std::make_shared<TransferProbeResponse>();
    response->id = request.id;
    response->targetDir = resolveRemotePath(request.targetDir);
    response->ok = true;
    const QString base = QDir::cleanPath(response->targetDir);
    const QList<TransferEntry> entries = request.entries;
    emit log(QStringLiteral("收到 %1 的目标检查请求：%2 个条目（仅返回文件信息，不弹窗）")
                 .arg(peerId).arg(entries.size()));

    startCheck(request.id, entries.size(), QString(),
               [base, entries, response, policy = request.conflict](int index) {
                   const TransferEntry& entry = entries.at(index);
                   TransferProbeEntry result;
                   result.relativePath = entry.relativePath;
                   if (!entry.isDir) {
                       QString relative = entry.relativePath;
                       relative.replace(QLatin1Char('\\'), QLatin1Char('/'));
                       while (relative.startsWith(QLatin1Char('/')))
                           relative.remove(0, 1);
                       const QString target = QDir::cleanPath(base + QStringLiteral("/") + relative);
                       const QFileInfo info(target);
                       if (info.exists()) {
                           result.exists = true;
                           quint64 localSize = 0;
                           // Use the initiator's mode from the probe request,
                           // not our own threshold, so both hash the same way.
                           result.fingerprint = quickFingerprint(target, &localSize,
                                                                 entry.fingerprintMode);
                           result.size = localSize;
                           if (policy == ConflictPolicy::Rename) {
                               for (int n = 1; n < 10000; ++n) {
                                   const QString candidate = info.absolutePath()
                                           + QStringLiteral("/") + info.completeBaseName()
                                           + QStringLiteral("_") + QString::number(n)
                                           + (info.suffix().isEmpty() ? QString()
                                                                      : QStringLiteral(".") + info.suffix());
                                   if (!QFileInfo::exists(candidate)) {
                                       result.targetName = QDir(base).relativeFilePath(candidate);
                                       break;
                                   }
                               }
                           }
                       }
                   }
                   response->entries.append(result);
                   return true;
               },
               [this, peerId, response](bool completed) {
                   if (!completed)
                       return; // abandoned: no probe response at all
                   m_client->sendTo(peerId, PeerMessageType::FileProbeResponse,
                                    msg::encode(*response), Channel::Control);
               },
               true); // passive side: no wait dialog
}

void FileService::handleProbeResponse(const QString& peerId,
                                      const TransferProbeResponse& response)
{
    Q_UNUSED(peerId)
    auto it = m_transfers.find(response.id);
    if (it == m_transfers.end() || !it->awaitingProbeResponse)
        return;
    it->awaitingProbeResponse = false;
    if (!response.ok) {
        finishTransfer(response.id, false,
                       response.error.isEmpty() ? QStringLiteral("读取远端目标信息失败")
                                                : response.error);
        return;
    }
    it->probeEntries = response.entries;
    beginPrecheck(response.id, true); // wait dialog already open from source hashing
}

// Send the offer held in state. Precheck has already filled `resolutions`, so
// the passive side never needs to ask its own user anything.
void FileService::sendOffer(const QUuid& id)
{
    auto it = m_transfers.find(id);
    if (it == m_transfers.end())
        return;
    TransferOffer offer;
    offer.id = it->id;
    offer.role = it->role;
    offer.targetDir = it->targetDir;
    offer.entries = it->entries;
    offer.conflict = it->conflict;
    offer.resolutions = it->resolutions;
    m_client->sendTo(it->peerId, PeerMessageType::FileOffer,
                     msg::encode(offer), Channel::Control);
}

void FileService::handleOffer(const QString& peerId, const TransferOffer& offer)
{
    if (m_transfers.contains(offer.id)) {
        // Our own offer looped back from the server. The loopback peer owns
        // the receiving half; ignoring it here keeps one state per side.
        // A duplicate from a real peer is likewise ignored: the original
        // handshake is in flight and must not be reset.
        return;
    }

    TransferState state;
    state.id = offer.id;
    state.peerId = peerId;
    state.entries = offer.entries;
    state.role = offer.role;
    state.targetDir = offer.role == TransferRole::Push ? offer.targetDir : QString();
    state.weAreSender = offer.role == TransferRole::Pull;
    state.outgoing = false;
    state.awaitingOfferResponse = true;
    // All same-name decisions were made by the initiator. The passive side
    // follows them and must never substitute its own local setting or prompt.
    state.conflict = offer.conflict;
    const QList<TransferResolution> resolutions = completeResolutions(offer.entries,
                                                                     offer.resolutions);
    applyResolutions(state, resolutions);
    for (const TransferResolution& res : resolutions) {
        if (res.action == TransferAction::Skip)
            emitFileState(offer.id, res.relativePath, TransferFileStatus::Skipped, 0, 0);
    }
    state.totalBytes = totalSizeOf(offer.entries);
    state.timer.start();
    m_transfers.insert(offer.id, state);

    emit log(QStringLiteral("收到 %1 的传输请求：%2 个条目，%3 字节（被动应答，不弹窗）")
                 .arg(peerId)
                 .arg(offer.entries.size())
                 .arg(state.totalBytes));
    emit transferCreated(offer.id, offer, false);
    announceFiles(state);

    respondToOffer(offer.id, true, offer.conflict, resolutions);
}

// A rough-check scan is split into small frames so the GUI thread keeps
// spinning: a large batch of full-file hashes used to freeze the window. Each
// frame handles a handful of entries, then re-posts itself as a queued call.
// Before every frame we re-check the tombstone and the transfer's own state,
// so an abandon request is honoured between frames instead of after the whole
// scan. `silent` suppresses progress signals for the passive peer (which has
// no wait dialog and must stay quiet).
void FileService::startCheck(const QUuid& id, int count, const QString& description,
                             std::function<bool(int)> step,
                             std::function<void(bool)> done, bool silent)
{
    CheckFrameJob job;
    job.id = id;
    job.count = count;
    job.silent = silent;
    job.step = std::move(step);
    job.done = std::move(done);
    m_checkJobs.insert(id, job);
    if (!silent) {
        emit checkStarted(id, description);
        emit checkProgress(id, 0, count);
    }
    QMetaObject::invokeMethod(this, [this, id]() { pumpCheck(id); }, Qt::QueuedConnection);
}

void FileService::pumpCheck(const QUuid& id)
{
    auto it = m_checkJobs.find(id);
    if (it == m_checkJobs.end())
        return;
    CheckFrameJob& job = *it;
    // Abandoned, or the transfer state disappeared underneath us.
    if (m_abandonedTransfers.contains(id)
        || (!job.id.isNull() && m_transfers.contains(id) && m_transfers.value(id).cancelled)) {
        m_checkJobs.remove(id);
        job.done(false);
        return;
    }

    constexpr int kItemsPerFrame = 8;
    int processed = 0;
    while (job.cursor < job.count && processed < kItemsPerFrame) {
        if (!job.step(job.cursor)) {
            m_checkJobs.remove(id);
            job.done(false);
            return;
        }
        ++job.cursor;
        ++processed;
    }

    if (job.cursor >= job.count) {
        const int total = job.count;
        const bool silent = job.silent;
        auto done = job.done;
        m_checkJobs.remove(id);
        if (!silent)
            emit checkProgress(id, total, total);
        done(true);
        return;
    }
    if (!job.silent)
        emit checkProgress(id, job.cursor, job.count);
    QMetaObject::invokeMethod(this, [this, id]() { pumpCheck(id); }, Qt::QueuedConnection);
}

// Build one decision per entry on the initiating side. Pull inspects a local
// directory; push uses the passive peer's metadata probe. Ask is the only
// policy that needs the user, and that user is always the initiator.
void FileService::beginPrecheck(const QUuid& id, bool continueCheckUi)
{
    auto it = m_transfers.find(id);
    if (it == m_transfers.end() || !it->outgoing)
        return;
    const int entryCount = it->entries.size();
    it->prechecking = true;
    it->precheckQueue.clear();
    it->precheckCursor = 0;
    it->resolutions.clear();

    // Resolve one entry: inspect the target (from the peer's probe for push,
    // or the local filesystem for pull), compute the local fingerprint, and
    // record its decision. Frame-sliced so a big pull stays responsive.
    startCheck(id, entryCount, QStringLiteral("正在检查目标文件…"),
               [this, id](int index) {
                   auto cur = m_transfers.find(id);
                   if (cur == m_transfers.end() || !cur->outgoing)
                       return false;
                   TransferState& state = *cur;
                   const TransferEntry& entry = state.entries.at(index);
                   TransferResolution res;
                   res.relativePath = entry.relativePath;
                   res.action = TransferAction::Send;
                   res.targetName = state.renames.value(entry.relativePath);

                   bool exists = false;
                   QString localFingerprint;
                   quint64 localSize = 0;

                   if (!entry.isDir) {
                       if (state.probeBased) {
                           for (const TransferProbeEntry& probe : state.probeEntries) {
                               if (probe.relativePath == entry.relativePath) {
                                   exists = probe.exists;
                                   localFingerprint = probe.fingerprint;
                                   localSize = probe.size;
                                   if (exists && state.conflict == ConflictPolicy::Rename
                                       && !probe.targetName.isEmpty())
                                       res.targetName = probe.targetName;
                                   break;
                               }
                           }
                       } else if (!state.targetDir.isEmpty()) {
                           QString relative = entry.relativePath;
                           relative.replace(QLatin1Char('\\'), QLatin1Char('/'));
                           while (relative.startsWith(QLatin1Char('/')))
                               relative.remove(0, 1);
                           const QString target = QDir::cleanPath(
                                   QDir::cleanPath(state.targetDir) + QStringLiteral("/") + relative);
                           const QFileInfo info(target);
                           exists = info.exists();
                           if (exists) {
                               // Match the mode chosen for this entry's incoming
                               // fingerprint (set on self-pull); a real pull has
                               // no incoming fingerprint, so the mode is moot.
                               localFingerprint = quickFingerprint(target, &localSize,
                                                                   entry.fingerprintMode);
                               if (state.conflict == ConflictPolicy::Rename) {
                                   for (int n = 1; n < 10000; ++n) {
                                       const QString candidate = info.absolutePath()
                                               + QStringLiteral("/") + info.completeBaseName()
                                               + QStringLiteral("_") + QString::number(n)
                                               + (info.suffix().isEmpty() ? QString()
                                                                          : QStringLiteral(".") + info.suffix());
                                       if (!QFileInfo::exists(candidate)) {
                                           res.targetName = QDir(state.targetDir)
                                                                    .relativeFilePath(candidate);
                                           break;
                                       }
                                   }
                               }
                           }
                       }
                   }

                   if (exists) {
                       switch (state.conflict) {
                       case ConflictPolicy::Skip:
                           res.action = TransferAction::Skip;
                           break;
                       case ConflictPolicy::Rename:
                           break;
                       case ConflictPolicy::Ask: {
                           PendingConflict pending;
                           pending.entryIndex = index;
                           pending.incomingFingerprint = entry.fingerprint;
                           pending.incomingSize = entry.size;
                           pending.localFingerprint = localFingerprint;
                           pending.localSize = localSize;
                           pending.fingerprintMode = entry.fingerprintMode;
                           state.precheckQueue.append(pending);
                           break;
                       }
                       case ConflictPolicy::Overwrite:
                           break;
                       }
                   }
                   state.resolutions.append(res);
                   return true;
               },
               [this, id](bool completed) {
                   if (!completed)
                       return;
                   auto cur = m_transfers.find(id);
                   if (cur == m_transfers.end() || !cur->prechecking)
                       return;
                   emit checkFinished(id);

                   TransferState& state = *cur;
                   // A batch listener (the GUI) resolves every conflict in one
                   // dialog; CLI/tests keep the one-at-a-time prompt path.
                   const QMetaMethod batchSignal =
                           QMetaMethod::fromSignal(&FileService::conflictPromptBatch);
                   if (!state.precheckQueue.isEmpty() && isSignalConnected(batchSignal)) {
                       QList<ConflictItem> conflicts;
                       conflicts.reserve(state.precheckQueue.size());
                       for (const PendingConflict& pending : state.precheckQueue) {
                           ConflictItem item;
                           item.relativePath = state.entries.at(pending.entryIndex).relativePath;
                           item.incomingFingerprint = pending.incomingFingerprint;
                           item.incomingSize = pending.incomingSize;
                           item.localFingerprint = pending.localFingerprint;
                           item.localSize = pending.localSize;
                           item.fingerprintMode = pending.fingerprintMode;
                           conflicts.append(item);
                       }
                       QMetaObject::invokeMethod(this, [this, id, conflicts]() {
                           auto current = m_transfers.find(id);
                           if (current == m_transfers.end() || !current->prechecking)
                               return;
                           emit conflictPromptBatch(id, conflicts);
                       }, Qt::QueuedConnection);
                   } else {
                       emitNextPrecheckPrompt(id);
                   }
               },
               continueCheckUi); // suppress a second open when the dialog is already up
}

void FileService::emitNextPrecheckPrompt(const QUuid& id)
{
    auto it = m_transfers.find(id);
    if (it == m_transfers.end() || !it->prechecking)
        return;
    TransferState& state = *it;
    if (state.precheckCursor >= state.precheckQueue.size()) {
        finishPrecheck(id);
        return;
    }
    const PendingConflict& pending = state.precheckQueue.at(state.precheckCursor);
    const QString relativePath = state.entries.at(pending.entryIndex).relativePath;
    state.currentRelativePath = relativePath;
    // Defer so a GUI that answers synchronously in the signal handler cannot
    // advance the queue while we are still reading `pending` on this stack.
    QMetaObject::invokeMethod(this, [this, id, relativePath, pending]() {
        auto current = m_transfers.find(id);
        if (current == m_transfers.end() || !current->prechecking)
            return;
        emit conflictPrompt(id, relativePath, pending.incomingFingerprint, pending.incomingSize,
                            pending.localFingerprint, pending.localSize);
    }, Qt::QueuedConnection);
}

void FileService::finishPrecheck(const QUuid& id)
{
    auto it = m_transfers.find(id);
    if (it == m_transfers.end())
        return;
    TransferState& state = *it;
    state.prechecking = false;
    applyResolutions(state, state.resolutions);

    // Only initiators run precheck. The offer always carries the final
    // decisions so the passive side can answer without any user interaction.
    state.awaitingAccept = true;
    sendOffer(id);
}

void FileService::respondToOffer(const QUuid& id, bool accepted, ConflictPolicy policy,
                                 const QList<TransferResolution>& resolutions)
{
    auto it = m_transfers.find(id);
    if (it == m_transfers.end() || !it->awaitingOfferResponse)
        return;

    TransferAccept response;
    response.id = id;
    response.accepted = accepted;
    response.conflict = policy;
    response.reason = accepted ? QString() : QStringLiteral("对方拒绝传输");
    response.resolutions = resolutions;
    m_client->sendTo(it->peerId, PeerMessageType::FileAccept,
                     msg::encode(response), Channel::Control);

    it->awaitingOfferResponse = false;
    it->conflict = policy;
    applyResolutions(*it, resolutions);
    emit transferAccepted(id, accepted, response.reason);
    if (!accepted) {
        finishTransfer(id, false, response.reason);
    } else if (it->weAreSender) {
        startSending(id);
    } else {
        createDirectories(*it);
    }
}

void FileService::handleAccept(const QString& peerId, const TransferAccept& accept)
{
    Q_UNUSED(peerId)
    auto it = m_transfers.find(accept.id);
    if (it == m_transfers.end() || !it->awaitingAccept)
        return;

    it->awaitingAccept = false;
    it->conflict = accept.conflict;
    // Push sender: the receiver prechecked and returned one decision per file.
    applyResolutions(*it, accept.resolutions);
    emit transferAccepted(accept.id, accept.accepted, accept.reason);
    if (!accept.accepted) {
        finishTransfer(accept.id, false,
                       accept.reason.isEmpty() ? QStringLiteral("对方拒绝传输") : accept.reason);
    } else if (it->weAreSender) {
        startSending(accept.id);
    } else {
        createDirectories(*it);
    }
}

void FileService::startSending(const QUuid& id)
{
    auto it = m_transfers.find(id);
    if (it == m_transfers.end())
        return;
    it->currentIndex = 0;
    it->fileOffset = 0;
    it->nextSequence = 0;
    it->ackedSequence = 0;
    it->windowChunks = core::kMinTransferWindowChunks;
    it->lastAckTimer.restart();
    closeFile(*it);
    pumpSending(id);
}

bool FileService::sendNextChunk(const QUuid& id)
{
    auto it = m_transfers.find(id);
    if (it == m_transfers.end() || it->cancelled)
        return false;
    TransferState& state = *it;
    // Self-transfers have both halves in this process. The dialog follows the
    // receiving half's real write progress (relayed above), so the sender must
    // not overwrite it with "bytes handed to the socket" numbers.
    const bool reportProgress = !(isSelfTransfer(state.peerId) && state.weAreSender);

    if (!state.file || !state.file->isOpen()) {
        closeFile(state);
        while (state.currentIndex < state.entries.size()) {
            const TransferEntry& entry = state.entries.at(state.currentIndex);
            if (entry.isDir) {
                ++state.currentIndex;
                continue;
            }
            // A file the receiver skipped during precheck never goes on the
            // data channel. Keep the dialog row in sync with the decision.
            if (state.skippedFiles.contains(entry.relativePath)) {
                emitFileState(id, entry.relativePath, TransferFileStatus::Skipped, 0, entry.size);
                ++state.currentIndex;
                continue;
            }
            auto* file = new QFile(entry.sourcePath);
            if (!file->open(QIODevice::ReadOnly)) {
                emit log(QStringLiteral("无法读取文件：%1").arg(entry.sourcePath));
                emitFileState(id, entry.relativePath, TransferFileStatus::Failed, 0, entry.size);
                delete file;
                ++state.currentIndex;
                continue;
            }
            state.file = file;
            state.fileOffset = 0;
            state.currentRelativePath = entry.relativePath;
            if (reportProgress)
                emitFileState(id, entry.relativePath, TransferFileStatus::Transferring,
                              0, entry.size);
            break;
        }

        if (!state.file) {
            TransferEnd end;
            end.id = id;
            end.ok = true;
            end.bytes = state.transferredBytes;
            // End must travel on the same socket as the data chunks: separate
            // TCP connections do not preserve ordering relative to each other.
            m_client->sendTo(state.peerId, PeerMessageType::FileEnd,
                             msg::encode(end), Channel::Data);
            // A self-transfer must not report completion before the loopback
            // half has written the echoed chunks; its echoed FileEnd does that.
            if (!isSelfTransfer(state.peerId))
                finishTransfer(id, true, {});
            return false;
        }
    }

    const TransferEntry& entry = state.entries.at(state.currentIndex);
    const QByteArray chunk = state.file->read(core::kChunkSize);
    if (chunk.isEmpty()) {
        // For a real two-client transfer this side is the only one reporting
        // per-file state, so it must mark Done after sending. For a
        // self-transfer the receiver's real write state is relayed instead,
        // and reporting Done here would show "complete" while the same-name
        // dialog is still buffering the whole file without writing a byte.
        if (reportProgress)
            emitFileState(id, state.currentRelativePath, TransferFileStatus::Done,
                          entry.size, entry.size);
        closeFile(state);
        ++state.currentIndex;
        state.currentRelativePath.clear();
        // One more pump turn opens the next file (or emits FileEnd). Kept as a
        // "keep going" signal so the caller can fill the window in one turn.
        return true;
    }

    if (!m_client->sendFileData(state.peerId, id, state.currentRelativePath,
                                state.fileOffset, entry.size, chunk, state.nextSequence)) {
        finishTransfer(id, false, QStringLiteral("数据通道发送失败"));
        return false;
    }
    ++state.nextSequence;

    state.fileOffset += static_cast<quint64>(chunk.size());
    state.transferredBytes += static_cast<quint64>(chunk.size());
    if (reportProgress) {
        emitProgress(state);
        emitFileState(id, state.currentRelativePath, TransferFileStatus::Transferring,
                      state.fileOffset, entry.size);
    }
    return true;
}

// Keep at most `state.windowChunks` unacknowledged chunks in flight. The
// receiver writes each chunk to disk before returning a cumulative ack, so
// this bounds how much data can pile up inside the relay server. The window
// adapts to observed ack RTT (small on slow links, large on fast ones).
// Control traffic is unaffected: it travels on the separate control socket.
void FileService::pumpSending(const QUuid& id)
{
    auto it = m_transfers.find(id);
    if (it == m_transfers.end() || it->cancelled || !it->weAreSender)
        return;
    TransferState& state = *it;
    const quint64 inFlight = state.nextSequence - state.ackedSequence;
    if (inFlight >= static_cast<quint64>(state.windowChunks))
        return; // window full: wait for the next cumulative ack
    // Only one pump may be queued per transfer. Acks and chunk sends both call
    // pumpSending; without de-duplication several callbacks race on the same
    // QFile and sequence counters, skipping chunks or hitting EOF too early.
    if (m_sendScheduled.contains(id))
        return;
    m_sendScheduled.insert(id);
    QMetaObject::invokeMethod(this, [this, id]() {
        m_sendScheduled.remove(id);
        // Fill the whole window in one event-loop turn instead of queueing a
        // callback per chunk. sendNextChunk no longer re-queues a pump; this
        // loop is the single driver, so acks only trigger one new pump pass.
        while (true) {
            auto current = m_transfers.find(id);
            if (current == m_transfers.end() || current->cancelled || !current->weAreSender)
                return;
            const quint64 nowInFlight = current->nextSequence - current->ackedSequence;
            if (nowInFlight >= static_cast<quint64>(current->windowChunks))
                return; // window full: wait for the next cumulative ack
            if (!sendNextChunk(id))
                return; // transfer finished or failed
        }
    }, Qt::QueuedConnection);
}

void FileService::handleAck(const QString& peerId, const core::TransferAck& ack)
{
    Q_UNUSED(peerId)
    auto it = m_transfers.find(ack.id);
    if (it == m_transfers.end() || !it->weAreSender || it->cancelled)
        return;
    TransferState& state = *it;
    if (ack.ackedSequence > state.ackedSequence && ack.ackedSequence <= state.nextSequence) {
        // Time between consecutive acks is the link's throughput signal. Fast
        // acks mean headroom -> grow the window; slow acks mean the relay or
        // receiver is backing up -> shrink so less data piles up in flight.
        const qint64 ackRttMs = state.lastAckTimer.elapsed();
        state.lastAckTimer.restart();
        state.ackedSequence = ack.ackedSequence;
        state.windowChunks = core::nextAdaptiveWindow(state.windowChunks, ackRttMs);
    }
    pumpSending(ack.id);
}

void FileService::checkAckTimeouts()
{
    QList<QUuid> timedOut;
    QList<QUuid> probeTimedOut;
    for (auto it = m_transfers.constBegin(); it != m_transfers.constEnd(); ++it) {
        const TransferState& state = it.value();
        if (!state.weAreSender || state.cancelled)
            continue;
        if (state.awaitingProbeResponse) {
            if (state.timer.elapsed() >= core::kProbeTimeoutMs)
                probeTimedOut.append(it.key());
            continue;
        }
        if (state.nextSequence <= state.ackedSequence)
            continue; // nothing in flight
        if (state.lastAckTimer.elapsed() >= core::kAckTimeoutMs)
            timedOut.append(it.key());
    }
    for (const QUuid& id : probeTimedOut) {
        emit log(QStringLiteral("%1 未响应文件探测，传输终止").arg(m_transfers.value(id).peerId));
        finishTransfer(id, false,
                       QStringLiteral("对端未响应文件探测（请确认两端使用相同版本；旧版本不认识 FILE_PROBE_REQ）"));
    }
    for (const QUuid& id : timedOut) {
        const TransferState& state = m_transfers.value(id);
        finishTransfer(id, false,
                       QStringLiteral("接收端确认超时（已发送 %1/%2 字节，未确认 %3 块）")
                           .arg(state.transferredBytes)
                           .arg(state.totalBytes)
                           .arg(state.nextSequence - state.ackedSequence));
    }
}

bool FileService::prepareOutputFile(TransferState& state, const QString& relativePath,
                                    quint64 offset)
{
    QString relative = relativePath;
    relative.replace('\\', '/');
    while (relative.startsWith('/'))
        relative.remove(0, 1);
    if (!isSafeTransferRelativePath(relative)) {
        emit log(QStringLiteral("拒绝非法相对路径：%1").arg(relativePath));
        return false;
    }

    const QString base = QDir::cleanPath(state.targetDir);
    QString finalTarget = QDir::cleanPath(base + QStringLiteral("/") + relative);
    if (!finalTarget.startsWith(base, Qt::CaseInsensitive)) {
        emit log(QStringLiteral("拒绝越界路径：%1").arg(relativePath));
        return false;
    }

    // All same-name decisions were made during precheck, before any data was
    // sent. A skip means no chunks should have arrived at all; tolerate stray
    // ones without writing. Rename targets were resolved in the offer stage.
    if (state.skippedFiles.contains(relativePath))
        return true;
    if (state.renames.contains(relativePath)) {
        const QString renamed = state.renames.value(relativePath);
        finalTarget = QDir::cleanPath(base + QStringLiteral("/") + renamed);
        if (!finalTarget.startsWith(base, Qt::CaseInsensitive)) {
            emit log(QStringLiteral("拒绝越界改名路径：%1").arg(renamed));
            return false;
        }
    }

    QDir().mkpath(QFileInfo(finalTarget).absolutePath());
    auto* file = new QFile(finalTarget);
    const QIODevice::OpenMode mode = offset == 0 ? QIODevice::WriteOnly : QIODevice::Append;
    if (!file->open(mode)) {
        emit log(QStringLiteral("无法写入文件：%1").arg(finalTarget));
        delete file;
        return false;
    }
    state.file = file;
    state.currentRelativePath = relativePath;
    state.currentOutputPath = finalTarget;
    return true;
}

void FileService::createDirectories(const TransferState& state)
{
    if (state.targetDir.isEmpty())
        return;
    // Create every directory first, then apply modes: a read-only parent
    // applied early would block creating its own children.
    for (const TransferEntry& entry : state.entries) {
        if (entry.isDir)
            QDir().mkpath(QDir(state.targetDir).filePath(entry.relativePath));
    }
    for (const TransferEntry& entry : state.entries) {
        if (!entry.isDir || entry.permissions == 0)
            continue;
        const QString path = QDir(state.targetDir).filePath(entry.relativePath);
        if (QFileInfo(path).isDir())
            core::applyFilePermissions(path, entry.permissions, true);
    }
}

void FileService::handleData(const QString& peerId, const TransferData& data)
{
    Q_UNUSED(peerId)
    auto it = m_transfers.find(data.id);
    if (it == m_transfers.end() || it->weAreSender || it->cancelled)
        return;
    processData(*it, data);
}

void FileService::resolveConflict(const QUuid& id, ConflictDecision decision)
{
    auto it = m_transfers.find(id);
    if (it == m_transfers.end() || !it->prechecking)
        return;
    TransferState& state = *it;
    if (state.precheckCursor >= state.precheckQueue.size())
        return;

    if (decision == ConflictDecision::Cancel) {
        cancelTransfer(id, QStringLiteral("用户取消同名冲突"));
        return;
    }

    const PendingConflict pending = state.precheckQueue.at(state.precheckCursor);
    TransferResolution& res = state.resolutions[pending.entryIndex];
    const bool skip = decision == ConflictDecision::Skip
            || decision == ConflictDecision::SkipAll;
    res.action = skip ? TransferAction::Skip : TransferAction::Send;
    if (skip)
        emitFileState(id, res.relativePath, TransferFileStatus::Skipped, 0, 0);

    if (decision == ConflictDecision::OverwriteAll)
        state.conflict = ConflictPolicy::Overwrite;
    else if (decision == ConflictDecision::SkipAll)
        state.conflict = ConflictPolicy::Skip;

    ++state.precheckCursor;
    // "All" applies to the remaining queued conflicts without further prompts.
    if (decision == ConflictDecision::OverwriteAll || decision == ConflictDecision::SkipAll) {
        while (state.precheckCursor < state.precheckQueue.size()) {
            const PendingConflict& rest = state.precheckQueue.at(state.precheckCursor);
            state.resolutions[rest.entryIndex].action = skip ? TransferAction::Skip
                                                             : TransferAction::Send;
            if (skip)
                emitFileState(id, state.resolutions[rest.entryIndex].relativePath,
                              TransferFileStatus::Skipped, 0, 0);
            ++state.precheckCursor;
        }
    }
    emitNextPrecheckPrompt(id);
}

void FileService::resolveConflictBatch(const QUuid& id,
                                       const QList<ConflictDecision>& decisions)
{
    auto it = m_transfers.find(id);
    if (it == m_transfers.end() || !it->prechecking)
        return;
    TransferState& state = *it;
    if (decisions.size() != state.precheckQueue.size()) {
        cancelTransfer(id, QStringLiteral("批量冲突决策数量不匹配"));
        return;
    }
    if (decisions.contains(ConflictDecision::Cancel)) {
        cancelTransfer(id, QStringLiteral("用户取消同名冲突"));
        return;
    }

    bool overwriteAll = false;
    bool skipAll = false;
    for (int i = 0; i < decisions.size(); ++i) {
        const ConflictDecision decision = decisions.at(i);
        overwriteAll |= decision == ConflictDecision::OverwriteAll;
        skipAll |= decision == ConflictDecision::SkipAll;

        const PendingConflict pending = state.precheckQueue.at(i);
        TransferResolution& res = state.resolutions[pending.entryIndex];
        const bool skip = decision == ConflictDecision::Skip
                || decision == ConflictDecision::SkipAll;
        res.action = skip ? TransferAction::Skip : TransferAction::Send;
        if (skip)
            emitFileState(id, res.relativePath, TransferFileStatus::Skipped, 0, 0);
    }
    if (overwriteAll)
        state.conflict = ConflictPolicy::Overwrite;
    else if (skipAll)
        state.conflict = ConflictPolicy::Skip;

    state.precheckCursor = state.precheckQueue.size();
    finishPrecheck(id);
}

void FileService::processData(TransferState& state, const TransferData& data)
{
    if (state.cancelled)
        return;

    if (!state.file || state.currentRelativePath != data.relativePath) {
        closeFile(state);
        if (!prepareOutputFile(state, data.relativePath, data.offset)) {
            emitFileState(state.id, data.relativePath, TransferFileStatus::Failed,
                          data.offset, data.totalSize);
            finishTransfer(state.id, false, QStringLiteral("无法写入目标文件"));
            return;
        }
        if (!state.file) {
            if (!state.skippedFiles.contains(data.relativePath)) {
                state.skippedFiles.insert(data.relativePath);
                emitFileState(state.id, data.relativePath, TransferFileStatus::Skipped,
                              0, data.totalSize);
            }
            return;
        }
        emitFileState(state.id, data.relativePath, TransferFileStatus::Transferring,
                      data.offset, data.totalSize);
    }

    if (!state.file->seek(static_cast<qint64>(data.offset))
        || state.file->write(data.data) != data.data.size()) {
        emitFileState(state.id, data.relativePath, TransferFileStatus::Failed,
                      data.offset, data.totalSize);
        finishTransfer(state.id, false, QStringLiteral("写入文件失败"));
        return;
    }
    state.transferredBytes += static_cast<quint64>(data.data.size());
    emitProgress(state);
    const quint64 done = data.offset + static_cast<quint64>(data.data.size());
    if (done >= data.totalSize)
        emitFileState(state.id, data.relativePath, TransferFileStatus::Done,
                      data.totalSize, data.totalSize);
    else
        emitFileState(state.id, data.relativePath, TransferFileStatus::Transferring,
                      done, data.totalSize);

    // Chunk is safely on disk: acknowledge it cumulatively so the sender can
    // slide its window forward and measure ack RTT for its AIMD window. Ordered
    // delivery on the data socket guarantees acks arrive in sequence; take max
    // to be robust against duplicates.
    //
    // Acknowledge every chunk (kAckEveryChunks == 1). With the zero-copy path
    // per-chunk acks no longer dominate throughput, and a small window needs
    // frequent acks to keep sliding -- batching would stall a 2-chunk window.
    // The last chunk of each file is always acked as a safety net.
    if (data.sequence > state.ackedSequence)
        state.ackedSequence = data.sequence;
    const bool batchBoundary = (data.sequence + 1) % core::kAckEveryChunks == 0;
    if (batchBoundary || done >= data.totalSize) {
        core::TransferAck ack;
        ack.id = data.id;
        ack.ackedSequence = state.ackedSequence;
        m_client->sendTo(state.peerId, PeerMessageType::FileAck,
                         msg::encode(ack), Channel::Data);
    }
}

void FileService::handleEnd(const QString& peerId, const TransferEnd& end)
{
    Q_UNUSED(peerId)
    auto it = m_transfers.find(end.id);
    if (it == m_transfers.end())
        return;
    // On a self-transfer this FileEnd is our own echo. The receiving half
    // finishes after the last chunk is written; finishing here would report
    // success before the file is on disk.
    if (it->weAreSender && isSelfTransfer(peerId))
        return;
    finishTransfer(end.id, end.ok, end.error);
}

void FileService::handleCancel(const QString& peerId, const TransferCancel& cancel)
{
    Q_UNUSED(peerId)
    auto it = m_transfers.find(cancel.id);
    if (it == m_transfers.end())
        return;
    it->cancelled = true;
    // The echoed cancel reaches the loopback half as well; only that half
    // reports completion for a self-transfer.
    if (it->weAreSender && isSelfTransfer(peerId))
        return;
    finishTransfer(cancel.id, false,
                   cancel.reason.isEmpty() ? QStringLiteral("传输已取消") : cancel.reason);
}

void FileService::cancelTransfer(const QUuid& id, const QString& reason)
{
    auto it = m_transfers.find(id);
    if (it == m_transfers.end())
        return;
    TransferCancel cancel;
    cancel.id = id;
    cancel.reason = reason.isEmpty() ? QStringLiteral("用户取消传输") : reason;
    m_client->sendTo(it->peerId, PeerMessageType::FileCancel,
                     msg::encode(cancel), Channel::Control);
    it->cancelled = true;
    it->prechecking = false;
    finishTransfer(id, false, cancel.reason);
}

void FileService::handleAbandon(const QString& peerId, const TransferCancel& cancel)
{
    // Tombstone first: every later frame for this id is now ignored at the
    // envelope entry, including a probe response already in flight.
    m_abandonedTransfers.insert(cancel.id);
    // Stop any frame-sliced check running on this side (the passive peer may
    // be hashing targets). Its done(false) emits no probe response.
    auto job = m_checkJobs.find(cancel.id);
    if (job != m_checkJobs.end()) {
        auto done = job->done;
        m_checkJobs.erase(job);
        done(false);
    }
    auto it = m_transfers.find(cancel.id);
    if (it == m_transfers.end() || !it->cancelled) {
        if (it != m_transfers.end()) {
            it->cancelled = true;
            // Same self-transfer echo rule as FileCancel: only the receiving
            // half reports completion; the sender husk is dropped by loopback.
            if (it->weAreSender && isSelfTransfer(peerId))
                return;
        }
        finishTransfer(cancel.id, false,
                       cancel.reason.isEmpty() ? QStringLiteral("已放弃当前批任务")
                                               : cancel.reason);
    }
    emit checkFinished(cancel.id);
}

void FileService::abandonTransfer(const QUuid& id, const QString& reason)
{
    auto it = m_transfers.find(id);
    if (it == m_transfers.end())
        return;
    TransferCancel cancel;
    cancel.id = id;
    cancel.reason = reason.isEmpty() ? QStringLiteral("已放弃当前批任务") : reason;

    // Tombstone locally so no in-flight reply can revive this batch.
    m_abandonedTransfers.insert(id);
    auto job = m_checkJobs.find(id);
    if (job != m_checkJobs.end()) {
        auto done = job->done;
        m_checkJobs.erase(job);
        done(false);
    }

    // Tell the peer to stop checking and to ignore all later messages for id.
    // On a self-transfer this echo reaches the loopback peer through the normal
    // transfer-message forwarding at the envelope entry.
    m_client->sendTo(it->peerId, PeerMessageType::FileAbandon,
                     msg::encode(cancel), Channel::Control);

    it->cancelled = true;
    it->prechecking = false;
    finishTransfer(id, false, cancel.reason);
    emit checkFinished(id);
}

void FileService::closeFile(TransferState& state)
{
    if (state.sourceFile) {
        delete state.sourceFile;
        state.sourceFile = nullptr;
    }
    if (!state.file)
        return;
    const QString outputPath = state.currentOutputPath;
    const QString relativePath = state.currentRelativePath;
    state.file->flush();
    state.file->close();
    delete state.file;
    state.file = nullptr;
    state.currentOutputPath.clear();

    // Apply source permissions only after the last chunk is flushed and the
    // handle is closed: a read-only mode set earlier could block writes on
    // some platforms. Unknown (0) leaves the OS default untouched.
    if (state.weAreSender || outputPath.isEmpty())
        return;
    for (const TransferEntry& entry : state.entries) {
        if (entry.relativePath == relativePath) {
            core::applyFilePermissions(outputPath, entry.permissions, false);
            break;
        }
    }
}

void FileService::emitProgress(TransferState& state)
{
    // emitFileState owns the refresh tick: both signals are emitted together
    // so the dialog's overall bar and per-file rows stay in sync.
    if (state.progressEmitStarted
        && state.lastProgressEmit.elapsed() < kProgressEmitIntervalMs)
        return;
    const double elapsed = std::max<qint64>(1, state.timer.elapsed()) / 1000.0;
    emit transferProgress(state.id, state.currentRelativePath, state.transferredBytes,
                          state.totalBytes, state.transferredBytes / elapsed);
}

void FileService::emitFileState(const QUuid& id, const QString& relativePath,
                                TransferFileStatus status, quint64 fileDone, quint64 fileTotal)
{
    if (status == TransferFileStatus::Transferring) {
        auto it = m_transfers.find(id);
        if (it != m_transfers.end()) {
            TransferState& state = *it;
            if (state.progressEmitStarted
                && state.lastProgressEmit.elapsed() < kProgressEmitIntervalMs)
                return;
            state.progressEmitStarted = true;
            state.lastProgressEmit.restart();
        }
    }
    emit transferFileState(id, relativePath, static_cast<int>(status), fileDone, fileTotal);
}

// Seed the dialog's per-file table with every entry as pending.
void FileService::announceFiles(const TransferState& state)
{
    for (const TransferEntry& entry : state.entries)
        emitFileState(state.id, entry.relativePath, TransferFileStatus::Pending, 0, entry.size);
}

void FileService::finishTransfer(const QUuid& id, bool ok, const QString& error)
{
    auto it = m_transfers.find(id);
    if (it == m_transfers.end())
        return;
    closeFile(*it);
    m_transfers.remove(id);
    m_sendScheduled.remove(id);
    emit transferFinished(id, ok, error);
    emit log(QStringLiteral("传输%1：%2")
                 .arg(ok ? QStringLiteral("完成") : QStringLiteral("失败"),
                      error.isEmpty() ? QStringLiteral("成功") : error));
}

} // namespace relayer::client

#include "file_service.moc"
