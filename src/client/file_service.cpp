#include "file_service.h"

#include "protocol.h"
#include "quick_check.h"

#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QDirIterator>
#include <QtCore/QFileInfo>
#include <QtCore/QMetaObject>
#include <QtCore/QTimer>

#include <algorithm>

using namespace relayer::core;

namespace relayer::client {

namespace {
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
        return true;
    default:
        return false;
    }
}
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
        // The receiving half decides the same-name policy for an incoming
        // transfer, so it must follow the same local setting.
        connect(m_loopbackPeer, &FileService::conflictPrompt,
                this, &FileService::conflictPrompt);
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
    }
    // Periodically detect transfers whose receiver has stopped acknowledging.
    // Only the primary (sender-capable) instance runs the watchdog.
    if (!isLoopbackPeer) {
        m_ackWatchdog.setInterval(core::kAckTimeoutMs / 3);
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
                            static_cast<quint64>(info.size()), {} });
            continue;
        }

        result.append({ info.absoluteFilePath(), info.fileName(), true, 0, {} });
        QDirIterator iterator(info.absoluteFilePath(),
                              QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::Readable,
                              QDirIterator::Subdirectories);
        while (iterator.hasNext()) {
            iterator.next();
            const QFileInfo child = iterator.fileInfo();
            const QString relative = info.fileName() + QStringLiteral("/")
                    + QDir(info.absoluteFilePath()).relativeFilePath(child.absoluteFilePath());
            result.append({ child.absoluteFilePath(), relative, child.isDir(),
                            child.isDir() ? 0 : static_cast<quint64>(child.size()), {} });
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
        if (msg::decode(envelope.body, &data))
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

    TransferOffer offer;
    offer.id = QUuid::createUuid();
    offer.role = TransferRole::Push;
    offer.targetDir = targetDir;
    offer.conflict = policy;
    offer.entries = entries;
    // Send the rough-check fingerprint along with each file so the receiver
    // can tell whether an existing same-name file is probably the same data.
    for (TransferEntry& entry : offer.entries) {
        if (!entry.isDir && !entry.sourcePath.isEmpty())
            entry.fingerprint = quickFingerprint(entry.sourcePath);
    }

    TransferState state;
    state.id = offer.id;
    state.peerId = peerId;
    state.targetDir = targetDir;
    state.entries = offer.entries;
    state.weAreSender = true;
    state.outgoing = true;
    state.role = TransferRole::Push;
    state.awaitingAccept = true;
    state.conflict = policy;
    state.totalBytes = totalSizeOf(offer.entries);
    state.timer.start();
    m_transfers.insert(offer.id, state);

    emit transferCreated(offer.id, offer, true);
    announceFiles(state);
    m_client->sendTo(peerId, PeerMessageType::FileOffer, msg::encode(offer), Channel::Control);
    // No accept fallback: the sender must wait for the receiver's precheck
    // decisions before a single byte goes on the data channel.
    return offer.id;
}

QUuid FileService::pullFiles(const QString& peerId, const QList<TransferEntry>& entries,
                             const QString& targetDir, ConflictPolicy policy)
{
    if (entries.isEmpty())
        return {};

    TransferOffer offer;
    offer.id = QUuid::createUuid();
    offer.role = TransferRole::Pull;
    offer.targetDir = targetDir;
    offer.conflict = policy;
    offer.entries = entries;
    // For a self-pull the entries name local files. Fingerprint them here so
    // the receiving half can run the same rough check as a network transfer.
    if (isSelfTransfer(peerId)) {
        for (TransferEntry& entry : offer.entries) {
            if (!entry.isDir && !entry.sourcePath.isEmpty())
                entry.fingerprint = quickFingerprint(entry.sourcePath);
        }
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
    // send the offer with decisions. Nothing is requested until then.
    beginPrecheck(offer.id);
    return offer.id;
}

bool FileService::isSelfTransfer(const QString& peerId) const
{
    return m_client && !peerId.isEmpty() && peerId == m_client->clientId();
}

bool FileService::isAwaitingConflict(const QUuid& id) const
{
    auto it = m_transfers.constFind(id);
    if (it != m_transfers.constEnd() && it->prechecking)
        return true;
    return m_loopbackPeer && m_loopbackPeer->isAwaitingConflict(id);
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

// Send the offer held in state. For a pull the receiver has already prechecked
// locally, so the offer carries its decisions; the sender applies them on
// receipt and never sends a skipped file.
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
    // The same-name policy is a local setting; the sender's value is only a
    // hint and must not override what this user chose in Settings.
    state.conflict = m_conflictPolicy;
    state.totalBytes = totalSizeOf(offer.entries);
    state.timer.start();
    // Pull offers carry the receiver's decisions from its local precheck.
    if (state.weAreSender)
        applyResolutions(state, offer.resolutions);
    m_transfers.insert(offer.id, state);

    emit log(QStringLiteral("收到 %1 的传输请求：%2 个条目，%3 字节（同名策略：%4）")
                 .arg(peerId)
                 .arg(offer.entries.size())
                 .arg(state.totalBytes)
                 .arg(policyName(state.conflict)));
    emit transferCreated(offer.id, offer, false);
    announceFiles(state);

    if (state.weAreSender) {
        // Pull responder: decisions came with the offer, so accept immediately.
        respondToOffer(offer.id, true, state.conflict);
    } else {
        // Push receiver: precheck locally before replying. The accept carries
        // the decisions so the sender cannot stream a file we will skip.
        beginPrecheck(offer.id);
    }
}

// Build one decision per entry by inspecting every target path on disk. Ask
// is the only policy that needs the user; the others resolve synchronously.
void FileService::beginPrecheck(const QUuid& id)
{
    auto it = m_transfers.find(id);
    if (it == m_transfers.end() || it->weAreSender)
        return;
    TransferState& state = *it;
    state.prechecking = true;
    state.precheckQueue.clear();
    state.precheckCursor = 0;
    state.resolutions.clear();

    for (int i = 0; i < state.entries.size(); ++i) {
        const TransferEntry& entry = state.entries.at(i);
        TransferResolution res;
        res.relativePath = entry.relativePath;
        res.action = TransferAction::Send;
        res.targetName = state.renames.value(entry.relativePath);

        if (!entry.isDir && state.targetDir.isEmpty() == false) {
            QString relative = entry.relativePath;
            relative.replace(QLatin1Char('\\'), QLatin1Char('/'));
            while (relative.startsWith(QLatin1Char('/')))
                relative.remove(0, 1);
            const QString target = QDir::cleanPath(
                    QDir::cleanPath(state.targetDir) + QStringLiteral("/") + relative);
            if (QFileInfo::exists(target)) {
                switch (state.conflict) {
                case ConflictPolicy::Skip:
                    res.action = TransferAction::Skip;
                    break;
                case ConflictPolicy::Rename: {
                    const QFileInfo info(target);
                    for (int n = 1; n < 10000; ++n) {
                        const QString candidate = info.absolutePath() + QStringLiteral("/")
                                + info.completeBaseName() + QStringLiteral("_")
                                + QString::number(n)
                                + (info.suffix().isEmpty() ? QString()
                                                           : QStringLiteral(".") + info.suffix());
                        if (!QFileInfo::exists(candidate)) {
                            res.targetName = QDir(state.targetDir).relativeFilePath(candidate);
                            break;
                        }
                    }
                    break;
                }
                case ConflictPolicy::Ask: {
                    PendingConflict pending;
                    pending.entryIndex = i;
                    pending.incomingFingerprint = entry.fingerprint;
                    pending.incomingSize = entry.size;
                    quint64 localSize = 0;
                    pending.localFingerprint = quickFingerprint(target, &localSize);
                    pending.localSize = localSize;
                    state.precheckQueue.append(pending);
                    break;
                }
                case ConflictPolicy::Overwrite:
                    break;
                }
            }
        }
        state.resolutions.append(res);
    }

    emitNextPrecheckPrompt(id);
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

    if (state.awaitingOfferResponse) {
        respondToOffer(id, true, state.conflict, state.resolutions);
    } else {
        // Pull initiator: after local precheck, send the offer with decisions.
        state.awaitingAccept = true;
        sendOffer(id);
    }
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
    it->lastAckTimer.restart();
    closeFile(*it);
    pumpSending(id);
}

void FileService::sendNextChunk(const QUuid& id)
{
    auto it = m_transfers.find(id);
    if (it == m_transfers.end() || it->cancelled)
        return;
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
            return;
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
        pumpSending(id);
        return;
    }

    TransferData data;
    data.id = id;
    data.relativePath = state.currentRelativePath;
    data.offset = state.fileOffset;
    data.totalSize = entry.size;
    data.data = chunk;
    data.sequence = state.nextSequence;
    if (!m_client->sendTo(state.peerId, PeerMessageType::FileData,
                          msg::encode(data), Channel::Data)) {
        finishTransfer(id, false, QStringLiteral("数据通道发送失败"));
        return;
    }
    ++state.nextSequence;

    state.fileOffset += static_cast<quint64>(chunk.size());
    state.transferredBytes += static_cast<quint64>(chunk.size());
    if (reportProgress) {
        emitProgress(state);
        emitFileState(id, state.currentRelativePath, TransferFileStatus::Transferring,
                      state.fileOffset, entry.size);
    }
    pumpSending(id);
}

// Keep at most core::kTransferWindowChunks unacknowledged chunks in flight.
// The receiver writes each chunk to disk before returning a cumulative ack,
// so this bounds how much data can pile up inside the relay server. Control
// traffic is unaffected: it travels on the separate control socket.
void FileService::pumpSending(const QUuid& id)
{
    auto it = m_transfers.find(id);
    if (it == m_transfers.end() || it->cancelled || !it->weAreSender)
        return;
    TransferState& state = *it;
    const quint64 inFlight = state.nextSequence - state.ackedSequence;
    if (inFlight >= static_cast<quint64>(core::kTransferWindowChunks))
        return; // window full: wait for the next cumulative ack
    // Only one pump may be queued per transfer. Without this, ack arrivals and
    // chunk sends enqueue parallel callbacks that race on the same file and
    // sequence counters, skipping chunks or reading EOF too early.
    if (m_sendScheduled.contains(id))
        return;
    m_sendScheduled.insert(id);
    QMetaObject::invokeMethod(this, [this, id]() {
        m_sendScheduled.remove(id);
        sendNextChunk(id);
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
        state.ackedSequence = ack.ackedSequence;
        state.lastAckTimer.restart();
    }
    pumpSending(ack.id);
}

void FileService::checkAckTimeouts()
{
    QList<QUuid> timedOut;
    for (auto it = m_transfers.constBegin(); it != m_transfers.constEnd(); ++it) {
        const TransferState& state = it.value();
        if (!state.weAreSender || state.cancelled)
            continue;
        if (state.nextSequence <= state.ackedSequence)
            continue; // nothing in flight
        if (state.lastAckTimer.elapsed() >= core::kAckTimeoutMs)
            timedOut.append(it.key());
    }
    for (const QUuid& id : timedOut)
        finishTransfer(id, false, QStringLiteral("接收端确认超时"));
}

bool FileService::prepareOutputFile(TransferState& state, const QString& relativePath,
                                    quint64 offset)
{
    QString relative = relativePath;
    relative.replace('\\', '/');
    while (relative.startsWith('/'))
        relative.remove(0, 1);
    if (relative.isEmpty() || relative.contains(QStringLiteral(".."))) {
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
    return true;
}

void FileService::createDirectories(const TransferState& state)
{
    if (state.targetDir.isEmpty())
        return;
    for (const TransferEntry& entry : state.entries) {
        if (entry.isDir)
            QDir().mkpath(QDir(state.targetDir).filePath(entry.relativePath));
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
    if (it == m_transfers.end() || !it->prechecking) {
        // A self-transfer's precheck belongs to the loopback half.
        if (m_loopbackPeer)
            m_loopbackPeer->resolveConflict(id, decision);
        return;
    }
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
    // slide its window forward. Ordered delivery on the data socket guarantees
    // acks arrive in sequence; take max to be robust against duplicates.
    core::TransferAck ack;
    ack.id = data.id;
    ack.ackedSequence = data.sequence;
    if (data.sequence > state.ackedSequence)
        state.ackedSequence = data.sequence;
    m_client->sendTo(state.peerId, PeerMessageType::FileAck,
                     msg::encode(ack), Channel::Data);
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

void FileService::closeFile(TransferState& state)
{
    if (state.sourceFile) {
        delete state.sourceFile;
        state.sourceFile = nullptr;
    }
    if (!state.file)
        return;
    state.file->flush();
    state.file->close();
    delete state.file;
    state.file = nullptr;
}

void FileService::emitProgress(const TransferState& state)
{
    const double elapsed = std::max<qint64>(1, state.timer.elapsed()) / 1000.0;
    emit transferProgress(state.id, state.currentRelativePath, state.transferredBytes,
                          state.totalBytes, state.transferredBytes / elapsed);
}

void FileService::emitFileState(const QUuid& id, const QString& relativePath,
                                TransferFileStatus status, quint64 fileDone, quint64 fileTotal)
{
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
