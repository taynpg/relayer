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
    state.awaitingAccept = true;
    state.conflict = policy;
    state.totalBytes = totalSizeOf(offer.entries);
    state.timer.start();
    m_transfers.insert(offer.id, state);

    emit transferCreated(offer.id, offer, true);
    announceFiles(state);
    m_client->sendTo(peerId, PeerMessageType::FileOffer, msg::encode(offer), Channel::Control);
    scheduleAcceptFallback(offer.id);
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
    state.awaitingAccept = true;
    state.conflict = policy;
    state.totalBytes = totalSizeOf(offer.entries);
    state.timer.start();
    m_transfers.insert(offer.id, state);

    emit transferCreated(offer.id, offer, true);
    announceFiles(state);
    m_client->sendTo(peerId, PeerMessageType::FileOffer, msg::encode(offer), Channel::Control);
    scheduleAcceptFallback(offer.id);
    return offer.id;
}

bool FileService::isSelfTransfer(const QString& peerId) const
{
    return m_client && !peerId.isEmpty() && peerId == m_client->clientId();
}

// Unattended transfers must never stall waiting for a confirmation packet.
// The peer auto-accepts on receipt; this timer also covers a lost FileAccept
// (or a self-transfer, where the offer loops back to this same service).
void FileService::scheduleAcceptFallback(const QUuid& id)
{
    QTimer::singleShot(500, this, [this, id]() {
        auto it = m_transfers.find(id);
        if (it != m_transfers.end() && it->awaitingAccept)
            acceptTransferLocally(id);
    });
}

// Drive the accepting side of a transfer using the state we already hold,
// equivalent to handleAccept() with accepted=true.
void FileService::acceptTransferLocally(const QUuid& id)
{
    auto it = m_transfers.find(id);
    if (it == m_transfers.end() || !it->awaitingAccept)
        return;
    it->awaitingAccept = false;
    emit transferAccepted(id, true, {});
    if (it->weAreSender)
        startSending(id);
    else
        createDirectories(*it);
}

void FileService::handleOffer(const QString& peerId, const TransferOffer& offer)
{
    if (m_transfers.contains(offer.id)) {
        // Our own offer looped back from the server. The loopback peer owns
        // the receiving half; ignoring it here keeps one state per side.
        if (isSelfTransfer(peerId))
            return;
        // A duplicate from a real peer: resolve it so the transfer cannot stall.
        acceptTransferLocally(offer.id);
        return;
    }

    TransferState state;
    state.id = offer.id;
    state.peerId = peerId;
    state.entries = offer.entries;
    state.targetDir = offer.role == TransferRole::Push ? offer.targetDir : QString();
    state.weAreSender = offer.role == TransferRole::Pull;
    state.outgoing = false;
    state.awaitingOfferResponse = true;
    // The same-name policy is a local setting; the sender's value is only a
    // hint and must not override what this user chose in Settings.
    state.conflict = m_conflictPolicy;
    state.totalBytes = totalSizeOf(offer.entries);
    state.timer.start();
    m_transfers.insert(offer.id, state);

    emit log(QStringLiteral("收到 %1 的传输请求：%2 个条目，%3 字节（自动接受，同名策略：%4）")
                 .arg(peerId)
                 .arg(offer.entries.size())
                 .arg(state.totalBytes)
                 .arg(policyName(state.conflict)));
    emit transferCreated(offer.id, offer, false);
    announceFiles(state);
    // Accepting the transfer is unattended; per-file conflicts are still
    // decided by the local policy (Ask prompts one by one).
    respondToOffer(offer.id, true, state.conflict);
}

void FileService::respondToOffer(const QUuid& id, bool accepted, ConflictPolicy policy)
{
    auto it = m_transfers.find(id);
    if (it == m_transfers.end() || !it->awaitingOfferResponse)
        return;

    TransferAccept response;
    response.id = id;
    response.accepted = accepted;
    response.conflict = policy;
    response.reason = accepted ? QString() : QStringLiteral("对方拒绝传输");
    m_client->sendTo(it->peerId, PeerMessageType::FileAccept,
                     msg::encode(response), Channel::Control);

    it->awaitingOfferResponse = false;
    it->conflict = policy;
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
    closeFile(*it);
    QMetaObject::invokeMethod(this, [this, id]() { sendNextChunk(id); }, Qt::QueuedConnection);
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
        QMetaObject::invokeMethod(this, [this, id]() { sendNextChunk(id); }, Qt::QueuedConnection);
        return;
    }

    TransferData data;
    data.id = id;
    data.relativePath = state.currentRelativePath;
    data.offset = state.fileOffset;
    data.totalSize = entry.size;
    data.data = chunk;
    if (!m_client->sendTo(state.peerId, PeerMessageType::FileData,
                          msg::encode(data), Channel::Data)) {
        finishTransfer(id, false, QStringLiteral("数据通道发送失败"));
        return;
    }

    state.fileOffset += static_cast<quint64>(chunk.size());
    state.transferredBytes += static_cast<quint64>(chunk.size());
    if (reportProgress) {
        emitProgress(state);
        emitFileState(id, state.currentRelativePath, TransferFileStatus::Transferring,
                      state.fileOffset, entry.size);
    }
    QMetaObject::invokeMethod(this, [this, id]() { sendNextChunk(id); }, Qt::QueuedConnection);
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
    const QString target = QDir::cleanPath(base + QStringLiteral("/") + relative);
    if (!target.startsWith(base, Qt::CaseInsensitive)) {
        emit log(QStringLiteral("拒绝越界路径：%1").arg(relativePath));
        return false;
    }

    const bool exists = QFileInfo::exists(target);
    if (state.conflict == ConflictPolicy::Skip && exists)
        return true; // deliberate skip, handled by processData()

    if (state.conflict == ConflictPolicy::Ask && exists
        && !state.approvedOverwrites.contains(relativePath)) {
        // Rough check: compare the sender's size/first-64KiB fingerprint with
        // the file already on disk. The prompt shows whether they probably
        // match; the user still decides what to do about it.
        QString incomingFingerprint;
        quint64 incomingSize = 0;
        for (const TransferEntry& entry : state.entries) {
            if (entry.relativePath == relativePath) {
                incomingFingerprint = entry.fingerprint;
                incomingSize = entry.size;
                break;
            }
        }
        quint64 localSize = 0;
        const QString localFingerprint = quickFingerprint(target, &localSize);
        state.currentRelativePath = relativePath;
        state.awaitingConflict = true;
        // The GUI answers from inside this signal's call stack: its modal box
        // runs a nested event loop and calls resolveConflict() before the
        // triggering chunk has been queued by processData(). Defer the prompt
        // to the next event-loop turn so resolveConflict() always sees the
        // chunk in pendingData and actually writes it on "overwrite".
        QMetaObject::invokeMethod(this, [this, id = state.id, relativePath,
                                          incomingFingerprint, incomingSize,
                                          localFingerprint, localSize]() {
            emit conflictPrompt(id, relativePath, incomingFingerprint, incomingSize,
                                localFingerprint, localSize);
        }, Qt::QueuedConnection);
        return true; // no output file: handleData buffers the chunk until the answer
    }

    QString finalTarget = target;
    if (state.conflict == ConflictPolicy::Rename && QFileInfo::exists(target)) {
        const QFileInfo info(target);
        for (int i = 1; i < 10000; ++i) {
            const QString candidate = info.absolutePath() + QStringLiteral("/")
                    + info.completeBaseName() + QStringLiteral("_") + QString::number(i)
                    + (info.suffix().isEmpty() ? QString() : QStringLiteral(".") + info.suffix());
            if (!QFileInfo::exists(candidate)) {
                finalTarget = candidate;
                break;
            }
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
    if (it == m_transfers.end() || !it->awaitingConflict) {
        // A self-transfer's prompt belongs to the loopback half.
        if (m_loopbackPeer)
            m_loopbackPeer->resolveConflict(id, decision);
        return;
    }
    TransferState& state = *it;
    const QString promptedPath = state.currentRelativePath;
    state.awaitingConflict = false;
    const QList<TransferData> pending = state.pendingData;
    state.pendingData.clear();

    if (decision == ConflictDecision::Cancel) {
        cancelTransfer(id, QStringLiteral("用户取消同名冲突"));
        return;
    }
    if (decision == ConflictDecision::Overwrite)
        state.approvedOverwrites.insert(promptedPath);
    else if (decision == ConflictDecision::OverwriteAll)
        state.conflict = ConflictPolicy::Overwrite;
    else if (decision == ConflictDecision::SkipAll)
        state.conflict = ConflictPolicy::Skip;

    const bool skip = decision == ConflictDecision::Skip
            || decision == ConflictDecision::SkipAll;
    if (skip) {
        state.skippedFiles.insert(promptedPath);
        emitFileState(id, promptedPath, TransferFileStatus::Skipped, 0, 0);
    }
    // Data buffered while the prompt was open is replayed in order. If a later
    // file also conflicts, processData() queues the rest again for its answer.
    for (const TransferData& data : pending) {
        if (skip && data.relativePath == promptedPath)
            continue;
        processData(state, data);
    }
    // Replaying may open another prompt for a later file. Finish only when all
    // buffered data is written and no new conflict is waiting.
    if (state.endReceived && !state.awaitingConflict && state.pendingData.isEmpty()) {
        state.endReceived = false;
        finishTransfer(id, state.endOk, state.endError);
    }
}

void FileService::processData(TransferState& state, const TransferData& data)
{
    if (state.cancelled || state.awaitingConflict) {
        state.pendingData.append(data);
        return;
    }

    if (!state.file || state.currentRelativePath != data.relativePath) {
        closeFile(state);
        if (!prepareOutputFile(state, data.relativePath, data.offset)) {
            emitFileState(state.id, data.relativePath, TransferFileStatus::Failed,
                          data.offset, data.totalSize);
            finishTransfer(state.id, false, QStringLiteral("无法写入目标文件"));
            return;
        }
        if (state.awaitingConflict) {
            state.pendingData.append(data);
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
}

void FileService::handleEnd(const QString& peerId, const TransferEnd& end)
{
    Q_UNUSED(peerId)
    auto it = m_transfers.find(end.id);
    if (it == m_transfers.end())
        return;
    if (it->awaitingConflict) {
        it->endReceived = true;
        it->endOk = end.ok;
        it->endError = end.error;
        return;
    }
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
    it->awaitingConflict = false;
    it->pendingData.clear();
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
    emit transferFinished(id, ok, error);
    emit log(QStringLiteral("传输%1：%2")
                 .arg(ok ? QStringLiteral("完成") : QStringLiteral("失败"),
                      error.isEmpty() ? QStringLiteral("成功") : error));
}

} // namespace relayer::client
