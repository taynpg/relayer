#pragma once

#include "relay_client.h"

#include <QElapsedTimer>
#include <QFile>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QStringList>
#include <QUuid>

namespace relayer::client {

// User answer to one same-name conflict. All/skip-all apply to the rest of
// the transfer; Cancel aborts the batch (closing the prompt means cancel).
enum class ConflictDecision : quint8 { Overwrite, OverwriteAll, Skip, SkipAll, Cancel };

using core::Channel;
using core::ConflictPolicy;
using core::Envelope;
using core::FileEntry;
using core::PeerMessageType;
using core::TransferEntry;
using core::TransferFileStatus;
using core::TransferOffer;
using core::TransferRole;

// Shared by the GUI and relayer-cli. Handles inbound file-system requests and
// drives push/pull transfers. Large files are sent as bounded chunks on the
// data channel; all negotiation stays on the control channel.
class FileService : public QObject
{
    Q_OBJECT

public:
    explicit FileService(RelayClient* client, QObject* parent = nullptr);
    ~FileService() override;

    // A second FileService sharing the same RelayClient acts as the receiving
    // peer for self-transfers, so they use the exact same code path as a real
    // peer transfer (including same-name conflict prompts).

    void listRemote(const QString& peerId, const QString& path, const QString& filter = {});
    void createRemoteDir(const QString& peerId, const QString& path);
    void renameRemote(const QString& peerId, const QString& from, const QString& to);
    void deleteRemote(const QString& peerId, const QString& path);
    void requestFileInfo(const QString& peerId, const QString& path);

    QUuid pushFiles(const QString& peerId, const QStringList& sourcePaths,
                    const QString& targetDir,
                    ConflictPolicy policy = ConflictPolicy::Ask);
    // Like pushFiles, but the caller supplies relative paths so the destination
    // name can differ from the source name (used by the path mapping table).
    QUuid pushEntries(const QString& peerId, const QList<TransferEntry>& entries,
                      const QString& targetDir,
                      ConflictPolicy policy = ConflictPolicy::Ask);
    QUuid pullFiles(const QString& peerId, const QList<TransferEntry>& entries,
                    const QString& targetDir,
                    ConflictPolicy policy = ConflictPolicy::Ask);
    void respondToOffer(const QUuid& id, bool accepted,
                        ConflictPolicy policy = ConflictPolicy::Overwrite);
    void cancelTransfer(const QUuid& id, const QString& reason = {});

    // Same-name policy comes from the local settings dialog, not from the
    // sender's offer. The CLI sets Overwrite to stay unattended.
    void setConflictPolicy(ConflictPolicy policy);
    ConflictPolicy conflictPolicy() const { return m_conflictPolicy; }

    static QList<FileEntry> listLocal(const QString& path, const QString& filter,
                                      QString* error = nullptr);
    static FileEntry localEntry(const QString& path, bool* ok = nullptr);
    static QList<TransferEntry> expandLocalPaths(const QStringList& paths);

public slots:
    void onEnvelopeReceived(const Envelope& envelope, Channel channel);
    void resolveConflict(const QUuid& id, ConflictDecision decision);

signals:
    // Raised for each existing destination file when the local policy is Ask.
    // The GUI shows the rough-check result from both sides and calls
    // resolveConflict(); incoming data is buffered until that happens.
    void conflictPrompt(const QUuid& id, const QString& relativePath,
                        const QString& incomingFingerprint, quint64 incomingSize,
                        const QString& localFingerprint, quint64 localSize);
    void remoteListed(const QString& peerId, const QString& path, bool ok,
                      const QString& error, const QList<FileEntry>& entries,
                      const QString& resolvedPath);
    void pathOperationDone(const QString& peerId, PeerMessageType type, bool ok,
                           const QString& error, const QString& path);
    void fileInfoReceived(const QString& peerId, bool ok, const QString& error,
                          const FileEntry& entry);
    void transferCreated(const QUuid& id, const TransferOffer& offer, bool outgoing);
    void transferAccepted(const QUuid& id, bool accepted, const QString& reason);
    void transferProgress(const QUuid& id, const QString& relativePath,
                          quint64 done, quint64 total, double bytesPerSecond);
    // Status of an individual file within the task (pending/transferring/done/
    // skipped/failed), with that file's own byte counter.
    void transferFileState(const QUuid& id, const QString& relativePath,
                           int status, quint64 fileDone, quint64 fileTotal);
    void transferFinished(const QUuid& id, bool ok, const QString& error);
    void log(const QString& message);

private:
    // Internal constructor used for the loopback half; it never creates
    // another peer, so only the top-level service owns one.
    FileService(RelayClient* client, bool isLoopbackPeer, QObject* parent);

    struct TransferState {
        QUuid id;
        QString peerId;
        QString targetDir;
        QList<TransferEntry> entries;
        int currentIndex = 0;
        quint64 fileOffset = 0;
        quint64 totalBytes = 0;
        quint64 transferredBytes = 0;
        bool weAreSender = false;
        bool outgoing = false;
        bool awaitingOfferResponse = false;
        bool awaitingAccept = false;
        bool cancelled = false;
        ConflictPolicy conflict = ConflictPolicy::Ask;
        QFile* file = nullptr;
        QFile* sourceFile = nullptr; // source side of a local copy
        QString currentRelativePath;
        // A conflict prompt pauses this transfer; later data chunks are held
        // until the user answers so no bytes are lost or written prematurely.
        bool awaitingConflict = false;
        // FileEnd can arrive while a conflict prompt is still open; remember it
        // and finish only after buffered chunks have been replayed.
        bool endReceived = false;
        bool endOk = true;
        QString endError;
        QList<core::TransferData> pendingData;
        QSet<QString> skippedFiles;
        // Paths the user explicitly approved in a single "overwrite" answer;
        // replayed chunks for these must not trigger a second prompt.
        QSet<QString> approvedOverwrites;
        QElapsedTimer timer;
    };

    void respondList(const QString& peerId, const core::ListDirRequest& request);
    void respondPath(const QString& peerId, PeerMessageType type, const QString& path);
    void respondRename(const QString& peerId, const core::RenameRequest& request);
    void respondInfo(const QString& peerId, const QString& path);

    void handleOffer(const QString& peerId, const core::TransferOffer& offer);
    void handleAccept(const QString& peerId, const core::TransferAccept& accept);
    void acceptTransferLocally(const QUuid& id);
    void scheduleAcceptFallback(const QUuid& id);
    void handleData(const QString& peerId, const core::TransferData& data);
    void processData(TransferState& state, const core::TransferData& data);
    void handleEnd(const QString& peerId, const core::TransferEnd& end);
    void handleCancel(const QString& peerId, const core::TransferCancel& cancel);

    void startSending(const QUuid& id);
    void sendNextChunk(const QUuid& id);
    // Returns false only for hard errors (illegal path or failed open). An
    // open conflict or a deliberate Skip is not an error: callers check
    // state.awaitingConflict / state.file afterwards.
    bool prepareOutputFile(TransferState& state, const QString& relativePath, quint64 offset);
    void createDirectories(const TransferState& state);
    void emitProgress(const TransferState& state);
    void emitFileState(const QUuid& id, const QString& relativePath,
                       TransferFileStatus status, quint64 fileDone, quint64 fileTotal);
    void announceFiles(const TransferState& state);
    void finishTransfer(const QUuid& id, bool ok, const QString& error);
    void closeFile(TransferState& state);
    bool isSelfTransfer(const QString& peerId) const;

    RelayClient* m_client;
    // Receiving half of a self-transfer. It shares the client/sockets but owns
    // its own transfer states, so one transfer id can have both a sender and a
    // receiver in this process.
    FileService* m_loopbackPeer = nullptr;
    QHash<QUuid, TransferState> m_transfers;
    ConflictPolicy m_conflictPolicy = ConflictPolicy::Ask;
};

} // namespace relayer::client
