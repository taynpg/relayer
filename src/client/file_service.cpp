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
} // namespace

FileService::FileService(RelayClient* client, QObject* parent)
    : QObject(parent)
    , m_client(client)
{
}

FileService::~FileService()
{
    for (TransferState& state : m_transfers)
        closeFile(state);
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
    Q_UNUSED(channel)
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
    state.localCopy = isSelfTransfer(peerId);
    m_transfers.insert(offer.id, state);

    emit transferCreated(offer.id, offer, true);
    announceFiles(state);
    if (state.localCopy) {
        // A single service cannot be both sender and receiver over the relay
        // loopback. When the peer is this client, copy on disk instead.
        emit log(QStringLiteral("自通信：本地复制 %1 个条目到 %2")
                     .arg(offer.entries.size()).arg(targetDir));
        emit transferAccepted(offer.id, true, {});
        startLocalCopy(offer.id);
    } else {
        m_client->sendTo(peerId, PeerMessageType::FileOffer, msg::encode(offer), Channel::Control);
        scheduleAcceptFallback(offer.id);
    }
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

    TransferState state;
    state.id = offer.id;
    state.peerId = peerId;
    state.targetDir = targetDir;
    state.entries = entries;
    state.weAreSender = false;
    state.outgoing = true;
    state.awaitingAccept = true;
    state.conflict = policy;
    state.totalBytes = totalSizeOf(entries);
    state.timer.start();
    state.localCopy = isSelfTransfer(peerId);
    m_transfers.insert(offer.id, state);

    emit transferCreated(offer.id, offer, true);
    announceFiles(state);
    if (state.localCopy) {
        // Downloading from ourselves: entries carry real local source paths,
        // so copy them straight into targetDir without a network round trip.
        emit log(QStringLiteral("自通信：本地下载 %1 个条目到 %2")
                     .arg(entries.size()).arg(targetDir));
        emit transferAccepted(offer.id, true, {});
        startLocalCopy(offer.id);
    } else {
        m_client->sendTo(peerId, PeerMessageType::FileOffer, msg::encode(offer), Channel::Control);
        scheduleAcceptFallback(offer.id);
    }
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
        // A local-copy self-transfer never sends an offer, so a loopback here
        // is a stale/duplicate frame — ignore it and let the local copy run.
        // Legacy loopback (no local copy) is accepted so it cannot stall.
        TransferState& existing = m_transfers[offer.id];
        if (existing.localCopy)
            return;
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
            emitFileState(id, entry.relativePath, TransferFileStatus::Transferring, 0, entry.size);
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
            finishTransfer(id, true, {});
            return;
        }
    }

    const TransferEntry& entry = state.entries.at(state.currentIndex);
    const QByteArray chunk = state.file->read(core::kChunkSize);
    if (chunk.isEmpty()) {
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
    emitProgress(state);
    emitFileState(id, state.currentRelativePath, TransferFileStatus::Transferring,
                  state.fileOffset, entry.size);
    QMetaObject::invokeMethod(this, [this, id]() { sendNextChunk(id); }, Qt::QueuedConnection);
}

// Self-transfer runs entirely on this host. Source paths in the entries are
// real local paths (the "remote" browser was this machine), so we stream each
// file to targetDir/relativePath using the same conflict policy and progress
// signals as a network transfer, without bouncing a frame off the server.
void FileService::startLocalCopy(const QUuid& id)
{
    auto it = m_transfers.find(id);
    if (it == m_transfers.end() || !it->localCopy)
        return;
    it->currentIndex = 0;
    it->fileOffset = 0;
    createDirectories(*it);
    QMetaObject::invokeMethod(this, [this, id]() { copyNextLocalChunk(id); },
                              Qt::QueuedConnection);
}

void FileService::copyNextLocalChunk(const QUuid& id)
{
    auto it = m_transfers.find(id);
    if (it == m_transfers.end() || it->cancelled || !it->localCopy)
        return;
    TransferState& state = *it;

    if (!state.sourceFile || !state.sourceFile->isOpen()) {
        delete state.sourceFile;
        state.sourceFile = nullptr;
        while (state.currentIndex < state.entries.size()) {
            const TransferEntry& entry = state.entries.at(state.currentIndex);
            if (entry.isDir) {
                ++state.currentIndex;
                continue;
            }
            auto* source = new QFile(entry.sourcePath);
            if (!source->open(QIODevice::ReadOnly)) {
                emit log(QStringLiteral("无法读取文件：%1").arg(entry.sourcePath));
                emitFileState(id, entry.relativePath, TransferFileStatus::Failed, 0, entry.size);
                delete source;
                ++state.currentIndex;
                continue;
            }
            state.sourceFile = source;
            state.fileOffset = 0;
            prepareOutputFile(state, entry.relativePath, 0);
            if (!state.file) {
                // Skipped (conflict policy) or rejected as an unsafe path.
                emitFileState(id, entry.relativePath, TransferFileStatus::Skipped, 0, entry.size);
                delete state.sourceFile;
                state.sourceFile = nullptr;
                closeFile(state);
                ++state.currentIndex;
                continue;
            }
            emitFileState(id, entry.relativePath, TransferFileStatus::Transferring, 0, entry.size);
            break;
        }
        if (!state.sourceFile) {
            finishTransfer(id, true, {});
            return;
        }
    }

    const QByteArray chunk = state.sourceFile->read(core::kChunkSize);
    if (chunk.isEmpty()) {
        const TransferEntry& doneEntry = state.entries.at(state.currentIndex);
        emitFileState(id, doneEntry.relativePath, TransferFileStatus::Done,
                      doneEntry.size, doneEntry.size);
        delete state.sourceFile;
        state.sourceFile = nullptr;
        closeFile(state);
        ++state.currentIndex;
        QMetaObject::invokeMethod(this, [this, id]() { copyNextLocalChunk(id); },
                                  Qt::QueuedConnection);
        return;
    }

    if (state.file->write(chunk) != chunk.size()) {
        emitFileState(id, state.currentRelativePath, TransferFileStatus::Failed,
                      state.fileOffset, state.entries.at(state.currentIndex).size);
        finishTransfer(id, false, QStringLiteral("写入文件失败"));
        return;
    }
    state.fileOffset += static_cast<quint64>(chunk.size());
    state.transferredBytes += static_cast<quint64>(chunk.size());
    emitProgress(state);
    emitFileState(id, state.currentRelativePath, TransferFileStatus::Transferring,
                  state.fileOffset, state.entries.at(state.currentIndex).size);
    QMetaObject::invokeMethod(this, [this, id]() { copyNextLocalChunk(id); },
                              Qt::QueuedConnection);
}

void FileService::prepareOutputFile(TransferState& state, const QString& relativePath,
                                    quint64 offset)
{
    QString relative = relativePath;
    relative.replace('\\', '/');
    while (relative.startsWith('/'))
        relative.remove(0, 1);
    if (relative.isEmpty() || relative.contains(QStringLiteral(".."))) {
        emit log(QStringLiteral("拒绝非法相对路径：%1").arg(relativePath));
        return;
    }

    const QString base = QDir::cleanPath(state.targetDir);
    const QString target = QDir::cleanPath(base + QStringLiteral("/") + relative);
    if (!target.startsWith(base, Qt::CaseInsensitive)) {
        emit log(QStringLiteral("拒绝越界路径：%1").arg(relativePath));
        return;
    }

    const bool exists = QFileInfo::exists(target);
    if (state.conflict == ConflictPolicy::Skip && exists)
        return;

    if (state.conflict == ConflictPolicy::Ask && exists && !state.localCopy) {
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
        emit conflictPrompt(state.id, relativePath, incomingFingerprint,
                            incomingSize, localFingerprint, localSize);
        return; // no output file: handleData buffers the chunk until the answer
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
        return;
    }
    state.file = file;
    state.currentRelativePath = relativePath;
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
    if (it == m_transfers.end() || !it->awaitingConflict)
        return;
    TransferState& state = *it;
    const QString promptedPath = state.currentRelativePath;
    state.awaitingConflict = false;
    const QList<TransferData> pending = state.pendingData;
    state.pendingData.clear();

    if (decision == ConflictDecision::Cancel) {
        cancelTransfer(id, QStringLiteral("用户取消同名冲突"));
        return;
    }
    if (decision == ConflictDecision::OverwriteAll)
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
}

void FileService::processData(TransferState& state, const TransferData& data)
{
    if (state.cancelled || state.awaitingConflict) {
        state.pendingData.append(data);
        return;
    }

    if (!state.file || state.currentRelativePath != data.relativePath) {
        closeFile(state);
        prepareOutputFile(state, data.relativePath, data.offset);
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
    finishTransfer(end.id, end.ok, end.error);
}

void FileService::handleCancel(const QString& peerId, const TransferCancel& cancel)
{
    Q_UNUSED(peerId)
    auto it = m_transfers.find(cancel.id);
    if (it == m_transfers.end())
        return;
    it->cancelled = true;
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
