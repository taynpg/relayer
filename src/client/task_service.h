#pragma once

#include "relay_client.h"
#include "quick_check.h"

#include <QHash>
#include <QObject>
#include <QString>
#include <QUuid>

namespace relayer::client {

using core::Channel;
using core::Envelope;
using core::TaskKind;

// Long-running peer operations (currently SHA-256, compression reserved).
// Requests execute on a worker thread so browsing and transfers stay responsive;
// results arrive later as a separate TaskResponse on the control channel.
class TaskService : public QObject
{
    Q_OBJECT

public:
    explicit TaskService(RelayClient* client, QObject* parent = nullptr);
    ~TaskService() override;

    // An empty peerId means the task runs on this machine; a non-empty id
    // sends the request to that peer. Both kinds are tracked in records().
    QUuid requestSha256(const QString& path, const QString& peerId = {});
    QUuid requestCompress(const QString& path, const QString& options = {},
                          const QString& peerId = {});
    // Rough-check fingerprint for the comparison dialog. The initiator picks
    // the mode from its own selected file size and sends the mode (not a
    // threshold) to the peer; both sides compute the same digest. The task
    // result is "<hex>:<size>" and can be decoded with parseQuickCheckResult().
    QUuid requestQuickCheck(const QString& path, core::FingerprintMode mode,
                            const QString& peerId = {});
    static bool parseQuickCheckResult(const QString& result, QString* fingerprint,
                                      quint64* size);

    struct Record {
        QUuid id;
        QString peerId;
        TaskKind kind = TaskKind::Sha256;
        QString path;
        bool finished = false;
        bool ok = false;
        QString result;
        QString error;
        quint64 elapsedMs = 0;
    };

    QHash<QUuid, Record> records() const { return m_records; }

public slots:
    void onEnvelopeReceived(const Envelope& envelope, Channel channel);

signals:
    void taskCreated(const QUuid& id, const QString& peerId, TaskKind kind,
                     const QString& path);
    void taskUpdated(const QUuid& id, bool ok, const QString& resultOrError,
                     quint64 elapsedMs);
    void log(const QString& message);

private:
    Record& createRecord(const QString& peerId, TaskKind kind, const QString& path);
    QUuid submit(const QString& peerId, TaskKind kind, const QString& path,
                 const QString& options);
    void executeLocally(const QString& targetPeer, const core::TaskRequest& request);
    void handleRequest(const QString& peerId, const core::TaskRequest& request);
    void handleResponse(const core::TaskResponse& response);

    RelayClient* m_client;
    QHash<QUuid, Record> m_records;
};

} // namespace relayer::client
