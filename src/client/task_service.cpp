#include "task_service.h"

#include "messages.h"
#include "quick_check.h"
#include "layer_archive.h"

#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QStringView>
#include <QtCore/QMetaObject>
#include <QtCore/QCryptographicHash>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QJsonValue>
#include <QtCore/QThreadPool>
#include <QtCore/QRunnable>

using namespace relayer::core;

namespace relayer::client {
namespace {

QString taskKindName(TaskKind kind)
{
    switch (kind) {
    case TaskKind::Sha256:
        return QStringLiteral("SHA256");
    case TaskKind::CompressDir:
        return QStringLiteral("添加到压缩layer");
    case TaskKind::ExtractLayer:
        return QStringLiteral("解压layer");
    case TaskKind::QuickCheck:
        return QStringLiteral("粗校验");
    }
    return QStringLiteral("未知任务");
}

// CompressDir/ExtractLayer carry their arguments as a small JSON object in
// TaskRequest::options so the wire format stays unchanged. No options means
// the legacy single-directory/single-archive behavior.
struct CompressParams {
    QStringList sources;
    QString name;
};

CompressParams parseCompressOptions(const QString& options)
{
    CompressParams params;
    const QJsonObject obj = QJsonDocument::fromJson(options.toUtf8()).object();
    const QJsonArray arr = obj.value(QLatin1String("sources")).toArray();
    for (const QJsonValue& v : arr) {
        if (v.isString())
            params.sources.append(v.toString());
    }
    params.name = obj.value(QLatin1String("name")).toString().trimmed();
    return params;
}

QString parseExtractName(const QString& options)
{
    const QJsonObject obj = QJsonDocument::fromJson(options.toUtf8()).object();
    return obj.value(QLatin1String("name")).toString().trimmed();
}

// Executes the request off the GUI thread. All signal arguments are primitive
// Qt types, so a queued connection needs no extra metatype registration.
class TaskRunner : public QObject, public QRunnable
{
    Q_OBJECT

public:
    TaskRunner(QString peerId, TaskRequest request)
        : m_peerId(std::move(peerId)), m_request(std::move(request))
    {
        setAutoDelete(true);
    }

    void run() override
    {
        QElapsedTimer timer;
        timer.start();

        TaskResponse response;
        response.id = m_request.id;

        switch (m_request.kind) {
        case TaskKind::Sha256: {
            QFile file(m_request.path);
            if (!file.open(QIODevice::ReadOnly)) {
                response.error = QStringLiteral("无法读取文件：%1").arg(m_request.path);
                break;
            }
            QCryptographicHash hash(QCryptographicHash::Sha256);
            while (!file.atEnd()) {
                const QByteArray chunk = file.read(1024 * 1024);
                if (chunk.isEmpty()) {
                    response.error = QStringLiteral("读取文件失败：%1").arg(m_request.path);
                    break;
                }
                hash.addData(chunk);
            }
            if (response.error.isEmpty())
                response.result = hash.result().toHex();
            break;
        }
        case TaskKind::CompressDir: {
            LayerResult packed;
            const CompressParams params = parseCompressOptions(m_request.options);
            if (params.sources.isEmpty()) {
                // Backward-compatible: no options means a single directory.
                packed = packLayer(m_request.path);
            } else {
                packed = packLayers(params.sources, m_request.path, params.name);
            }
            if (packed.ok) {
                response.result = packed.outputPath.toUtf8();
                response.ok = true;
            } else {
                response.error = packed.error;
            }
            break;
        }
        case TaskKind::ExtractLayer: {
            const LayerResult unpacked = unpackLayer(m_request.path,
                                                     parseExtractName(m_request.options));
            if (unpacked.ok) {
                response.result = unpacked.outputPath.toUtf8();
                response.ok = true;
            } else {
                response.error = unpacked.error;
            }
            break;
        }
        case TaskKind::QuickCheck: {
            bool valid = false;
            const int rawMode = m_request.options.toInt(&valid);
            const auto mode = static_cast<FingerprintMode>(rawMode);
            if (!valid || (mode != FingerprintMode::Samples
                           && mode != FingerprintMode::FullHash)) {
                response.error = QStringLiteral("检验方式无效：%1").arg(m_request.options);
                break;
            }
            quint64 size = 0;
            const QString fingerprint = quickFingerprint(m_request.path, &size, mode);
            if (fingerprint.isEmpty()) {
                response.error = QStringLiteral("无法读取文件：%1").arg(m_request.path);
                break;
            }
            response.result = QStringLiteral("%1:%2").arg(fingerprint).arg(size).toUtf8();
            break;
        }
        }

        response.ok = response.error.isEmpty();
        response.elapsedMs = static_cast<quint64>(timer.elapsed());
        emit completed(m_peerId, response.id, response.ok,
                       response.ok ? QString::fromUtf8(response.result) : response.error,
                       response.elapsedMs);
    }

signals:
    void completed(const QString& peerId, const QUuid& id, bool ok,
                   const QString& result, quint64 elapsedMs);

private:
    QString m_peerId;
    TaskRequest m_request;
};

} // namespace

TaskService::TaskService(RelayClient* client, QObject* parent)
    : QObject(parent), m_client(client)
{
}

TaskService::~TaskService() = default;

TaskService::Record& TaskService::createRecord(const QString& peerId, TaskKind kind,
                                               const QString& path)
{
    Record record;
    record.id = QUuid::createUuid();
    record.peerId = peerId;
    record.kind = kind;
    record.path = path;
    m_records.insert(record.id, record);
    emit taskCreated(record.id, peerId, kind, path);
    return m_records[record.id];
}

QUuid TaskService::submit(const QString& peerId, TaskKind kind, const QString& path,
                          const QString& options)
{
    if (path.isEmpty())
        return {};

    Record& record = createRecord(peerId, kind, path);
    TaskRequest request;
    request.id = record.id;
    request.kind = kind;
    request.path = path;
    request.options = options;

    if (peerId.isEmpty()) {
        executeLocally({}, request);
    } else if (!m_client->sendTo(peerId, PeerMessageType::TaskRequest,
                                 msg::encode(request), Channel::Control)) {
        record.finished = true;
        record.error = QStringLiteral("任务请求发送失败");
        emit taskUpdated(record.id, false, record.error, 0);
    }
    return record.id;
}

QUuid TaskService::requestSha256(const QString& path, const QString& peerId)
{
    return submit(peerId, TaskKind::Sha256, path, {});
}

QUuid TaskService::requestCompress(const QString& path, const QString& options,
                                   const QString& peerId)
{
    return submit(peerId, TaskKind::CompressDir, path, options);
}

QUuid TaskService::requestExtract(const QString& path, const QString& options,
                                  const QString& peerId)
{
    return submit(peerId, TaskKind::ExtractLayer, path, options);
}

QUuid TaskService::requestQuickCheck(const QString& path, FingerprintMode mode,
                                     const QString& peerId)
{
    return submit(peerId, TaskKind::QuickCheck, path,
                  QString::number(static_cast<int>(mode)));
}

bool TaskService::parseQuickCheckResult(const QString& result, QString* fingerprint,
                                        quint64* size)
{
    const qsizetype colon = result.lastIndexOf(QLatin1Char(':'));
    if (colon <= 0 || colon == result.size() - 1)
        return false;
    bool valid = false;
    const quint64 parsedSize = QStringView(result).mid(colon + 1).toULongLong(&valid);
    if (!valid)
        return false;
    const QString digest = result.left(colon);
    if (digest.size() != 64)
        return false;
    if (fingerprint)
        *fingerprint = digest;
    if (size)
        *size = parsedSize;
    return true;
}

void TaskService::onEnvelopeReceived(const Envelope& envelope, Channel channel)
{
    Q_UNUSED(channel)
    switch (envelope.type) {
    case PeerMessageType::TaskRequest: {
        TaskRequest request;
        if (!msg::decode(envelope.body, &request)) {
            emit log(QStringLiteral("收到格式错误的任务请求"));
            return;
        }
        handleRequest(envelope.fromId, request);
        break;
    }
    case PeerMessageType::TaskResponse: {
        TaskResponse response;
        if (!msg::decode(envelope.body, &response)) {
            emit log(QStringLiteral("收到格式错误的任务结果"));
            return;
        }
        handleResponse(response);
        break;
    }
    default:
        break;
    }
}

void TaskService::executeLocally(const QString& targetPeer, const TaskRequest& request)
{
    auto* runner = new TaskRunner(targetPeer, request);
    connect(runner, &TaskRunner::completed, this,
            [this](const QString& target, const QUuid& id, bool ok,
                   const QString& result, quint64 elapsedMs) {
                if (!target.isEmpty()) {
                    TaskResponse response;
                    response.id = id;
                    response.ok = ok;
                    if (ok)
                        response.result = result.toUtf8();
                    else
                        response.error = result;
                    response.elapsedMs = elapsedMs;
                    m_client->sendTo(target, PeerMessageType::TaskResponse,
                                     msg::encode(response), Channel::Control);
                    emit log(QStringLiteral("任务 %1 已回送结果给 %2（%3）")
                                 .arg(id.toString(QUuid::WithoutBraces), target,
                                      ok ? QStringLiteral("成功") : QStringLiteral("失败")));
                } else {
                    auto it = m_records.find(id);
                    if (it != m_records.end() && !it->finished) {
                        it->finished = true;
                        it->ok = ok;
                        it->result = ok ? result : QString();
                        it->error = ok ? QString() : result;
                        it->elapsedMs = elapsedMs;
                        emit taskUpdated(id, ok, result, elapsedMs);
                    }
                }
            },
            Qt::QueuedConnection);
    QThreadPool::globalInstance()->start(runner);
}

void TaskService::handleRequest(const QString& peerId, const TaskRequest& request)
{
    executeLocally(peerId, request);
    emit log(QStringLiteral("收到 %1 的任务请求：%2，%3")
                 .arg(peerId, taskKindName(request.kind), request.path));
}

void TaskService::handleResponse(const TaskResponse& response)
{
    auto it = m_records.find(response.id);
    if (it == m_records.end())
        return;
    Record& record = *it;
    if (record.finished)
        return;
    record.finished = true;
    record.ok = response.ok;
    record.result = response.ok ? QString::fromUtf8(response.result) : response.error;
    record.error = response.ok ? QString() : response.error;
    record.elapsedMs = response.elapsedMs;
    emit taskUpdated(record.id, response.ok, record.result, response.elapsedMs);
}

} // namespace relayer::client

#include "task_service.moc"
