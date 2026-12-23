#pragma once

#include "relay_client.h"

#include <QElapsedTimer>
#include <QFile>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QStringList>
#include <QUuid>

#include <functional>

namespace relayer::client {

// User answer to one same-name conflict. All/skip-all apply to the rest of
// the transfer; Cancel aborts the batch (closing the prompt means cancel).
enum class ConflictDecision : quint8 { Overwrite, OverwriteAll, Skip, SkipAll, Cancel };

// One same-name row shown in the batch conflict dialog. All conflicts of a
// transfer are delivered together so the initiator can decide them in a
// single dialog (one row per file) instead of a modal prompt per file.
struct ConflictItem {
    QString relativePath;
    QString incomingFingerprint;
    quint64 incomingSize = 0;
    QString localFingerprint;
    quint64 localSize = 0;
    // The mode the initiator chose for this file, shown in the dialog so the
    // user knows whether this was an exact hash or a sampled comparison.
    core::FingerprintMode fingerprintMode = core::FingerprintMode::Samples;

    // Rough check: a fingerprint computed in fingerprintMode, which already
    // folds in the real file size. Compare fingerprints only -- incomingSize
    // comes from a selection snapshot and localSize from a live stat, so
    // requiring them to match mislabels identical files as different when the
    // source changed after it was listed. A match is never permission to
    // overwrite silently; a mismatch may be a false alarm.
    bool sameRough() const
    {
        return core::fingerprintsMatch(incomingFingerprint, localFingerprint);
    }
};

using core::Channel;
using core::ConflictPolicy;
using core::Envelope;
using core::FileEntry;
using core::PeerMessageType;
using core::TransferEntry;
using core::TransferFileStatus;
using core::TransferOffer;
using core::TransferProbeRequest;
using core::TransferProbeResponse;
using core::TransferResolution;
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
    // peer transfer. Same-name prompts are always raised by the initiating
    // half; the passive half only writes logs.

    void listRemote(const QString& peerId, const QString& path, const QString& filter = {});
    // Ask the peer for its own home + drive roots so a remote path dropdown
    // shows the peer's paths, never the local machine's.
    void requestRemoteRoots(const QString& peerId);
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
    void respondToOffer(const QUuid& id, bool accepted, ConflictPolicy policy,
                        const QList<core::TransferResolution>& resolutions = {});
    void cancelTransfer(const QUuid& id, const QString& reason = {});
    // Abandon a batch during the (possibly long) precheck phase. Unlike
    // cancelTransfer this also emits abandonProgress/abandonFinished so the GUI
    // wait dialog can close, and instructs the peer to stop checking and to
    // ignore every later message for this transfer id. Safe to call repeatedly.
    void abandonTransfer(const QUuid& id, const QString& reason = {});

    // Precheck runs before any data is sent. It always belongs to the
    // initiator: local paths for pull, remote probe results for push. Ask
    // fires conflictPrompt on the initiator; other policies resolve silently.
    // continueCheckUi: the source-fingerprint phase already opened the wait
    // dialog, so this phase should not re-open it (only close it at the end).
    void beginPrecheck(const QUuid& id, bool continueCheckUi = false);

    // Same-name policy comes from the local settings dialog, not from the
    // sender's offer. The CLI sets Overwrite to stay unattended.
    void setConflictPolicy(ConflictPolicy policy);
    ConflictPolicy conflictPolicy() const { return m_conflictPolicy; }

    // Rough-check full-hash threshold (bytes, inclusive). The initiator uses
    // it to pick FingerprintMode per file and sends the chosen mode on the wire;
    // the passive peer never needs this value. 0 disables full hashing.
    void setFingerprintThreshold(quint64 bytes);
    quint64 fingerprintThreshold() const { return m_fingerprintThreshold; }

    // True while a transfer is waiting for the user to decide a same-name
    // conflict. Useful for tests and for suppressing premature "done" states.
    bool isAwaitingConflict(const QUuid& id) const;

    static QList<FileEntry> listLocal(const QString& path, const QString& filter,
                                      QString* error = nullptr);
    static FileEntry localEntry(const QString& path, bool* ok = nullptr);
    static QList<TransferEntry> expandLocalPaths(const QStringList& paths);

public slots:
    void onEnvelopeReceived(const Envelope& envelope, Channel channel);
    void resolveConflict(const QUuid& id, ConflictDecision decision);
    // One decision per conflictPromptBatch row, in the same order. No data is
    // sent until every conflict has a decision.
    void resolveConflictBatch(const QUuid& id, const QList<ConflictDecision>& decisions);

signals:
    // Raised on the initiating side only. The GUI shows the rough-check
    // result and calls resolveConflict(); no data is sent before that.
    void conflictPrompt(const QUuid& id, const QString& relativePath,
                        const QString& incomingFingerprint, quint64 incomingSize,
                        const QString& localFingerprint, quint64 localSize);
    // All conflicts of one transfer, delivered together. The GUI shows them
    // in one dialog with one row per file and answers with resolveConflictBatch.
    // Emitted only when a batch listener is connected, so the legacy single
    // prompt (used by older callers/tests) keeps working.
    void conflictPromptBatch(const QUuid& id, const QList<ConflictItem>& conflicts);
    void remoteListed(const QString& peerId, const QString& path, bool ok,
                      const QString& error, const QList<FileEntry>& entries,
                      const QString& resolvedPath);
    void pathOperationDone(const QString& peerId, PeerMessageType type, bool ok,
                           const QString& error, const QString& path);
    void fileInfoReceived(const QString& peerId, bool ok, const QString& error,
                          const FileEntry& entry);
    void remoteRootsReceived(const QString& peerId, const QStringList& roots);
    void transferCreated(const QUuid& id, const TransferOffer& offer, bool outgoing);
    void transferAccepted(const QUuid& id, bool accepted, const QString& reason);
    void transferProgress(const QUuid& id, const QString& relativePath,
                          quint64 done, quint64 total, double bytesPerSecond);
    // Status of an individual file within the task (pending/transferring/done/
    // skipped/failed), with that file's own byte counter.
    void transferFileState(const QUuid& id, const QString& relativePath,
                           int status, quint64 fileDone, quint64 fileTotal);
    void transferFinished(const QUuid& id, bool ok, const QString& error);
    // Emitted once when a long precheck starts/finishes on the initiator so the
    // GUI can show a cancellable "processing" dialog instead of freezing.
    void checkStarted(const QUuid& id, const QString& description);
    void checkProgress(const QUuid& id, int done, int total);
    void checkFinished(const QUuid& id);
    // A transfer was refused before it started (e.g. self-transfer whose
    // source and destination resolve to the same path). No transfer id is
    // created; the GUI shows this reason in a modal warning.
    void transferRejected(const QString& reason);
    void log(const QString& message);

private:
    // Internal constructor used for the loopback half; it never creates
    // another peer, so only the top-level service owns one.
    FileService(RelayClient* client, bool isLoopbackPeer, QObject* parent);

    // One unresolved same-name file from the precheck queue. The fingerprint
    // pair is captured up front so the dialog can show the rough-check result.
    struct PendingConflict {
        int entryIndex = 0;
        QString incomingFingerprint;
        quint64 incomingSize = 0;
        QString localFingerprint;
        quint64 localSize = 0;
        core::FingerprintMode fingerprintMode = core::FingerprintMode::Samples;
    };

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
        TransferRole role = TransferRole::Push;
        bool awaitingOfferResponse = false;
        bool awaitingAccept = false;
        bool awaitingProbeResponse = false;
        bool cancelled = false;
        ConflictPolicy conflict = ConflictPolicy::Ask;
        QFile* file = nullptr;
        QFile* sourceFile = nullptr; // source side of a local copy
        QString currentRelativePath;
        QString currentOutputPath; // receiver's resolved output path (after rename)

        // Precheck (before any FileData): the initiator resolves every
        // existing target, then puts one decision per entry into FileOffer.
        bool prechecking = false;
        // Push initiator: the passive peer only reports target metadata.
        bool probeBased = false;
        QList<core::TransferProbeEntry> probeEntries;
        QList<PendingConflict> precheckQueue;
        int precheckCursor = 0;
        QList<TransferResolution> resolutions; // aligned with entries
        QHash<QString, QString> renames;        // relativePath -> final name
        QSet<QString> skippedFiles;

        // Sliding window (sender side): chunks sent but not yet cumulatively
        // acknowledged. `nextSequence` is the sequence for the next chunk;
        // `ackedSequence` is the highest contiguous sequence the receiver has
        // confirmed. In flight = nextSequence - ackedSequence, bounded by
        // `windowChunks` (AIMD-adaptive) so the relay never buffers a whole
        // file, while slow links keep a small window and fast links grow.
        quint64 nextSequence = 0;
        quint64 ackedSequence = 0;
        int windowChunks = core::kMinTransferWindowChunks;
        QElapsedTimer lastAckTimer; // gap between acks -> RTT for AIMD; also ack watchdog

        // UI throttling: a 1 MiB chunk can arrive every few milliseconds on a
        // loopback transfer. Emitting a signal per chunk makes the dialog's
        // speed labels flicker and wastes event-loop cycles; intermediate
        // Transferring reports are coalesced into one per refresh interval.
        QElapsedTimer lastProgressEmit;
        bool progressEmitStarted = false;

        QElapsedTimer timer;
    };

    void respondList(const QString& peerId, const core::ListDirRequest& request);
    void respondPath(const QString& peerId, PeerMessageType type, const QString& path);
    void respondRename(const QString& peerId, const core::RenameRequest& request);
    void respondInfo(const QString& peerId, const QString& path);
    void respondRoots(const QString& peerId);

    void beginRemoteProbe(const QUuid& id);
    void handleProbeRequest(const QString& peerId, const core::TransferProbeRequest& request);
    void respondProbe(const QString& peerId, const TransferProbeRequest& request);
    void handleProbeResponse(const QString& peerId, const TransferProbeResponse& response);
    void handleOffer(const QString& peerId, const core::TransferOffer& offer);
    void handleAccept(const QString& peerId, const core::TransferAccept& accept);
    void emitNextPrecheckPrompt(const QUuid& id);
    void finishPrecheck(const QUuid& id);
    void applyResolutions(TransferState& state,
                          const QList<core::TransferResolution>& resolutions);
    QList<core::TransferResolution> completeResolutions(
            const QList<TransferEntry>& entries,
            const QList<core::TransferResolution>& supplied) const;
    void sendOffer(const QUuid& id);
    void handleData(const QString& peerId, const core::TransferData& data);
    void processData(TransferState& state, const core::TransferData& data);
    void handleAck(const QString& peerId, const core::TransferAck& ack);
    void pumpSending(const QUuid& id);
    void checkAckTimeouts();
    void handleEnd(const QString& peerId, const core::TransferEnd& end);
    void handleCancel(const QString& peerId, const core::TransferCancel& cancel);
    void handleAbandon(const QString& peerId, const core::TransferCancel& cancel);

    // Frame-sliced, cancellable work for the rough-check phase. Each frame
    // processes a few entries then yields to the event loop via a queued call,
    // so the GUI wait dialog stays responsive. Every frame first checks whether
    // the transfer was abandoned; when it was, `done` runs with completed=false
    // and no further peer message is emitted.
    struct CheckFrameJob {
        QUuid id;
        int count = 0;
        int cursor = 0;
        bool silent = false;                // suppress GUI progress (passive/continued phase)
        std::function<bool(int)> step;      // false => job invalidated (abandoned/gone)
        std::function<void(bool)> done;     // completed = false when abandoned/failed
    };
    void startCheck(const QUuid& id, int count, const QString& description,
                    std::function<bool(int)> step, std::function<void(bool)> done,
                    bool silent = false);
    void pumpCheck(const QUuid& id);

    void startSending(const QUuid& id);
    // Sends at most one chunk. Returns true when the pump should keep going
    // (a chunk was sent, or the current file ended and the next should open);
    // false when the transfer ended or failed.
    bool sendNextChunk(const QUuid& id);
    // Precheck decisions are already fixed before data arrives. Returns false
    // only for hard errors (illegal path or failed open); a deliberate Skip is
    // signalled by leaving state.file null.
    bool prepareOutputFile(TransferState& state, const QString& relativePath, quint64 offset);
    void createDirectories(const TransferState& state);
    void emitProgress(TransferState& state);
    void emitFileState(const QUuid& id, const QString& relativePath,
                       TransferFileStatus status, quint64 fileDone, quint64 fileTotal);
    void announceFiles(const TransferState& state);
    void finishTransfer(const QUuid& id, bool ok, const QString& error);
    void closeFile(TransferState& state);
    bool isSelfTransfer(const QString& peerId) const;
    // For a self-transfer, refuses a batch whose destination would be the
    // source itself (or nested inside a source directory). Returns an empty
    // string when the batch is safe. A plain source/destination string match
    // is not enough: canonicalise so symlinks, "./" and Windows case do not
    // slip through, and check directory nesting as well.
    QString selfTransferConflict(const QString& targetDir,
                                 const QList<TransferEntry>& entries) const;

    RelayClient* m_client;
    // Receiving half of a self-transfer. It shares the client/sockets but owns
    // its own transfer states, so one transfer id can have both a sender and a
    // receiver in this process.
    FileService* m_loopbackPeer = nullptr;
    QHash<QUuid, TransferState> m_transfers;
    // ids whose batch was abandoned: every later message for them is ignored,
    // including in-flight probe responses and offers.
    QSet<QUuid> m_abandonedTransfers;
    QHash<QUuid, CheckFrameJob> m_checkJobs;
    ConflictPolicy m_conflictPolicy = ConflictPolicy::Ask;
    quint64 m_fingerprintThreshold = core::kDefaultFingerprintThreshold;
    QTimer m_ackWatchdog;
    // At most one queued pump per transfer. Ack arrivals and window fills both
    // call pumpSending; without de-duplication several callbacks race on the
    // same QFile/nextSequence and can skip chunks or read EOF too early.
    QSet<QUuid> m_sendScheduled;
};

} // namespace relayer::client

Q_DECLARE_METATYPE(relayer::client::ConflictItem)
Q_DECLARE_METATYPE(QList<relayer::client::ConflictItem>)
