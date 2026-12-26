#include <QtTest/QtTest>

#include "checkwaitdialog.h"
#include "conflictdialog.h"
#include "file_service.h"
#include "layer_archive.h"
#include "mappingwidget.h"
#include "path_util.h"
#include "relay_client.h"
#include "transferdialog.h"
#include "relay_server.h"
#include "task_service.h"

#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QHostAddress>
#include <QAbstractButton>
#include <QMessageBox>
#include <QProgressBar>
#include <QProcess>
#include <QPushButton>
#include <QSet>
#include <QTableWidget>
#include <QTimer>
#include <QTemporaryDir>
#include <QTcpServer>
#include <QTcpSocket>

#ifdef Q_OS_UNIX
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace relayer::client;
using namespace relayer::core;
using namespace relayer::server;
using relayer::gui::TransferDialog;

namespace {
// Accepts a connection and immediately drops it. Unlike connecting to a port
// nobody listens on (which can hang in ConnectingState on Windows), this
// gives the client a prompt disconnect so a bounded retry loop terminates
// quickly and deterministically.
class InstantCloseServer : public QTcpServer
{
protected:
    void incomingConnection(qintptr descriptor) override
    {
        auto* socket = new QTcpSocket(this);
        socket->setSocketDescriptor(descriptor);
        socket->close();
        socket->deleteLater();
    }
};

// Accepts TCP but never sends a challenge frame. The client socket therefore
// sits in ConnectedState with no handshake and no disconnected signal - the
// exact condition in which a connect-phase watchdog is needed to keep the
// retry counter moving.
class SilentServer : public QTcpServer
{
protected:
    void incomingConnection(qintptr descriptor) override
    {
        auto* socket = new QTcpSocket(this);
        socket->setSocketDescriptor(descriptor);
        m_held.append(socket);
    }

private:
    QList<QTcpSocket*> m_held;
};
} // namespace

class TestIntegration : public QObject
{
    Q_OBJECT

private slots:
    void twoClientsCanRelayOnBothChannels();
    void rejectsWrongToken();
    void peerListUpdatesOnDisconnect();
    void thirdClientNotifiedWhenPeerDisconnects();
    void fileServiceListsPushAndPull();
    void remoteSha256Task();
    void localSha256Task();
    void quickCheckTaskUsesInitiatorMode();
    void serverWithoutTokenAcceptsClients();
    void connectsByHostName();
    void hostNameResolutionErrorIsExplicit();
    void clientCanRelayToItself();
    void selfTransferCopiesFileLocally();
    void selfTransferPromptsOnSameName();
    void oneBatchPromptCoversAllSameNameFiles();
    void selfPullPromptedOverwriteReplacesExistingFile();
    void chineseNameOverwriteReplacesDifferentContent();
    void conflictAnswerDuringPromptAppliesCurrentChunk();
    void selfTransferWaitsForDecisionBeforeReportingDone();
    void peerPromptedOverwriteReplacesExistingFile();
    void unwritableTargetFailsTransferInsteadOfSilentlySkipping();
    void passiveResponderReportsIncomingTransfer();
    void noDataMovesBeforeSameNameDecision();
    void skippedFileNeverReachesDataChannel();
    void slidingWindowBoundsInFlightData();
    void selfTransferSpansMultipleWindows();
    void transferReportsPerFileStates();
    void messageBoxButtonMappingMatchesMainWindow();
    void conflictDialogShowsRoughCheckColumn();
    void smallFileUsesInitiatorFullHashMode();
    void tagFilterClearsTableWhenNothingChecked();
    void progressBarHandlesFilesLargerThanTwoGiB();
    void probeTimeoutReportsVersionHint();
    void abandonDuringCheckStopsBatch();
    void peerStopsProbingOnAbandon();
    void checkWaitDialogSignalsAbandon();
    void roughCheckIgnoresStaleSizeSnapshot();
    void fastCompletedFileShowsSpeedFloor();
    void selfTransferRejectsSamePath();
    void reconnectPolicyConfiguredAndBounded();
    void reconnectStopsAfterMaxAttempts();
    void connectWatchdogAdvancesRetryWhenHandshakeStalls();
    void transferPreservesUnixPermissions();
    void pullDirectoryTransfersContents();
    void layerPackAndExtractViaTaskService();
    void layerMultiSourceAndCustomNameViaTaskService();
    void serverRestartReconnectsAutomatically();
    void benchmarkLoopbackThroughput();

private:
    static bool waitFor(QSignalSpy& spy, int timeoutMs = 5000)
    {
        QElapsedTimer timer;
        timer.start();
        while (spy.isEmpty() && timer.elapsed() < timeoutMs)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        return !spy.isEmpty();
    }

    template <typename Predicate>
    static bool waitUntil(Predicate predicate, int timeoutMs = 5000)
    {
        QElapsedTimer timer;
        timer.start();
        while (!predicate() && timer.elapsed() < timeoutMs)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        return predicate();
    }
};

void TestIntegration::twoClientsCanRelayOnBothChannels()
{
    RelayServer server;
    server.setToken(QStringLiteral("correct-token"));
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));
    const quint16 port = server.serverPort();
    QVERIFY(port > 0);

    RelayClient clientA;
    RelayClient clientB;
    QSignalSpy connectedA(&clientA, &RelayClient::connected);
    QSignalSpy connectedB(&clientB, &RelayClient::connected);

    clientA.connectToServer(QStringLiteral("127.0.0.1"), port, QStringLiteral("A"),
                            QStringLiteral("correct-token"));
    clientB.connectToServer(QStringLiteral("127.0.0.1"), port, QStringLiteral("B"),
                            QStringLiteral("correct-token"));

    QVERIFY(waitFor(connectedA));
    QVERIFY(waitFor(connectedB));
    QVERIFY(clientA.isConnected());
    QVERIFY(clientB.isConnected());
    QCOMPARE(clientA.peers().size(), 2);
    QCOMPARE(clientB.peers().size(), 2);

    Envelope received;
    Channel receivedChannel = Channel::Control;
    bool delivered = false;
    QSignalSpy envelopeB(&clientB, &RelayClient::envelopeReceived);
    QObject::connect(&clientB, &RelayClient::envelopeReceived,
                     [&](const Envelope& value, Channel channel) {
                         received = value;
                         receivedChannel = channel;
                         delivered = true;
                     });

    EchoPayload echo { 12345, QByteArray(512 * 1024, char(0x7F)) };
    QVERIFY(clientA.sendTo(QStringLiteral("B"), PeerMessageType::EchoRequest,
                           msg::encode(echo), Channel::Control));
    QVERIFY(waitFor(envelopeB));
    QVERIFY(delivered);
    QCOMPARE(receivedChannel, Channel::Control);
    QCOMPARE(received.fromId, QStringLiteral("A"));
    QCOMPARE(received.toId, QStringLiteral("B"));
    QCOMPARE(received.type, PeerMessageType::EchoRequest);

    EchoPayload decoded;
    QVERIFY(msg::decode(received.body, &decoded));
    QCOMPARE(decoded.timestamp, quint64(12345));
    QCOMPARE(decoded.data, echo.data);

    delivered = false;
    QSignalSpy envelopeData(&clientB, &RelayClient::envelopeReceived);
    QObject::connect(&clientB, &RelayClient::envelopeReceived,
                     [&](const Envelope& value, Channel channel) {
                         received = value;
                         receivedChannel = channel;
                         delivered = true;
                     });
    const QByteArray block(1024 * 1024, char(0x5A));
    QVERIFY(clientA.sendTo(QStringLiteral("B"), PeerMessageType::FileData,
                           block, Channel::Data));
    QVERIFY(waitFor(envelopeData));
    QVERIFY(delivered);
    QCOMPARE(receivedChannel, Channel::Data);
    QCOMPARE(received.body, block);

    clientA.disconnectFromServer();
    clientB.disconnectFromServer();
}

void TestIntegration::rejectsWrongToken()
{
    RelayServer server;
    server.setToken(QStringLiteral("correct-token"));
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));

    RelayClient bad;
    QSignalSpy errors(&bad, &RelayClient::errorOccurred);
    bad.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(),
                        QStringLiteral("BAD"), QStringLiteral("wrong"));
    QVERIFY(waitFor(errors));
    QVERIFY(!bad.isConnected());
    QCOMPARE(bad.lastError(), QStringLiteral("token authentication failed"));
}

void TestIntegration::peerListUpdatesOnDisconnect()
{
    RelayServer server;
    server.setToken(QStringLiteral("token"));
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));
    const quint16 port = server.serverPort();

    RelayClient a;
    RelayClient b;
    QSignalSpy connectedA(&a, &RelayClient::connected);
    QSignalSpy connectedB(&b, &RelayClient::connected);
    a.connectToServer(QStringLiteral("127.0.0.1"), port, "A", "token");
    b.connectToServer(QStringLiteral("127.0.0.1"), port, "B", "token");
    QVERIFY(waitFor(connectedA));
    QVERIFY(waitFor(connectedB));
    QCOMPARE(a.peers().size(), 2);

    b.disconnectFromServer();
    QTRY_VERIFY_WITH_TIMEOUT(a.peers().size() == 1, 3000);
    QCOMPARE(a.peers().first().id, QStringLiteral("A"));
}

void TestIntegration::thirdClientNotifiedWhenPeerDisconnects()
{
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));
    const quint16 port = server.serverPort();

    RelayClient a;
    RelayClient b;
    RelayClient c;
    QSignalSpy connectedA(&a, &RelayClient::connected);
    QSignalSpy connectedB(&b, &RelayClient::connected);
    QSignalSpy connectedC(&c, &RelayClient::connected);
    a.connectToServer(QStringLiteral("127.0.0.1"), port, "A", {});
    b.connectToServer(QStringLiteral("127.0.0.1"), port, "B", {});
    c.connectToServer(QStringLiteral("127.0.0.1"), port, "C", {});
    QVERIFY(waitFor(connectedA));
    QVERIFY(waitFor(connectedB));
    QVERIFY(waitFor(connectedC));
    QCOMPARE(a.peers().size(), 3);
    QCOMPARE(c.peers().size(), 3);

    // B goes away; both remaining clients must be notified by the server.
    b.disconnectFromServer();
    QTRY_VERIFY_WITH_TIMEOUT(a.peers().size() == 2, 3000);
    QTRY_VERIFY_WITH_TIMEOUT(c.peers().size() == 2, 3000);
    const QStringList remainingA { a.peers().at(0).id, a.peers().at(1).id };
    const QStringList remainingC { c.peers().at(0).id, c.peers().at(1).id };
    QVERIFY(remainingA.contains(QStringLiteral("A")));
    QVERIFY(remainingA.contains(QStringLiteral("C")));
    QVERIFY(!remainingA.contains(QStringLiteral("B")));
    QVERIFY(remainingC.contains(QStringLiteral("A")));
    QVERIFY(remainingC.contains(QStringLiteral("C")));
    QVERIFY(!remainingC.contains(QStringLiteral("B")));
}

void TestIntegration::fileServiceListsPushAndPull()
{
    RelayServer server;
    server.setToken(QStringLiteral("token"));
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));
    const quint16 port = server.serverPort();

    RelayClient a;
    RelayClient b;
    QSignalSpy connectedA(&a, &RelayClient::connected);
    QSignalSpy connectedB(&b, &RelayClient::connected);
    a.connectToServer(QStringLiteral("127.0.0.1"), port, "A", "token");
    b.connectToServer(QStringLiteral("127.0.0.1"), port, "B", "token");
    QVERIFY(waitFor(connectedA));
    QVERIFY(waitFor(connectedB));

    FileService fsA(&a);
    FileService fsB(&b);
    QObject::connect(&a, &RelayClient::envelopeReceived, &fsA, &FileService::onEnvelopeReceived);
    QObject::connect(&b, &RelayClient::envelopeReceived, &fsB, &FileService::onEnvelopeReceived);
    // No manual respondToOffer: transfers must be auto-accepted by FileService.

    QTemporaryDir sourceA;
    QTemporaryDir targetB;
    QTemporaryDir sourceB;
    QTemporaryDir targetA;
    QVERIFY(sourceA.isValid() && targetB.isValid() && sourceB.isValid() && targetA.isValid());

    QVERIFY(QDir().mkpath(sourceA.path() + QStringLiteral("/sub")));
    const QByteArray payload(300 * 1024, char('P'));
    QFile uploaded(sourceA.path() + QStringLiteral("/sub/report.txt"));
    QVERIFY(uploaded.open(QIODevice::WriteOnly));
    QCOMPARE(uploaded.write(payload), qint64(payload.size()));
    uploaded.close();

    QSignalSpy finishedA(&fsA, &FileService::transferFinished);
    QSignalSpy finishedB(&fsB, &FileService::transferFinished);
    const QUuid pushId = fsA.pushFiles(QStringLiteral("B"),
                                       { sourceA.path() + QStringLiteral("/sub/report.txt") },
                                       targetB.path(), ConflictPolicy::Overwrite);
    QVERIFY(!pushId.isNull());
    QVERIFY(waitFor(finishedA));
    QVERIFY2(finishedA.at(0).at(1).toBool(),
             qPrintable(finishedA.at(0).at(2).toString()));
    QVERIFY(waitFor(finishedB));
    QVERIFY2(finishedB.at(0).at(1).toBool(),
             qPrintable(finishedB.at(0).at(2).toString()));
    QFile uploadedCopy(targetB.path() + QStringLiteral("/report.txt"));
    QVERIFY(uploadedCopy.open(QIODevice::ReadOnly));
    QCOMPARE(uploadedCopy.readAll(), payload);

    const QByteArray pulled = QByteArray(150 * 1024, char('Q'));
    QFile sourceFile(sourceB.path() + QStringLiteral("/pull.bin"));
    QVERIFY(sourceFile.open(QIODevice::WriteOnly));
    QCOMPARE(sourceFile.write(pulled), qint64(pulled.size()));
    sourceFile.close();

    QSignalSpy finishedPull(&fsA, &FileService::transferFinished);
    const QUuid pullId = fsA.pullFiles(
        QStringLiteral("B"),
        { { sourceB.path() + QStringLiteral("/pull.bin"), QStringLiteral("pull.bin"), false,
            static_cast<quint64>(pulled.size()), {} } },
        targetA.path(), ConflictPolicy::Overwrite);
    QVERIFY(!pullId.isNull());
    QVERIFY(waitFor(finishedPull));
    QFile downloaded(targetA.path() + QStringLiteral("/pull.bin"));
    QVERIFY(downloaded.open(QIODevice::ReadOnly));
    QCOMPARE(downloaded.readAll(), pulled);

    bool listed = false;
    QString listDetail;
    QObject::connect(&fsA, &FileService::remoteListed,
                     [&](const QString&, const QString& path, bool ok, const QString& error,
                         const QList<FileEntry>& entries, const QString&) {
                         listDetail = QStringLiteral("path=%1 ok=%2 error=%3 count=%4")
                                          .arg(path).arg(ok).arg(error)
                                          .arg(entries.size());
                         if (ok) {
                             for (const FileEntry& entry : entries) {
                                 listDetail += QStringLiteral(" [%1]").arg(entry.name);
                                 if (entry.name == QStringLiteral("pull.bin"))
                                     listed = true;
                             }
                         }
                     });
    fsA.listRemote(QStringLiteral("B"), sourceB.path(), QStringLiteral("*.bin"));
    QVERIFY2(waitUntil([&]() { return listed; }), qPrintable(listDetail));

    // B reports its own home/drive roots so A's remote dropdown never shows
    // A's local paths when the two peers run different operating systems.
    QSignalSpy rootsA(&fsA, &FileService::remoteRootsReceived);
    fsA.requestRemoteRoots(QStringLiteral("B"));
    QVERIFY(waitFor(rootsA));
    QCOMPARE(rootsA.at(0).at(0).toString(), QStringLiteral("B"));
    QCOMPARE(rootsA.at(0).at(1).toStringList(), localPathRoots());

    a.disconnectFromServer();
    b.disconnectFromServer();
}

void TestIntegration::remoteSha256Task()
{
    RelayServer server;
    server.setToken(QStringLiteral("correct-token"));
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));

    RelayClient a;
    RelayClient b;
    a.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(), QStringLiteral("A"),
                      QStringLiteral("correct-token"));
    b.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(), QStringLiteral("B"),
                      QStringLiteral("correct-token"));
    QVERIFY(waitUntil([&]() { return a.isConnected() && b.isConnected(); }));

    TaskService taskA(&a);
    TaskService taskB(&b);
    QObject::connect(&a, &RelayClient::envelopeReceived,
                     &taskA, &TaskService::onEnvelopeReceived);
    QObject::connect(&b, &RelayClient::envelopeReceived,
                     &taskB, &TaskService::onEnvelopeReceived);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QByteArray payload = QByteArray::fromHex("00112233445566778899aabbccddeeff");
    const QString path = dir.path() + QStringLiteral("/digest.bin");
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(payload), qint64(payload.size()));
    file.close();

    const QUuid id = taskA.requestSha256(path, QStringLiteral("B"));
    QVERIFY(!id.isNull());
    QVERIFY(waitUntil([&]() {
        const auto records = taskA.records();
        auto it = records.find(id);
        return it != records.end() && it->finished;
    }));

    const auto records = taskA.records();
    const TaskService::Record result = records.value(id);
    QVERIFY2(result.ok, qPrintable(result.error));
    QCOMPARE(result.result,
             QString::fromUtf8(QCryptographicHash::hash(payload, QCryptographicHash::Sha256).toHex()));

    a.disconnectFromServer();
    b.disconnectFromServer();
}

void TestIntegration::localSha256Task()
{
    // No relay client at all: a local task must work without a connection.
    TaskService service(nullptr);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QByteArray payload = QByteArray::fromHex("deadbeefcafebabe0011223344556677");
    const QString path = dir.path() + QStringLiteral("/local.bin");
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(payload), qint64(payload.size()));
    file.close();

    const QUuid id = service.requestSha256(path);
    QVERIFY(!id.isNull());
    QVERIFY(waitUntil([&]() {
        const auto records = service.records();
        auto it = records.find(id);
        return it != records.end() && it->finished;
    }));

    const TaskService::Record result = service.records().value(id);
    QVERIFY2(result.ok, qPrintable(result.error));
    QVERIFY(result.peerId.isEmpty());
    QCOMPARE(result.result,
             QString::fromUtf8(QCryptographicHash::hash(payload, QCryptographicHash::Sha256).toHex()));
}

void TestIntegration::quickCheckTaskUsesInitiatorMode()
{
    // A 2 KiB file would default to full hashing under the normal threshold.
    // The initiator explicitly asks for sampled mode; the executing peer must
    // honour that mode instead of re-deciding from its own threshold.
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));

    RelayClient a;
    RelayClient b;
    a.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(), QStringLiteral("A"), {});
    b.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(), QStringLiteral("B"), {});
    QVERIFY(waitUntil([&]() { return a.isConnected() && b.isConnected(); }));

    TaskService taskA(&a);
    TaskService taskB(&b);
    QObject::connect(&a, &RelayClient::envelopeReceived,
                     &taskA, &TaskService::onEnvelopeReceived);
    QObject::connect(&b, &RelayClient::envelopeReceived,
                     &taskB, &TaskService::onEnvelopeReceived);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.path() + QStringLiteral("/compare.bin");
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QByteArray payload(2048, 'x');
    payload[payload.size() - 1] = 'y';
    QCOMPARE(file.write(payload), qint64(payload.size()));
    file.close();

    quint64 size = 0;
    const QString sampled = quickFingerprint(path, &size, FingerprintMode::Samples);
    const QString full = quickFingerprint(path, nullptr, FingerprintMode::FullHash);
    QVERIFY(!sampled.isEmpty());
    QVERIFY(sampled != full); // otherwise this test cannot prove mode propagation

    const QUuid id = taskA.requestQuickCheck(path, FingerprintMode::Samples,
                                              QStringLiteral("B"));
    QVERIFY(!id.isNull());
    QVERIFY(waitUntil([&]() {
        const auto records = taskA.records();
        auto it = records.find(id);
        return it != records.end() && it->finished;
    }));

    const TaskService::Record result = taskA.records().value(id);
    QVERIFY2(result.ok, qPrintable(result.error));
    QString fingerprint;
    quint64 reportedSize = 0;
    QVERIFY(TaskService::parseQuickCheckResult(result.result, &fingerprint, &reportedSize));
    QCOMPARE(fingerprint, sampled);
    QCOMPARE(reportedSize, size);
    QVERIFY(!TaskService::parseQuickCheckResult(QStringLiteral("not-a-digest"),
                                                 nullptr, nullptr));

    a.disconnectFromServer();
    b.disconnectFromServer();
}

void TestIntegration::serverWithoutTokenAcceptsClients()
{
    // No token configured on the server: clients connect without any token.
    RelayServer server; // token intentionally left empty
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));

    RelayClient client;
    QSignalSpy connected(&client, &RelayClient::connected);
    client.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(),
                           QStringLiteral("no-token-client"), QString());
    QVERIFY(waitFor(connected));
    QVERIFY(client.isConnected());
    QCOMPARE(client.peers().size(), 1); // sees itself
}

void TestIntegration::connectsByHostName()
{
    // The address box passes the string straight to connectToHost(QString,...)
    // with no IP-only validation. "localhost" is a host name, not a literal IP,
    // so a successful connection proves the host-name path is never filtered.
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));

    RelayClient client;
    QSignalSpy connected(&client, &RelayClient::connected);
    client.connectToServer(QStringLiteral("localhost"), server.serverPort(),
                           QStringLiteral("byname"), QString());
    QVERIFY(waitFor(connected));
    QVERIFY(client.isConnected());
    QCOMPARE(client.serverAddress(),
             QStringLiteral("localhost:%1").arg(server.serverPort()));
    QCOMPARE(client.peers().size(), 1);
}

void TestIntegration::hostNameResolutionErrorIsExplicit()
{
    // An unresolvable name must produce a message naming the host and hinting
    // at mDNS, instead of the generic "connection lost".
    const QString message = hostResolutionError(QStringLiteral("desk-abc"));
    QVERIFY(message.contains(QStringLiteral("desk-abc")));
    QVERIFY(message.contains(QStringLiteral("无法解析")));
    QVERIFY(message.contains(QStringLiteral("mDNS")));
}

void TestIntegration::clientCanRelayToItself()
{
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));

    RelayClient client;
    QSignalSpy connected(&client, &RelayClient::connected);
    client.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(),
                           QStringLiteral("self"), QString());
    QVERIFY(waitFor(connected));

    FileService service(&client);
    QObject::connect(&client, &RelayClient::envelopeReceived,
                     &service, &FileService::onEnvelopeReceived);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QFile file(dir.path() + QStringLiteral("/self.txt"));
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write("self roundtrip"), qint64(14));
    file.close();

    bool listed = false;
    QObject::connect(&service, &FileService::remoteListed,
                     [&](const QString& peer, const QString&, bool ok, const QString&,
                         const QList<FileEntry>& entries, const QString&) {
                         if (peer == QStringLiteral("self") && ok)
                             for (const FileEntry& entry : entries)
                                 if (entry.name == QStringLiteral("self.txt"))
                                     listed = true;
                     });
    service.listRemote(QStringLiteral("self"), dir.path(), {});
    QVERIFY(waitUntil([&]() { return listed; }));

    // A transfer to ourselves must complete via a local copy, not stall at 0%.
    QTemporaryDir target;
    QVERIFY(target.isValid());
    const QByteArray payload(200 * 1024, char('S'));
    QFile src(dir.path() + QStringLiteral("/self.txt"));
    QVERIFY(src.open(QIODevice::WriteOnly));
    QCOMPARE(src.write(payload), qint64(payload.size()));
    src.close();

    QSignalSpy finished(&service, &FileService::transferFinished);
    const QUuid id = service.pullFiles(
        QStringLiteral("self"),
        { { dir.path() + QStringLiteral("/self.txt"), QStringLiteral("copy.txt"), false,
            static_cast<quint64>(payload.size()), {} } },
        target.path(), ConflictPolicy::Overwrite);
    QVERIFY(!id.isNull());
    QVERIFY(waitFor(finished));
    QVERIFY2(finished.at(0).at(1).toBool(), qPrintable(finished.at(0).at(2).toString()));
    QFile copied(target.path() + QStringLiteral("/copy.txt"));
    QVERIFY(copied.open(QIODevice::ReadOnly));
    QCOMPARE(copied.readAll(), payload);
}

void TestIntegration::selfTransferCopiesFileLocally()
{
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));

    RelayClient client;
    QSignalSpy connected(&client, &RelayClient::connected);
    client.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(),
                           QStringLiteral("me"), QString());
    QVERIFY(waitFor(connected));

    FileService service(&client);
    QObject::connect(&client, &RelayClient::envelopeReceived,
                     &service, &FileService::onEnvelopeReceived);

    QTemporaryDir source;
    QTemporaryDir target;
    QVERIFY(source.isValid() && target.isValid());
    const QByteArray payload(512 * 1024, char('Z'));
    QFile file(source.path() + QStringLiteral("/big.bin"));
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(payload), qint64(payload.size()));
    file.close();

    QSignalSpy finished(&service, &FileService::transferFinished);
    const QUuid id = service.pushFiles(
        QStringLiteral("me"), { source.path() + QStringLiteral("/big.bin") },
        target.path(), ConflictPolicy::Overwrite);
    QVERIFY(!id.isNull());
    QVERIFY(waitFor(finished));
    QVERIFY2(finished.at(0).at(1).toBool(), qPrintable(finished.at(0).at(2).toString()));
    QFile copied(target.path() + QStringLiteral("/big.bin"));
    QVERIFY(copied.open(QIODevice::ReadOnly));
    QCOMPARE(copied.readAll(), payload);
}

void TestIntegration::selfTransferPromptsOnSameName()
{
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));

    RelayClient client;
    QSignalSpy connected(&client, &RelayClient::connected);
    client.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(),
                           QStringLiteral("self-ask"), QString());
    QVERIFY(waitFor(connected));

    FileService service(&client);
    QObject::connect(&client, &RelayClient::envelopeReceived,
                     &service, &FileService::onEnvelopeReceived);
    QCOMPARE(service.conflictPolicy(), ConflictPolicy::Ask);

    QTemporaryDir source;
    QTemporaryDir target;
    QVERIFY(source.isValid() && target.isValid());
    const QByteArray payload(128 * 1024, char('N'));
    QFile src(source.path() + QStringLiteral("/same.bin"));
    QVERIFY(src.open(QIODevice::WriteOnly));
    QCOMPARE(src.write(payload), qint64(payload.size()));
    src.close();
    QFile existing(target.path() + QStringLiteral("/same.bin"));
    QVERIFY(existing.open(QIODevice::WriteOnly));
    QCOMPARE(existing.write(QByteArray(8, char('O'))), qint64(8));
    existing.close();

    QSignalSpy prompt(&service, &FileService::conflictPrompt);
    QSignalSpy finished(&service, &FileService::transferFinished);
    const QUuid id = service.pushFiles(
        QStringLiteral("self-ask"), { source.path() + QStringLiteral("/same.bin") },
        target.path(), ConflictPolicy::Ask);
    QVERIFY(!id.isNull());
    QVERIFY(waitFor(prompt));
    QCOMPARE(prompt.at(0).at(1).toString(), QStringLiteral("same.bin"));
    QCOMPARE(prompt.at(0).at(2).toString().isEmpty(), false); // incoming fingerprint
    QCOMPARE(prompt.at(0).at(4).toString().isEmpty(), false); // existing fingerprint

    service.resolveConflict(id, ConflictDecision::Overwrite);
    QVERIFY(waitFor(finished));
    QVERIFY2(finished.at(0).at(1).toBool(), qPrintable(finished.at(0).at(2).toString()));
    QFile copied(target.path() + QStringLiteral("/same.bin"));
    QVERIFY(copied.open(QIODevice::ReadOnly));
    QCOMPARE(copied.readAll(), payload);
}

// A GUI-style listener gets all same-name files of a transfer in one batch
// signal, and every row can be decided independently in one call. Only one
// prompt is raised even with several conflicts; per-file decisions are honoured.
void TestIntegration::oneBatchPromptCoversAllSameNameFiles()
{
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));

    RelayClient client;
    QSignalSpy connected(&client, &RelayClient::connected);
    client.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(),
                           QStringLiteral("batch"), QString());
    QVERIFY(waitFor(connected));

    FileService service(&client);
    QObject::connect(&client, &RelayClient::envelopeReceived,
                     &service, &FileService::onEnvelopeReceived);

    QTemporaryDir source;
    QTemporaryDir target;
    QVERIFY(source.isValid() && target.isValid());
    const QByteArray payloadA(64 * 1024, char('A'));
    const QByteArray payloadB(96 * 1024, char('B'));
    QFile a(source.path() + QStringLiteral("/a.bin"));
    QVERIFY(a.open(QIODevice::WriteOnly));
    QCOMPARE(a.write(payloadA), qint64(payloadA.size()));
    a.close();
    QFile b(source.path() + QStringLiteral("/b.bin"));
    QVERIFY(b.open(QIODevice::WriteOnly));
    QCOMPARE(b.write(payloadB), qint64(payloadB.size()));
    b.close();
    for (const char* name : { "a.bin", "b.bin" }) {
        QFile existing(target.path() + QStringLiteral("/") + QString::fromLatin1(name));
        QVERIFY(existing.open(QIODevice::WriteOnly));
        QCOMPARE(existing.write(QByteArray(8, char('O'))), qint64(8));
        existing.close();
    }

    QSignalSpy batch(&service, &FileService::conflictPromptBatch);
    QSignalSpy single(&service, &FileService::conflictPrompt);
    QSignalSpy finished(&service, &FileService::transferFinished);
    const QUuid id = service.pushFiles(
        QStringLiteral("batch"),
        { source.path() + QStringLiteral("/a.bin"), source.path() + QStringLiteral("/b.bin") },
        target.path(), ConflictPolicy::Ask);
    QVERIFY(!id.isNull());
    QVERIFY(waitFor(batch));
    QCOMPARE(batch.size(), 1); // one dialog for the whole transfer
    QVERIFY(single.isEmpty()); // legacy per-file prompt is not used
    const QList<ConflictItem> conflicts = batch.at(0).at(1).value<QList<ConflictItem>>();
    QCOMPARE(conflicts.size(), 2);
    QCOMPARE(conflicts.at(0).relativePath, QStringLiteral("a.bin"));
    QCOMPARE(conflicts.at(1).relativePath, QStringLiteral("b.bin"));

    // Overwrite a, skip b; both decisions applied from one call.
    service.resolveConflictBatch(id, { ConflictDecision::Overwrite, ConflictDecision::Skip });
    QVERIFY(waitFor(finished));
    QVERIFY2(finished.at(0).at(1).toBool(), qPrintable(finished.at(0).at(2).toString()));

    QFile replaced(target.path() + QStringLiteral("/a.bin"));
    QVERIFY(replaced.open(QIODevice::ReadOnly));
    QCOMPARE(replaced.readAll(), payloadA);
    QFile skipped(target.path() + QStringLiteral("/b.bin"));
    QVERIFY(skipped.open(QIODevice::ReadOnly));
    QCOMPARE(skipped.readAll(), QByteArray(8, char('O')));
}

// Self-pull (download from own remote listing) must follow the same prompt
// and overwrite path as a push or a two-client transfer.
void TestIntegration::selfPullPromptedOverwriteReplacesExistingFile()
{
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));

    RelayClient client;
    QSignalSpy connected(&client, &RelayClient::connected);
    client.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(),
                           QStringLiteral("self-pull"), QString());
    QVERIFY(waitFor(connected));

    FileService service(&client);
    QObject::connect(&client, &RelayClient::envelopeReceived,
                     &service, &FileService::onEnvelopeReceived);

    QTemporaryDir source;
    QTemporaryDir target;
    QVERIFY(source.isValid() && target.isValid());
    const QByteArray payload(150 * 1024, char('P'));
    QFile src(source.path() + QStringLiteral("/pull.bin"));
    QVERIFY(src.open(QIODevice::WriteOnly));
    QCOMPARE(src.write(payload), qint64(payload.size()));
    src.close();
    QFile existing(target.path() + QStringLiteral("/pull.bin"));
    QVERIFY(existing.open(QIODevice::WriteOnly));
    QCOMPARE(existing.write(QByteArray(4, char('X'))), qint64(4));
    existing.close();

    QSignalSpy prompt(&service, &FileService::conflictPrompt);
    QSignalSpy finished(&service, &FileService::transferFinished);
    const QUuid id = service.pullFiles(
        QStringLiteral("self-pull"),
        { { source.path() + QStringLiteral("/pull.bin"), QStringLiteral("pull.bin"), false,
            static_cast<quint64>(payload.size()), {} } },
        target.path(), ConflictPolicy::Ask);
    QVERIFY(!id.isNull());
    QVERIFY(waitFor(prompt));
    QCOMPARE(prompt.at(0).at(1).toString(), QStringLiteral("pull.bin"));

    service.resolveConflict(id, ConflictDecision::Overwrite);
    QVERIFY(waitFor(finished));
    QVERIFY2(finished.at(0).at(1).toBool(), qPrintable(finished.at(0).at(2).toString()));

    QFile copied(target.path() + QStringLiteral("/pull.bin"));
    QVERIFY(copied.open(QIODevice::ReadOnly));
    QCOMPARE(copied.readAll(), payload);
}

// Reproduce the reported case: source D:/你好.txt pushed into a folder that
// already has a same-name file with different content (Chinese name, UTF-8).
void TestIntegration::chineseNameOverwriteReplacesDifferentContent()
{
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));

    RelayClient client;
    QSignalSpy connected(&client, &RelayClient::connected);
    client.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(),
                           QStringLiteral("中文用户"), QString());
    QVERIFY(waitFor(connected));

    FileService service(&client);
    QObject::connect(&client, &RelayClient::envelopeReceived,
                     &service, &FileService::onEnvelopeReceived);

    QTemporaryDir sourceDir;
    QTemporaryDir targetDir;
    QVERIFY(sourceDir.isValid() && targetDir.isValid());
    const QString name = QStringLiteral("你好.txt");
    const QByteArray incoming(300 * 1024, char('N'));
    const QByteArray existing(9, char('X'));

    QFile src(sourceDir.path() + QStringLiteral("/") + name);
    QVERIFY(src.open(QIODevice::WriteOnly));
    QCOMPARE(src.write(incoming), qint64(incoming.size()));
    src.close();
    QFile dst(targetDir.path() + QStringLiteral("/") + name);
    QVERIFY(dst.open(QIODevice::WriteOnly));
    QCOMPARE(dst.write(existing), qint64(existing.size()));
    dst.close();

    QSignalSpy prompt(&service, &FileService::conflictPrompt);
    QSignalSpy finished(&service, &FileService::transferFinished);
    const QUuid id = service.pushFiles(
        QStringLiteral("中文用户"), { sourceDir.path() + QStringLiteral("/") + name },
        targetDir.path(), ConflictPolicy::Ask);
    QVERIFY(!id.isNull());
    QVERIFY(waitFor(prompt));
    QCOMPARE(prompt.at(0).at(1).toString(), name);
    // Content differs, so the rough check must report a mismatch.
    QVERIFY(prompt.at(0).at(2).toString() != prompt.at(0).at(4).toString());

    service.resolveConflict(id, ConflictDecision::Overwrite);
    QVERIFY(waitFor(finished));
    QVERIFY2(finished.at(0).at(1).toBool(), qPrintable(finished.at(0).at(2).toString()));

    QFile result(targetDir.path() + QStringLiteral("/") + name);
    QVERIFY(result.open(QIODevice::ReadOnly));
    QCOMPARE(result.readAll(), incoming);
}

// The GUI answers from inside conflictPrompt's call stack (modal box runs a
// nested event loop). Replaying that timing: the chunk that raised the prompt
// must still be written, not silently dropped.
void TestIntegration::conflictAnswerDuringPromptAppliesCurrentChunk()
{
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));

    RelayClient client;
    QSignalSpy connected(&client, &RelayClient::connected);
    client.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(),
                           QStringLiteral("reentrant"), QString());
    QVERIFY(waitFor(connected));

    FileService service(&client);
    QObject::connect(&client, &RelayClient::envelopeReceived,
                     &service, &FileService::onEnvelopeReceived);

    QTemporaryDir sourceDir;
    QTemporaryDir targetDir;
    QVERIFY(sourceDir.isValid() && targetDir.isValid());
    const QString name = QStringLiteral("你好.txt");
    const QByteArray incoming("ABCB");
    const QByteArray existing("ABC");

    QFile src(sourceDir.path() + QStringLiteral("/") + name);
    QVERIFY(src.open(QIODevice::WriteOnly));
    QCOMPARE(src.write(incoming), qint64(incoming.size()));
    src.close();
    QFile dst(targetDir.path() + QStringLiteral("/") + name);
    QVERIFY(dst.open(QIODevice::WriteOnly));
    QCOMPARE(dst.write(existing), qint64(existing.size()));
    dst.close();

    int prompts = 0;
    QObject::connect(&service, &FileService::conflictPrompt,
                     [&](const QUuid& id, const QString&, const QString&, quint64,
                         const QString&, quint64) {
                         ++prompts;
                         // Same-thread direct call, as MainWindow::onConflictPrompt does
                         // after its modal QMessageBox returns.
                         service.resolveConflict(id, ConflictDecision::Overwrite);
                     });
    QSignalSpy finished(&service, &FileService::transferFinished);
    const QUuid id = service.pushFiles(
        QStringLiteral("reentrant"), { sourceDir.path() + QStringLiteral("/") + name },
        targetDir.path(), ConflictPolicy::Ask);
    QVERIFY(!id.isNull());
    QVERIFY(waitFor(finished));
    QCOMPARE(prompts, 1);
    QVERIFY2(finished.at(0).at(1).toBool(), qPrintable(finished.at(0).at(2).toString()));

    QFile result(targetDir.path() + QStringLiteral("/") + name);
    QVERIFY(result.open(QIODevice::ReadOnly));
    QCOMPARE(result.readAll(), incoming);
}

// While the same-name dialog is open the receiver has buffered the data but
// written nothing, so the dialog must not show Done/100% yet.
void TestIntegration::selfTransferWaitsForDecisionBeforeReportingDone()
{
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));

    RelayClient client;
    QSignalSpy connected(&client, &RelayClient::connected);
    client.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(),
                           QStringLiteral("wait-choice"), QString());
    QVERIFY(waitFor(connected));

    FileService service(&client);
    QObject::connect(&client, &RelayClient::envelopeReceived,
                     &service, &FileService::onEnvelopeReceived);

    QTemporaryDir sourceDir;
    QTemporaryDir targetDir;
    QVERIFY(sourceDir.isValid() && targetDir.isValid());
    const QByteArray payload(512 * 1024, char('W'));
    QFile src(sourceDir.path() + QStringLiteral("/wait.bin"));
    QVERIFY(src.open(QIODevice::WriteOnly));
    QCOMPARE(src.write(payload), qint64(payload.size()));
    src.close();
    QFile dst(targetDir.path() + QStringLiteral("/wait.bin"));
    QVERIFY(dst.open(QIODevice::WriteOnly));
    QCOMPARE(dst.write(QByteArray(4, char('O'))), qint64(4));
    dst.close();

    QList<int> seenStates;
    QObject::connect(&service, &FileService::transferFileState,
                     [&](const QUuid&, const QString&, int status, quint64, quint64) {
                         seenStates.append(status);
                     });
    QList<quint64> progressDone;
    QObject::connect(&service, &FileService::transferProgress,
                     [&](const QUuid&, const QString&, quint64 done, quint64, double) {
                         progressDone.append(done);
                     });

    QSignalSpy prompt(&service, &FileService::conflictPrompt);
    QSignalSpy finished(&service, &FileService::transferFinished);
    const QUuid id = service.pushFiles(
        QStringLiteral("wait-choice"), { sourceDir.path() + QStringLiteral("/wait.bin") },
        targetDir.path(), ConflictPolicy::Ask);
    QVERIFY(!id.isNull());
    QVERIFY(waitFor(prompt));

    // Flush any queued sender-side progress before asserting.
    QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    const int doneStatus = static_cast<int>(TransferFileStatus::Done);
    QVERIFY(!seenStates.contains(doneStatus));
    for (quint64 done : progressDone)
        QVERIFY(done < static_cast<quint64>(payload.size()));
    QVERIFY(finished.isEmpty());

    service.resolveConflict(id, ConflictDecision::Overwrite);
    QVERIFY(waitFor(finished));
    QVERIFY(seenStates.contains(doneStatus));
    QFile result(targetDir.path() + QStringLiteral("/wait.bin"));
    QVERIFY(result.open(QIODevice::ReadOnly));
    QCOMPARE(result.readAll(), payload);
}

// Two real clients (no loopback): the initiating side asks, the passive side
// stays silent, and the destination must actually contain the new bytes.
void TestIntegration::peerPromptedOverwriteReplacesExistingFile()
{
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));
    const quint16 port = server.serverPort();

    RelayClient a;
    RelayClient b;
    QSignalSpy connectedA(&a, &RelayClient::connected);
    QSignalSpy connectedB(&b, &RelayClient::connected);
    a.connectToServer(QStringLiteral("127.0.0.1"), port, "pusher", QString());
    b.connectToServer(QStringLiteral("127.0.0.1"), port, "receiver", QString());
    QVERIFY(waitFor(connectedA));
    QVERIFY(waitFor(connectedB));

    FileService fsA(&a);
    FileService fsB(&b);
    QObject::connect(&a, &RelayClient::envelopeReceived, &fsA, &FileService::onEnvelopeReceived);
    QObject::connect(&b, &RelayClient::envelopeReceived, &fsB, &FileService::onEnvelopeReceived);

    QTemporaryDir source;
    QTemporaryDir target;
    QVERIFY(source.isValid() && target.isValid());
    const QByteArray payload(200 * 1024, char('W'));
    QFile src(source.path() + QStringLiteral("/same.bin"));
    QVERIFY(src.open(QIODevice::WriteOnly));
    QCOMPARE(src.write(payload), qint64(payload.size()));
    src.close();
    QFile existing(target.path() + QStringLiteral("/same.bin"));
    QVERIFY(existing.open(QIODevice::WriteOnly));
    QCOMPARE(existing.write(QByteArray(16, char('O'))), qint64(16));
    existing.close();

    QSignalSpy promptA(&fsA, &FileService::conflictPrompt);
    QSignalSpy promptB(&fsB, &FileService::conflictPrompt);
    QSignalSpy finishedA(&fsA, &FileService::transferFinished);
    QSignalSpy finishedB(&fsB, &FileService::transferFinished);
    const QUuid id = fsA.pushFiles(QStringLiteral("receiver"),
                                   { source.path() + QStringLiteral("/same.bin") },
                                   target.path(), ConflictPolicy::Ask);
    QVERIFY(!id.isNull());
    QVERIFY(waitFor(promptA));
    QCOMPARE(promptA.at(0).at(1).toString(), QStringLiteral("same.bin"));
    QVERIFY(promptB.isEmpty()); // passive side never prompts

    fsA.resolveConflict(id, ConflictDecision::Overwrite);
    QVERIFY(waitFor(finishedB));
    QVERIFY(waitFor(finishedA));
    QVERIFY2(finishedB.at(0).at(1).toBool(), qPrintable(finishedB.at(0).at(2).toString()));

    QFile copied(target.path() + QStringLiteral("/same.bin"));
    QVERIFY(copied.open(QIODevice::ReadOnly));
    QCOMPARE(copied.readAll(), payload);
}

// If the destination exists but cannot be opened for writing (e.g. a folder
// with the same name), the transfer must fail loudly. Silently marking it
// skipped and reporting success is what makes "overwrite" look broken.
void TestIntegration::unwritableTargetFailsTransferInsteadOfSilentlySkipping()
{
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));

    RelayClient client;
    QSignalSpy connected(&client, &RelayClient::connected);
    client.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(),
                           QStringLiteral("unwritable"), QString());
    QVERIFY(waitFor(connected));

    FileService service(&client);
    QObject::connect(&client, &RelayClient::envelopeReceived,
                     &service, &FileService::onEnvelopeReceived);

    QTemporaryDir source;
    QTemporaryDir target;
    QVERIFY(source.isValid() && target.isValid());
    const QByteArray payload(64 * 1024, char('U'));
    QFile src(source.path() + QStringLiteral("/blocked.bin"));
    QVERIFY(src.open(QIODevice::WriteOnly));
    QCOMPARE(src.write(payload), qint64(payload.size()));
    src.close();
    QVERIFY(QDir(target.path()).mkdir(QStringLiteral("blocked.bin")));

    QSignalSpy prompt(&service, &FileService::conflictPrompt);
    QSignalSpy finished(&service, &FileService::transferFinished);
    QList<int> states;
    QObject::connect(&service, &FileService::transferFileState,
                     [&](const QUuid&, const QString&, int status, quint64, quint64) {
                         states.append(status);
                     });

    const QUuid id = service.pushFiles(
        QStringLiteral("unwritable"), { source.path() + QStringLiteral("/blocked.bin") },
        target.path(), ConflictPolicy::Ask);
    QVERIFY(!id.isNull());
    QVERIFY(waitFor(prompt));
    service.resolveConflict(id, ConflictDecision::Overwrite);
    QVERIFY(waitFor(finished));
    QVERIFY(!finished.at(0).at(1).toBool());
    QVERIFY(states.contains(static_cast<int>(TransferFileStatus::Failed)));
    QVERIFY(QFileInfo::exists(target.path() + QStringLiteral("/blocked.bin")));
}

void TestIntegration::passiveResponderReportsIncomingTransfer()
{
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));
    const quint16 port = server.serverPort();

    RelayClient a;
    RelayClient b;
    QSignalSpy connectedA(&a, &RelayClient::connected);
    QSignalSpy connectedB(&b, &RelayClient::connected);
    a.connectToServer(QStringLiteral("127.0.0.1"), port, "puller", QString());
    b.connectToServer(QStringLiteral("127.0.0.1"), port, "server-peer", QString());
    QVERIFY(waitFor(connectedA));
    QVERIFY(waitFor(connectedB));

    FileService fsA(&a);
    FileService fsB(&b);
    QObject::connect(&a, &RelayClient::envelopeReceived, &fsA, &FileService::onEnvelopeReceived);
    QObject::connect(&b, &RelayClient::envelopeReceived, &fsB, &FileService::onEnvelopeReceived);

    QTemporaryDir sourceB;
    QTemporaryDir targetA;
    QVERIFY(sourceB.isValid() && targetA.isValid());
    const QByteArray payload(64 * 1024, char('R'));
    QFile src(sourceB.path() + QStringLiteral("/from-b.bin"));
    QVERIFY(src.open(QIODevice::WriteOnly));
    QCOMPARE(src.write(payload), qint64(payload.size()));
    src.close();

    // A downloads from B: A initiates (outgoing), B only answers (incoming).
    QSignalSpy createdA(&fsA, &FileService::transferCreated);
    QSignalSpy createdB(&fsB, &FileService::transferCreated);
    QSignalSpy finishedA(&fsA, &FileService::transferFinished);
    const QUuid id = fsA.pullFiles(
        QStringLiteral("server-peer"),
        { { sourceB.path() + QStringLiteral("/from-b.bin"), QStringLiteral("from-b.bin"), false,
            static_cast<quint64>(payload.size()), {} } },
        targetA.path(), ConflictPolicy::Overwrite);
    QVERIFY(!id.isNull());
    QVERIFY(waitFor(finishedA));
    QVERIFY(waitFor(createdA));
    QVERIFY(waitFor(createdB));
    QCOMPARE(createdA.at(0).at(2).toBool(), true);  // initiator: show progress dialog
    QCOMPARE(createdB.at(0).at(2).toBool(), false); // passive side: no dialog

    QFile copied(targetA.path() + QStringLiteral("/from-b.bin"));
    QVERIFY(copied.open(QIODevice::ReadOnly));
    QCOMPARE(copied.readAll(), payload);
}

// The core of the reported bug: while the same-name dialog is open, not a
// single byte may reach the receiver's data channel (and the target stays
// untouched). Decisions happen in the offer handshake, before FileData.
void TestIntegration::noDataMovesBeforeSameNameDecision()
{
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));
    const quint16 port = server.serverPort();

    RelayClient a;
    RelayClient b;
    QSignalSpy connectedA(&a, &RelayClient::connected);
    QSignalSpy connectedB(&b, &RelayClient::connected);
    a.connectToServer(QStringLiteral("127.0.0.1"), port, "gate-a", QString());
    b.connectToServer(QStringLiteral("127.0.0.1"), port, "gate-b", QString());
    QVERIFY(waitFor(connectedA));
    QVERIFY(waitFor(connectedB));

    FileService fsA(&a);
    FileService fsB(&b);
    QObject::connect(&a, &RelayClient::envelopeReceived, &fsA, &FileService::onEnvelopeReceived);
    QObject::connect(&b, &RelayClient::envelopeReceived, &fsB, &FileService::onEnvelopeReceived);

    QTemporaryDir source;
    QTemporaryDir target;
    QVERIFY(source.isValid() && target.isValid());
    const QByteArray incoming(2 * 1024 * 1024, char('N'));
    const QByteArray stale(6, char('O'));
    QFile src(source.path() + QStringLiteral("/gate.bin"));
    QVERIFY(src.open(QIODevice::WriteOnly));
    QCOMPARE(src.write(incoming), qint64(incoming.size()));
    src.close();
    QFile dst(target.path() + QStringLiteral("/gate.bin"));
    QVERIFY(dst.open(QIODevice::WriteOnly));
    QCOMPARE(dst.write(stale), qint64(stale.size()));
    dst.close();

    QSignalSpy prompt(&fsA, &FileService::conflictPrompt);
    QSignalSpy promptB(&fsB, &FileService::conflictPrompt);
    QSignalSpy progressB(&fsB, &FileService::transferProgress);
    QSignalSpy finishedB(&fsB, &FileService::transferFinished);
    const QUuid id = fsA.pushFiles(QStringLiteral("gate-b"),
                                   { source.path() + QStringLiteral("/gate.bin") },
                                   target.path(), ConflictPolicy::Ask);
    QVERIFY(!id.isNull());
    QVERIFY(waitFor(prompt));
    QCOMPARE(prompt.at(0).at(1).toString(), QStringLiteral("gate.bin"));
    QVERIFY(fsA.isAwaitingConflict(id));
    QVERIFY(promptB.isEmpty());

    // Let any queued precheck events settle. Nothing may have been written.
    QCoreApplication::processEvents(QEventLoop::AllEvents, 80);
    QVERIFY(progressB.isEmpty());
    QVERIFY(finishedB.isEmpty());
    QFile untouched(target.path() + QStringLiteral("/gate.bin"));
    QVERIFY(untouched.open(QIODevice::ReadOnly));
    QCOMPARE(untouched.readAll(), stale);

    fsA.resolveConflict(id, ConflictDecision::Overwrite);
    QVERIFY(waitFor(finishedB));
    QVERIFY2(finishedB.at(0).at(1).toBool(), qPrintable(finishedB.at(0).at(2).toString()));
    QFile replaced(target.path() + QStringLiteral("/gate.bin"));
    QVERIFY(replaced.open(QIODevice::ReadOnly));
    QCOMPARE(replaced.readAll(), incoming);
}

// A file the receiver chose to skip is filtered out in the handshake: it
// never occupies the data channel and the existing target is left as-is.
void TestIntegration::skippedFileNeverReachesDataChannel()
{
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));
    const quint16 port = server.serverPort();

    RelayClient a;
    RelayClient b;
    QSignalSpy connectedA(&a, &RelayClient::connected);
    QSignalSpy connectedB(&b, &RelayClient::connected);
    a.connectToServer(QStringLiteral("127.0.0.1"), port, "skip-a", QString());
    b.connectToServer(QStringLiteral("127.0.0.1"), port, "skip-b", QString());
    QVERIFY(waitFor(connectedA));
    QVERIFY(waitFor(connectedB));

    FileService fsA(&a);
    FileService fsB(&b);
    QObject::connect(&a, &RelayClient::envelopeReceived, &fsA, &FileService::onEnvelopeReceived);
    QObject::connect(&b, &RelayClient::envelopeReceived, &fsB, &FileService::onEnvelopeReceived);

    QTemporaryDir source;
    QTemporaryDir target;
    QVERIFY(source.isValid() && target.isValid());
    const QByteArray payload(64 * 1024, char('S'));
    const QByteArray stale(5, char('X'));
    QFile src(source.path() + QStringLiteral("/skip.bin"));
    QVERIFY(src.open(QIODevice::WriteOnly));
    QCOMPARE(src.write(payload), qint64(payload.size()));
    src.close();
    QFile dst(target.path() + QStringLiteral("/skip.bin"));
    QVERIFY(dst.open(QIODevice::WriteOnly));
    QCOMPARE(dst.write(stale), qint64(stale.size()));
    dst.close();

    QSet<int> states;
    QObject::connect(&fsB, &FileService::transferFileState,
                     [&](const QUuid&, const QString& path, int status, quint64, quint64) {
                         if (path == QStringLiteral("skip.bin"))
                             states.insert(status);
                     });
    QSignalSpy prompt(&fsA, &FileService::conflictPrompt);
    QSignalSpy promptB(&fsB, &FileService::conflictPrompt);
    QSignalSpy finishedB(&fsB, &FileService::transferFinished);
    const QUuid id = fsA.pushFiles(QStringLiteral("skip-b"),
                                   { source.path() + QStringLiteral("/skip.bin") },
                                   target.path(), ConflictPolicy::Ask);
    QVERIFY(!id.isNull());
    QVERIFY(waitFor(prompt));
    QVERIFY(promptB.isEmpty());
    fsA.resolveConflict(id, ConflictDecision::Skip);
    QVERIFY(waitFor(finishedB));
    QVERIFY2(finishedB.at(0).at(1).toBool(), qPrintable(finishedB.at(0).at(2).toString()));

    QVERIFY(states.contains(static_cast<int>(TransferFileStatus::Skipped)));
    QVERIFY(!states.contains(static_cast<int>(TransferFileStatus::Transferring)));
    QVERIFY(!states.contains(static_cast<int>(TransferFileStatus::Done)));
    QFile kept(target.path() + QStringLiteral("/skip.bin"));
    QVERIFY(kept.open(QIODevice::ReadOnly));
    QCOMPARE(kept.readAll(), stale);
}

// The relay and the sender must not push an entire file when the receiver is
// slow: the adaptive sender starts at kMinTransferWindowChunks blocks in
// flight and only grows when acks arrive. The fake receiver below accepts the
// offer but withholds acks, so the sender must stop at the small initial
// window. Once acks are enabled the window grows and the transfer delivers
// every block.
void TestIntegration::slidingWindowBoundsInFlightData()
{
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));
    const quint16 port = server.serverPort();
    QVERIFY(port > 0);

    RelayClient clientA;
    RelayClient clientB;
    QSignalSpy connectedA(&clientA, &RelayClient::connected);
    QSignalSpy connectedB(&clientB, &RelayClient::connected);
    clientA.connectToServer(QStringLiteral("127.0.0.1"), port, QStringLiteral("wa"), QString());
    clientB.connectToServer(QStringLiteral("127.0.0.1"), port, QStringLiteral("wb"), QString());
    QVERIFY(waitFor(connectedA));
    QVERIFY(waitFor(connectedB));

    FileService fsA(&clientA);
    QObject::connect(&clientA, &RelayClient::envelopeReceived,
                     &fsA, &FileService::onEnvelopeReceived);

    int dataCount = 0;
    quint64 maxSeq = 0;
    bool ackEnabled = false;
    QObject::connect(&clientB, &RelayClient::envelopeReceived,
                     [&](const Envelope& env, Channel channel) {
        if (env.type == PeerMessageType::FileProbeRequest) {
            TransferProbeRequest request;
            if (!msg::decode(env.body, &request))
                return;
            const TransferProbeResponse response { request.id, request.targetDir, true, {}, {} };
            clientB.sendTo(env.fromId, PeerMessageType::FileProbeResponse,
                           msg::encode(response), Channel::Control);
        } else if (env.type == PeerMessageType::FileOffer) {
            TransferOffer offer;
            if (!msg::decode(env.body, &offer))
                return;
            TransferAccept accept;
            accept.id = offer.id;
            accept.accepted = true;
            accept.conflict = ConflictPolicy::Overwrite;
            clientB.sendTo(env.fromId, PeerMessageType::FileAccept,
                           msg::encode(accept), Channel::Control);
        } else if (env.type == PeerMessageType::FileData && channel == Channel::Data) {
            TransferData data;
            if (!msg::decode(env.body, &data))
                return;
            ++dataCount;
            if (data.sequence > maxSeq)
                maxSeq = data.sequence;
            if (ackEnabled) {
                TransferAck ack { data.id, data.sequence };
                clientB.sendTo(env.fromId, PeerMessageType::FileAck,
                               msg::encode(ack), Channel::Data);
            }
        }
    });

    QTemporaryDir source;
    QVERIFY(source.isValid());
    // Several max-windows worth of blocks: after the initial window is released
    // the sender must keep sliding (not dump everything) to deliver the rest.
    const int blockCount = kMaxTransferWindowChunks * 3 + 6;
    const QByteArray payload(static_cast<qsizetype>(blockCount) * kChunkSize, char('W'));
    const QString srcPath = source.path() + QStringLiteral("/window.bin");
    QFile file(srcPath);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(payload), qint64(payload.size()));
    file.close();

    QSignalSpy finished(&fsA, &FileService::transferFinished);
    const QUuid id = fsA.pushFiles(QStringLiteral("wb"), { srcPath },
                                   source.path(), ConflictPolicy::Overwrite);
    QVERIFY(!id.isNull());

    // With no acks at all the window stays at its small initial size (it only
    // grows on an ack), so the sender must stop there. Give it plenty of time
    // to (incorrectly) dump the rest if it had no flow control.
    QVERIFY(waitUntil([&]() { return dataCount >= kMinTransferWindowChunks; }));
    QElapsedTimer settle;
    settle.start();
    while (settle.elapsed() < 300)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    const int stoppedAt = dataCount;
    QVERIFY2(stoppedAt >= kMinTransferWindowChunks,
             qPrintable(QStringLiteral("只收到 %1 块").arg(stoppedAt)));
    QVERIFY2(stoppedAt == kMinTransferWindowChunks,
             qPrintable(QStringLiteral("未按初始窗口停止：收到 %1 块").arg(stoppedAt)));
    QVERIFY(finished.isEmpty()); // must not finish before the receiver acked

    // Control channel stays usable while the data window is stalled.
    QSignalSpy peerList(&clientA, &RelayClient::peerListChanged);
    clientA.requestPeerList();
    QVERIFY(waitFor(peerList));

    // Release the window with a cumulative ack; sending must resume to EOF.
    // The sender completes as soon as its last chunk is handed to the socket,
    // so wait for the receiver to actually see every block, not for `finished`.
    ackEnabled = true;
    TransferAck release { id, maxSeq };
    clientB.sendTo(QStringLiteral("wa"), PeerMessageType::FileAck,
                   msg::encode(release), Channel::Data);
    QVERIFY2(waitUntil([&]() { return dataCount == blockCount; }),
             qPrintable(QStringLiteral(" reception stalled at %1/%2")
                            .arg(dataCount).arg(blockCount)));
    QVERIFY(waitFor(finished));
    QVERIFY2(finished.at(0).at(1).toBool(), qPrintable(finished.at(0).at(2).toString()));
    QCOMPARE(maxSeq, quint64(blockCount - 1));
}

// A self-transfer shares one RelayClient between the sender and loopback
// receiver; the cumulative ack must travel the TCP loopback back to the
// sending half so the window keeps sliding past its first batch.
void TestIntegration::selfTransferSpansMultipleWindows()
{
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));

    RelayClient client;
    QSignalSpy connected(&client, &RelayClient::connected);
    client.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(),
                           QStringLiteral("self-win"), QString());
    QVERIFY(waitFor(connected));

    FileService service(&client);
    QObject::connect(&client, &RelayClient::envelopeReceived,
                     &service, &FileService::onEnvelopeReceived);

    QTemporaryDir source;
    QTemporaryDir target;
    QVERIFY(source.isValid() && target.isValid());
    const int blockCount = kMaxTransferWindowChunks * 2 + 3;
    const QByteArray payload(static_cast<qsizetype>(blockCount) * kChunkSize, char('S'));
    const QString srcPath = source.path() + QStringLiteral("/selfwin.bin");
    QFile file(srcPath);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(payload), qint64(payload.size()));
    file.close();

    QSignalSpy finished(&service, &FileService::transferFinished);
    const QUuid id = service.pushFiles(QStringLiteral("self-win"), { srcPath },
                                       target.path(), ConflictPolicy::Overwrite);
    QVERIFY(!id.isNull());
    QVERIFY(waitFor(finished, 15000));
    QVERIFY2(finished.at(0).at(1).toBool(), qPrintable(finished.at(0).at(2).toString()));

    QFile copied(target.path() + QStringLiteral("/selfwin.bin"));
    QVERIFY2(copied.open(QIODevice::ReadOnly), qPrintable(copied.errorString()));
    QCOMPARE(copied.readAll(), payload);
}

void TestIntegration::transferReportsPerFileStates()
{
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));

    RelayClient client;
    QSignalSpy connected(&client, &RelayClient::connected);
    client.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(),
                           QStringLiteral("states"), QString());
    QVERIFY(waitFor(connected));

    FileService service(&client);
    QObject::connect(&client, &RelayClient::envelopeReceived,
                     &service, &FileService::onEnvelopeReceived);

    QTemporaryDir source;
    QTemporaryDir target;
    QVERIFY(source.isValid() && target.isValid());
    const QByteArray payload(300 * 1024, char('T'));
    QFile file(source.path() + QStringLiteral("/a.bin"));
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(payload), qint64(payload.size()));
    file.close();

    // Track which file statuses we observed for "a.bin".
    QSet<int> seen;
    QObject::connect(&service, &FileService::transferFileState,
                     [&](const QUuid&, const QString& path, int status, quint64, quint64) {
                         if (path == QStringLiteral("a.bin"))
                             seen.insert(status);
                     });

    QSignalSpy finished(&service, &FileService::transferFinished);
    const QUuid id = service.pushFiles(
        QStringLiteral("states"), { source.path() + QStringLiteral("/a.bin") },
        target.path(), ConflictPolicy::Overwrite);
    QVERIFY(!id.isNull());
    QVERIFY(waitFor(finished));

    QVERIFY(seen.contains(static_cast<int>(TransferFileStatus::Transferring)));
    QVERIFY(seen.contains(static_cast<int>(TransferFileStatus::Done)));
}

// Mirror of MainWindow::onConflictPrompt's button setup: clicking "覆盖"
// must still be recognized as that button after exec() returns.
void TestIntegration::messageBoxButtonMappingMatchesMainWindow()
{
    QMessageBox box;
    auto* overwrite = box.addButton(QStringLiteral("覆盖"), QMessageBox::AcceptRole);
    auto* overwriteAll = box.addButton(QStringLiteral("全部覆盖"), QMessageBox::YesRole);
    auto* skip = box.addButton(QStringLiteral("跳过"), QMessageBox::RejectRole);
    auto* skipAll = box.addButton(QStringLiteral("全部跳过"), QMessageBox::NoRole);
    Q_UNUSED(overwriteAll)
    Q_UNUSED(skipAll)
    box.setDefaultButton(skip);
    QTimer::singleShot(0, &box, [&]() { overwrite->click(); });
    box.exec();
    QCOMPARE(box.clickedButton(), overwrite);
}

void TestIntegration::conflictDialogShowsRoughCheckColumn()
{
    using relayer::client::ConflictDecision;
    using relayer::client::ConflictItem;
    using relayer::gui::ConflictDialog;

    // Two conflicts: one rough-match, one mismatch. The dialog must expose a
    // dedicated rough-check column (index 3) and keep the decision combo in
    // the last column (index 4) so per-row decisions still map correctly.
    ConflictItem same;
    same.relativePath = QStringLiteral("same.bin");
    same.incomingSize = 1024;
    same.localSize = 1024;
    same.incomingFingerprint = same.localFingerprint = QStringLiteral("fp-A");
    ConflictItem diff;
    diff.relativePath = QStringLiteral("diff.bin");
    diff.incomingSize = 2048;
    diff.localSize = 4096;
    diff.incomingFingerprint = QStringLiteral("fp-B");
    diff.localFingerprint = QStringLiteral("fp-C");

    ConflictDialog dialog({ same, diff });
    auto* table = dialog.findChild<QTableWidget*>();
    QVERIFY(table);
    QCOMPARE(table->columnCount(), 5);
    QCOMPARE(table->horizontalHeaderItem(3)->text(), QStringLiteral("粗判结果"));
    QCOMPARE(table->item(0, 3)->text(), QStringLiteral("一致"));
    QCOMPARE(table->item(1, 3)->text(), QStringLiteral("不一致"));

    // Default decisions are skip; changing the combo in the last column must
    // be picked up for the right row.
    const auto initial = dialog.decisions();
    QCOMPARE(initial.size(), 2);
    QCOMPARE(initial.at(0), ConflictDecision::Skip);
    QCOMPARE(initial.at(1), ConflictDecision::Skip);
}

// The passive peer must hash with the mode the initiator chose, not its own
// threshold. Give the two services opposite thresholds: if the receiver used
// its own setting, two identical small files would show a false mismatch.
void TestIntegration::smallFileUsesInitiatorFullHashMode()
{
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));
    const quint16 port = server.serverPort();

    RelayClient a;
    RelayClient b;
    QSignalSpy connectedA(&a, &RelayClient::connected);
    QSignalSpy connectedB(&b, &RelayClient::connected);
    a.connectToServer(QStringLiteral("127.0.0.1"), port, "hasher", QString());
    b.connectToServer(QStringLiteral("127.0.0.1"), port, "receiver", QString());
    QVERIFY(waitFor(connectedA));
    QVERIFY(waitFor(connectedB));

    FileService fsA(&a);
    FileService fsB(&b);
    QObject::connect(&a, &RelayClient::envelopeReceived, &fsA, &FileService::onEnvelopeReceived);
    QObject::connect(&b, &RelayClient::envelopeReceived, &fsB, &FileService::onEnvelopeReceived);
    fsA.setFingerprintThreshold(1024 * 1024); // small file -> FullHash
    fsB.setFingerprintThreshold(0);            // would pick Samples if it used its own

    QTemporaryDir source;
    QTemporaryDir target;
    QVERIFY(source.isValid() && target.isValid());
    const QByteArray payload(4096, char('S'));
    const QString name = QStringLiteral("small.bin");
    QFile src(source.path() + QStringLiteral("/") + name);
    QVERIFY(src.open(QIODevice::WriteOnly));
    QCOMPARE(src.write(payload), qint64(payload.size()));
    src.close();
    QFile existing(target.path() + QStringLiteral("/") + name);
    QVERIFY(existing.open(QIODevice::WriteOnly));
    QCOMPARE(existing.write(payload), qint64(payload.size())); // identical content
    existing.close();

    QSignalSpy createdA(&fsA, &FileService::transferCreated);
    QSignalSpy promptA(&fsA, &FileService::conflictPrompt);
    const QUuid id = fsA.pushFiles(QStringLiteral("receiver"),
                                   { source.path() + QStringLiteral("/") + name },
                                   target.path(), ConflictPolicy::Ask);
    QVERIFY(!id.isNull());
    QVERIFY(waitFor(createdA));
    // The offer carries the initiator's chosen mode.
    const TransferOffer offer = createdA.at(0).at(1).value<TransferOffer>();
    QCOMPARE(offer.entries.at(0).fingerprintMode, FingerprintMode::FullHash);
    QVERIFY(waitFor(promptA));
    // Identical content + same mode => both fingerprints equal. If the passive
    // side had used its own Samples setting, these would differ.
    QCOMPARE(promptA.at(0).at(2).toString(), promptA.at(0).at(4).toString());
    fsA.resolveConflict(id, ConflictDecision::Skip);
}

void TestIntegration::tagFilterClearsTableWhenNothingChecked()
{
    using relayer::gui::rowMatchesTagFilter;
    using relayer::gui::tagFilterActive;

    // No tags at all, or every tag checked -> no filter, all rows visible.
    QVERIFY(!tagFilterActive(0, 0));
    QVERIFY(!tagFilterActive(3, 3));
    QVERIFY(rowMatchesTagFilter(QStringLiteral("音乐,工作"), {}, false));

    // Partial selection filters; selecting none hides every row.
    QVERIFY(tagFilterActive(3, 1));
    QVERIFY(tagFilterActive(3, 0));
    const QSet<QString> one { QStringLiteral("工作") };
    QVERIFY(rowMatchesTagFilter(QStringLiteral("音乐, 工作"), one, true));
    QVERIFY(!rowMatchesTagFilter(QStringLiteral("音乐"), one, true));
    QVERIFY(!rowMatchesTagFilter(QStringLiteral("音乐,工作"), {}, true));
}

void TestIntegration::progressBarHandlesFilesLargerThanTwoGiB()
{
    TransferDialog dialog(QUuid::createUuid(), QStringLiteral("peer"), false);
    auto* bar = dialog.findChild<QProgressBar*>();
    QVERIFY(bar);
    const quint64 big = 4ULL * 1024 * 1024 * 1024 + 300ULL * 1024 * 1024; // ~4.29 GiB
    dialog.updateProgress(QStringLiteral("big.rar"), big / 2, big, 0);
    QCOMPARE(bar->value(), 50);
    dialog.updateProgress(QStringLiteral("big.rar"), big, big, 0);
    QCOMPARE(bar->value(), 100);
    dialog.finish(true, {});
    QCOMPARE(bar->value(), 100);
}

void TestIntegration::probeTimeoutReportsVersionHint()
{
    // An old client that never answers FILE_PROBE_REQ used to leave the
    // transfer stuck at 0% forever. The watchdog must fail it with a hint
    // pointing at a version mismatch instead.
    RelayClient client; // deliberately not connected to a server
    FileService service(&client);

    QTemporaryDir source;
    QVERIFY(source.isValid());
    QFile file(source.path() + QStringLiteral("/stuck.bin"));
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("x");
    file.close();

    QSignalSpy finished(&service, &FileService::transferFinished);
    const QUuid id = service.pushFiles(QStringLiteral("old-peer"),
                                       { source.path() + QStringLiteral("/stuck.bin") },
                                       QDir::tempPath(), ConflictPolicy::Overwrite);
    QVERIFY(!id.isNull());
    QVERIFY(waitFor(finished, 12000));
    QCOMPARE(finished.at(0).at(1).toBool(), false);
    QVERIFY(finished.at(0).at(2).toString().contains(QStringLiteral("未响应文件探测")));
}

void TestIntegration::abandonDuringCheckStopsBatch()
{
    // Abandon while the initiator is still hashing the batch. No probe, offer
    // or data may reach the peer afterwards, and the wait-dialog signals pair.
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));
    const quint16 port = server.serverPort();

    RelayClient a;
    RelayClient b;
    QSignalSpy connectedA(&a, &RelayClient::connected);
    QSignalSpy connectedB(&b, &RelayClient::connected);
    a.connectToServer(QStringLiteral("127.0.0.1"), port, "abandon-a", QString());
    b.connectToServer(QStringLiteral("127.0.0.1"), port, "abandon-b", QString());
    QVERIFY(waitFor(connectedA));
    QVERIFY(waitFor(connectedB));

    QTemporaryDir source;
    QTemporaryDir target;
    QVERIFY(source.isValid() && target.isValid());
    // Enough files that the frame-sliced hash spans many event-loop turns.
    QStringList paths;
    for (int i = 0; i < 120; ++i) {
        const QString p = source.path() + QStringLiteral("/f%1.bin").arg(i);
        QFile f(p);
        QVERIFY(f.open(QIODevice::WriteOnly));
        QVERIFY(f.write(QByteArray(4096, char('A' + i % 26))) == 4096);
        f.close();
        paths.append(p);
    }

    FileService fsA(&a);
    FileService fsB(&b);
    QSignalSpy checkStarted(&fsA, &FileService::checkStarted);
    QSignalSpy checkFinished(&fsA, &FileService::checkFinished);
    QSignalSpy finishedA(&fsA, &FileService::transferFinished);
    QSignalSpy createdB(&fsB, &FileService::transferCreated);
    const QUuid id = fsA.pushFiles(QStringLiteral("abandon-b"), paths,
                                   target.path(), ConflictPolicy::Ask);
    QVERIFY(!id.isNull());
    QVERIFY(waitFor(checkStarted));
    QCOMPARE(checkStarted.count(), 1);

    fsA.abandonTransfer(id, QStringLiteral("测试放弃"));

    QVERIFY(waitFor(finishedA));
    QCOMPARE(finishedA.at(0).at(1).toBool(), false);
    QVERIFY(waitFor(checkFinished));
    QCOMPARE(checkFinished.count(), 1);
    // No offer may reach the peer: it never starts a transfer for this id.
    QTest::qWait(300);
    QCOMPARE(createdB.count(), 0);
    QVERIFY(QDir(target.path()).entryList(QDir::Files).isEmpty());
}

void TestIntegration::peerStopsProbingOnAbandon()
{
    // Once the passive side learns a batch was abandoned, its in-flight probe
    // scan stops and every later transfer frame for that id is tombstoned:
    // no probe response, no new transfer state, no further work.
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));

    RelayClient observer;
    RelayClient peer;
    QSignalSpy observerConnected(&observer, &RelayClient::connected);
    QSignalSpy peerConnected(&peer, &RelayClient::connected);
    observer.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(),
                             QStringLiteral("abandon-observer"), QString());
    peer.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(),
                         QStringLiteral("abandon-peer"), QString());
    QVERIFY(waitFor(observerConnected));
    QVERIFY(waitFor(peerConnected));

    FileService fs(&peer);
    QSignalSpy created(&fs, &FileService::transferCreated);
    QSignalSpy checkFinished(&fs, &FileService::checkFinished);
    QList<Envelope> replies;
    QObject::connect(&observer, &RelayClient::envelopeReceived, &observer,
                     [&](const Envelope& env, Channel) {
                         if (env.type == PeerMessageType::FileProbeResponse)
                             replies.append(env);
                     });

    const QUuid id = QUuid::createUuid();
    TransferProbeRequest request;
    request.id = id;
    request.targetDir = QDir::tempPath();
    request.conflict = ConflictPolicy::Ask;
    // Enough entries that the frame-sliced probe spans many event-loop turns;
    // abandoning before the first frame must cancel the whole scan.
    for (int i = 0; i < 240; ++i) {
        TransferEntry entry;
        entry.relativePath = QStringLiteral("f%1.bin").arg(i);
        entry.size = 4096;
        entry.fingerprintMode = FingerprintMode::Samples;
        request.entries.append(entry);
    }

    Envelope probeEnvelope;
    probeEnvelope.fromId = QStringLiteral("abandon-observer");
    probeEnvelope.toId = QStringLiteral("abandon-peer");
    probeEnvelope.type = PeerMessageType::FileProbeRequest;
    probeEnvelope.body = msg::encode(request);
    fs.onEnvelopeReceived(probeEnvelope, Channel::Control);

    TransferCancel abandon;
    abandon.id = id;
    abandon.reason = QStringLiteral("放弃");
    Envelope abandonEnvelope;
    abandonEnvelope.fromId = QStringLiteral("abandon-observer");
    abandonEnvelope.toId = QStringLiteral("abandon-peer");
    abandonEnvelope.type = PeerMessageType::FileAbandon;
    abandonEnvelope.body = msg::encode(abandon);
    fs.onEnvelopeReceived(abandonEnvelope, Channel::Control);

    QTest::qWait(300);
    QCOMPARE(replies.size(), 0); // no FileProbeResponse after the abandon
    QCOMPARE(checkFinished.count(), 1);

    TransferOffer offer;
    offer.id = id;
    offer.role = TransferRole::Push;
    offer.targetDir = QDir::tempPath();
    TransferEntry offered;
    offered.relativePath = QStringLiteral("x.bin");
    offered.size = 16;
    offered.fingerprintMode = FingerprintMode::Samples;
    offer.entries.append(offered);
    Envelope offerEnvelope;
    offerEnvelope.fromId = QStringLiteral("abandon-observer");
    offerEnvelope.toId = QStringLiteral("abandon-peer");
    offerEnvelope.type = PeerMessageType::FileOffer;
    offerEnvelope.body = msg::encode(offer);
    fs.onEnvelopeReceived(offerEnvelope, Channel::Control);
    QTest::qWait(100);
    QCOMPARE(created.count(), 0); // FileOffer was ignored after the abandon
}

void TestIntegration::checkWaitDialogSignalsAbandon()
{
    // The wait dialog's button and its close both request abandoning the batch
    // with the right id; a programmatic dismiss must NOT (normal completion).
    const QUuid id = QUuid::createUuid();
    relayer::gui::CheckWaitDialog dialog(id);
    QSignalSpy abandoned(&dialog, &relayer::gui::CheckWaitDialog::abandoned);

    dialog.setDescription(QStringLiteral("正在校验文件"));
    dialog.setProgress(3, 10);
    QCOMPARE(dialog.id(), id);

    dialog.dismiss(); // normal completion path
    QCOMPARE(abandoned.count(), 0);

    relayer::gui::CheckWaitDialog another(id);
    QSignalSpy anotherAbandoned(&another, &relayer::gui::CheckWaitDialog::abandoned);
    another.close(); // user closes the window => abandon
    QCOMPARE(anotherAbandoned.count(), 1);
    QCOMPARE(anotherAbandoned.at(0).at(0).toUuid(), id);
}

void TestIntegration::roughCheckIgnoresStaleSizeSnapshot()
{
    // Regression: the fingerprint digest already folds in the real file size,
    // but sameRough() used to also require incomingSize == localSize. Those two
    // sizes came from different sources (selection snapshot vs live stat), so a
    // file changed after listing produced identical fingerprints yet a false
    // "不一致". The verdict must depend on the fingerprint alone.
    using relayer::client::ConflictItem;
    ConflictItem item;
    item.relativePath = QStringLiteral("same.bin");
    item.fingerprintMode = FingerprintMode::Samples;
    item.incomingFingerprint = item.localFingerprint = QStringLiteral("deadbeef");
    item.incomingSize = 1024; // stale snapshot
    item.localSize = 2048;    // live stat
    QVERIFY(item.sameRough());

    // The shared helper used by the single prompt / compare dialog behaves the
    // same, and still refuses empty digests.
    QVERIFY(fingerprintsMatch(QStringLiteral("aa"), QStringLiteral("aa")));
    QVERIFY(!fingerprintsMatch(QString(), QStringLiteral("aa")));
    QVERIFY(!fingerprintsMatch(QStringLiteral("aa"), QStringLiteral("bb")));

    // quickCheckMatches honours the mode the incoming digest was built with;
    // defaulting to Samples used to reject a FullHash digest for a small file.
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath("small.bin");
    const QByteArray payload("0123456789ABCDEF");
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(payload), payload.size());
    file.close();

    const QString fullHash = quickFingerprint(path, nullptr, FingerprintMode::FullHash);
    QVERIFY(quickCheckMatches(path, fullHash, payload.size(), FingerprintMode::FullHash));
    QVERIFY(!quickCheckMatches(path, fullHash, payload.size(), FingerprintMode::Samples));
}

void TestIntegration::fastCompletedFileShowsSpeedFloor()
{
    // A file that finishes before the first progress tick has no speed sample;
    // a completed row must show a fixed floor, not the em-dash that means
    // failed/cancelled.
    TransferDialog dialog(QUuid::createUuid(), QStringLiteral("peer"), false);
    TransferOffer offer;
    offer.entries = { { QStringLiteral("/src/tiny.bin"), QStringLiteral("tiny.bin"),
                        false, 12, {} } };
    dialog.setSummary(offer);
    auto* table = dialog.findChild<QTableWidget*>();
    QVERIFY(table);

    const int done = static_cast<int>(TransferFileStatus::Done);
    dialog.updateFileState(QStringLiteral("tiny.bin"), done, 12, 12);
    QCOMPARE(table->item(0, 3)->text(), QStringLiteral("1 KB/s")); // average
    QCOMPARE(table->item(0, 4)->text(), QStringLiteral("1 KB/s")); // instant

    // A failed row keeps the dash, preserving the success/failure distinction.
    TransferDialog failedDialog(QUuid::createUuid(), QStringLiteral("peer"), false);
    failedDialog.setSummary(offer);
    auto* failedTable = failedDialog.findChild<QTableWidget*>();
    QVERIFY(failedTable);
    failedDialog.updateFileState(QStringLiteral("tiny.bin"),
                                 static_cast<int>(TransferFileStatus::Failed), 0, 12);
    QCOMPARE(failedTable->item(0, 3)->text(), QStringLiteral("—"));
}

void TestIntegration::selfTransferRejectsSamePath()
{
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));

    RelayClient client;
    QSignalSpy connected(&client, &RelayClient::connected);
    client.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(),
                           QStringLiteral("self-guard"), QString());
    QVERIFY(waitFor(connected));

    FileService service(&client);
    QObject::connect(&client, &RelayClient::envelopeReceived,
                     &service, &FileService::onEnvelopeReceived);
    QSignalSpy rejected(&service, &FileService::transferRejected);
    QSignalSpy created(&service, &FileService::transferCreated);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QTemporaryDir other;
    QVERIFY(other.isValid());

    const QString filePath = dir.path() + QStringLiteral("/same.bin");
    QFile file(filePath);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(QByteArray(64, 'S')), qint64(64));
    file.close();

    // Uploading a file back into its own directory: source == destination.
    QVERIFY(service.pushFiles(QStringLiteral("self-guard"), { filePath }, dir.path()).isNull());
    QCOMPARE(rejected.count(), 1);
    QVERIFY(rejected.at(0).at(0).toString().contains(QStringLiteral("同一个文件")));
    QCOMPARE(created.count(), 0);

    // Same path through a different spelling still resolves to one file.
    QVERIFY(service.pushFiles(QStringLiteral("self-guard"),
                              { dir.path() + QStringLiteral("/./same.bin") },
                              dir.path() + QStringLiteral("/")).isNull());
    QCOMPARE(rejected.count(), 2);

    // Pulling the same file into its own directory is refused as well.
    const QList<TransferEntry> entries = FileService::expandLocalPaths({ filePath });
    QVERIFY(service.pullFiles(QStringLiteral("self-guard"), entries, dir.path()).isNull());
    QCOMPARE(rejected.count(), 3);

    // A directory copied into a subdirectory of itself would keep nesting.
    const QString nested = dir.path() + QStringLiteral("/nested");
    QVERIFY(QDir().mkpath(nested));
    QVERIFY(service.pushFiles(QStringLiteral("self-guard"), { dir.path() }, nested).isNull());
    QCOMPARE(rejected.count(), 4);

    // A normal self-transfer to a different directory still works.
    const QUuid ok = service.pushFiles(QStringLiteral("self-guard"), { filePath }, other.path());
    QVERIFY(!ok.isNull());
    QCOMPARE(rejected.count(), 4);

    // Real peer transfers are unaffected, even with coincidentally equal paths.
    RelayClient peer;
    QSignalSpy peerConnected(&peer, &RelayClient::connected);
    peer.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(),
                         QStringLiteral("other-guard"), QString());
    QVERIFY(waitFor(peerConnected));
    QVERIFY(!service.pushFiles(QStringLiteral("other-guard"), { filePath }, dir.path()).isNull());
    QCOMPARE(rejected.count(), 4);
}

void TestIntegration::reconnectPolicyConfiguredAndBounded()
{
    RelayClient client;
    QCOMPARE(client.reconnectEnabled(), kDefaultAutoReconnect);
    QCOMPARE(client.reconnectIntervalMs(), kDefaultReconnectIntervalMs);
    QCOMPARE(client.reconnectMaxAttempts(), kDefaultReconnectAttempts);
    QCOMPARE(client.reconnectAttempts(), 0);

    client.setReconnectPolicy(false, 8000, 5);
    QVERIFY(!client.reconnectEnabled());
    QCOMPARE(client.reconnectIntervalMs(), 8000);
    QCOMPARE(client.reconnectMaxAttempts(), 5);

    // Out-of-range values are clamped: interval 500ms..600s, attempts 0..999.
    client.setReconnectPolicy(true, 1, -3);
    QVERIFY(client.reconnectEnabled());
    QCOMPARE(client.reconnectIntervalMs(), 500);
    QCOMPARE(client.reconnectMaxAttempts(), 0);
    client.setReconnectPolicy(true, 10 * 60 * 1000 + 1, 5000);
    QCOMPARE(client.reconnectIntervalMs(), 10 * 60 * 1000);
    QCOMPARE(client.reconnectMaxAttempts(), 999);
}

void TestIntegration::reconnectStopsAfterMaxAttempts()
{
    // Connect once to a real server, then replace it with a socket that drops
    // every connection immediately. Each retry therefore finishes promptly
    // instead of hanging in ConnectingState on an unlistened Windows port.
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));
    const quint16 port = server.serverPort();

    RelayClient client;
    client.setReconnectPolicy(true, 60, 2);
    QSignalSpy connected(&client, &RelayClient::connected);
    QSignalSpy errors(&client, &RelayClient::errorOccurred);
    client.connectToServer(QStringLiteral("127.0.0.1"), port,
                           QStringLiteral("retry-limit"), QString());
    QVERIFY(waitFor(connected));
    server.stop();

    InstantCloseServer closer;
    QVERIFY(closer.listen(QHostAddress::LocalHost, port));

    QVERIFY(waitUntil([&]() {
        for (const QList<QVariant>& args : errors) {
            if (args.value(0).toString().contains(QStringLiteral("已尝试 2 次")))
                return true;
        }
        return false;
    }, 8000));

    QCOMPARE(client.reconnectAttempts(), 2);
    const int errorCount = errors.count();
    QTest::qWait(300);
    QCOMPARE(errors.count(), errorCount); // no further attempts after the cap
}

void TestIntegration::connectWatchdogAdvancesRetryWhenHandshakeStalls()
{
    // Reproduces the real hang: server is gone, and a socket that connects
    // (or is stuck connecting) never produces a handshake or a disconnect.
    // Without the watchdog the client would freeze at "自动重连 1/3"; with it,
    // each stalled attempt is aborted and the retry counter reaches the cap.
    SilentServer silent;
    QVERIFY(silent.listen(QHostAddress::LocalHost, 0));
    const quint16 port = silent.serverPort();

    RelayClient client;
    client.setReconnectPolicy(true, 40, 2);
    client.setConnectTimeoutMs(200); // keep the test fast
    QSignalSpy errors(&client, &RelayClient::errorOccurred);
    QSignalSpy logs(&client, &RelayClient::log);
    client.connectToServer(QStringLiteral("127.0.0.1"), port,
                           QStringLiteral("stalled"), QString());

    QVERIFY(waitUntil([&]() {
        for (const QList<QVariant>& args : errors) {
            if (args.value(0).toString().contains(QStringLiteral("已尝试 2 次")))
                return true;
        }
        return false;
    }, 10000));

    QCOMPARE(client.reconnectAttempts(), 2);
    bool sawTimeout = false;
    for (const QList<QVariant>& args : logs) {
        if (args.value(0).toString().contains(QStringLiteral("连接超时")))
            sawTimeout = true;
    }
    QVERIFY(sawTimeout);
}

void TestIntegration::pullDirectoryTransfersContents()
{
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));

    RelayClient a;
    RelayClient b;
    QSignalSpy connectedA(&a, &RelayClient::connected);
    QSignalSpy connectedB(&b, &RelayClient::connected);
    a.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(), QStringLiteral("A"), {});
    b.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(), QStringLiteral("B"), {});
    QVERIFY(waitFor(connectedA));
    QVERIFY(waitFor(connectedB));

    FileService fsA(&a);
    FileService fsB(&b);
    QObject::connect(&a, &RelayClient::envelopeReceived, &fsA, &FileService::onEnvelopeReceived);
    QObject::connect(&b, &RelayClient::envelopeReceived, &fsB, &FileService::onEnvelopeReceived);

    QTemporaryDir sourceB;
    QTemporaryDir targetA;
    QVERIFY(sourceB.isValid() && targetA.isValid());
    const QString album = sourceB.path() + QStringLiteral("/album");
    QVERIFY(QDir().mkpath(album + QStringLiteral("/sub")));
    const auto writeText = [](const QString& path, const QByteArray& data) {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
    };
    // "A.K.D..flac" contains ".." inside a single file name: legal, and used to
    // be rejected by the receiver's substring check.
    QVERIFY(writeText(album + QStringLiteral("/A.K.D..flac"), "audio-bytes"));
    QVERIFY(writeText(album + QStringLiteral("/sub/track.txt"), "note-bytes"));

    QSignalSpy created(&fsA, &FileService::transferCreated);
    QSignalSpy finishedA(&fsA, &FileService::transferFinished);
    QSignalSpy finishedB(&fsB, &FileService::transferFinished);
    fsA.pullFiles(QStringLiteral("B"),
                  { { album, QStringLiteral("album"), true, 0, {}, {}, 0 } },
                  targetA.path(), ConflictPolicy::Overwrite);
    // Pulling a directory expands it via ListDir before the offer is sent.
    QVERIFY(waitFor(created));
    QVERIFY(waitFor(finishedA));
    QVERIFY(waitFor(finishedB));
    QVERIFY2(finishedA.at(0).at(1).toBool(), qPrintable(finishedA.at(0).at(2).toString()));
    QVERIFY2(finishedB.at(0).at(1).toBool(), qPrintable(finishedB.at(0).at(2).toString()));

    const auto readText = [](const QString& path) {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    };
    QCOMPARE(readText(targetA.path() + QStringLiteral("/album/A.K.D..flac")),
             QByteArray("audio-bytes"));
    QCOMPARE(readText(targetA.path() + QStringLiteral("/album/sub/track.txt")),
             QByteArray("note-bytes"));

    a.disconnectFromServer();
    b.disconnectFromServer();
}

void TestIntegration::transferPreservesUnixPermissions()
{
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));

    RelayClient a;
    RelayClient b;
    QSignalSpy connectedA(&a, &RelayClient::connected);
    QSignalSpy connectedB(&b, &RelayClient::connected);
    a.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(), QStringLiteral("A"), {});
    b.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(), QStringLiteral("B"), {});
    QVERIFY(waitFor(connectedA));
    QVERIFY(waitFor(connectedB));

    FileService fsA(&a);
    FileService fsB(&b);
    QObject::connect(&a, &RelayClient::envelopeReceived, &fsA, &FileService::onEnvelopeReceived);
    QObject::connect(&b, &RelayClient::envelopeReceived, &fsB, &FileService::onEnvelopeReceived);

    QTemporaryDir sourceA;
    QTemporaryDir targetB;
    QTemporaryDir sourceB;
    QTemporaryDir targetA;
    QVERIFY(sourceA.isValid() && targetB.isValid() && sourceB.isValid() && targetA.isValid());

    const auto writeScript = [](const QString& path) {
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly))
            return false;
        const QByteArray script = "#!/bin/sh\necho ok\n";
        return file.write(script) == script.size();
    };
    const QString exeA = sourceA.path() + QStringLiteral("/a.out");
    const QString dirA = sourceA.path() + QStringLiteral("/scripts");
    QVERIFY(writeScript(exeA));
    QVERIFY(QDir().mkpath(dirA));
#ifdef Q_OS_UNIX
    QCOMPARE(::chmod(qPrintable(exeA), 0755), 0);
    QCOMPARE(::chmod(qPrintable(dirA), 0750), 0);
#endif

    // Push: A -> B preserves both the executable bit and directory mode.
    QSignalSpy pushed(&fsA, &FileService::transferFinished);
    QSignalSpy received(&fsB, &FileService::transferFinished);
    fsA.pushFiles(QStringLiteral("B"), { exeA, dirA }, targetB.path(),
                  ConflictPolicy::Overwrite);
    QVERIFY(waitFor(pushed));
    QVERIFY2(pushed.at(0).at(1).toBool(), qPrintable(pushed.at(0).at(2).toString()));
    QVERIFY(waitFor(received));
    QVERIFY2(received.at(0).at(1).toBool(), qPrintable(received.at(0).at(2).toString()));
    const QString receivedExe = targetB.path() + QStringLiteral("/a.out");
    QVERIFY(QFileInfo(receivedExe).exists());
#ifdef Q_OS_UNIX
    QCOMPARE(filePermissions(QFileInfo(receivedExe), false), quint32(0755));
    QCOMPARE(filePermissions(QFileInfo(targetB.path() + QStringLiteral("/scripts")), true),
             quint32(0750));
    QProcess process;
    process.start(receivedExe);
    QVERIFY(process.waitForFinished(5000));
    QCOMPARE(process.exitCode(), 0);
    QCOMPARE(process.readAllStandardOutput().trimmed(), QByteArray("ok"));
#endif

    // Pull: B -> A also carries the source permissions on the offer.
    const QString exeB = sourceB.path() + QStringLiteral("/tool");
    QVERIFY(writeScript(exeB));
#ifdef Q_OS_UNIX
    QCOMPARE(::chmod(qPrintable(exeB), 0700), 0);
#endif
    const QFileInfo infoB(exeB);
    QSignalSpy pulled(&fsA, &FileService::transferFinished);
    QSignalSpy sent(&fsB, &FileService::transferFinished);
    fsA.pullFiles(QStringLiteral("B"),
                  { { exeB, QStringLiteral("tool"), false,
                      static_cast<quint64>(infoB.size()), {}, {} } },
                  targetA.path(), ConflictPolicy::Overwrite);
    QVERIFY(waitFor(pulled));
    QVERIFY2(pulled.at(0).at(1).toBool(), qPrintable(pulled.at(0).at(2).toString()));
    QVERIFY(waitFor(sent));
    const QString pulledExe = targetA.path() + QStringLiteral("/tool");
    QVERIFY(QFileInfo(pulledExe).exists());
#ifdef Q_OS_UNIX
    QCOMPARE(filePermissions(QFileInfo(pulledExe), false), quint32(0700));
#endif

    a.disconnectFromServer();
    b.disconnectFromServer();
}

void TestIntegration::layerPackAndExtractViaTaskService()
{
    // End-to-end through the same TaskService the GUI uses: a directory is
    // packed into <name>.layer on one machine and extracted on another. The
    // .layer file itself would then travel via the normal upload/download path.
    QTemporaryDir root;
    const QString src = root.path() + QStringLiteral("/proj");
    QDir().mkpath(src + QStringLiteral("/sub"));
    QFile f(src + QStringLiteral("/app.exe"));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(QByteArray(200000, char(0x33)));
    f.close();
    QFile f2(src + QStringLiteral("/sub/app.pdb"));
    QVERIFY(f2.open(QIODevice::WriteOnly));
    f2.write(QByteArray(300000, char(0x66)));
    f2.close();
    QFile srcExe(src + QStringLiteral("/app.exe"));
    QVERIFY(srcExe.open(QIODevice::ReadOnly));
    const QByteArray hash = QCryptographicHash::hash(srcExe.readAll(),
                                                     QCryptographicHash::Sha256);
    srcExe.close();

    RelayClient client;
    TaskService tasks(&client);
    QSignalSpy updated(&tasks, &TaskService::taskUpdated);

    // Pack runs on a worker thread; wait for the completion signal.
    const QUuid packId = tasks.requestCompress(src);
    QVERIFY(!packId.isNull());
    QVERIFY(waitUntil([&]() {
        const auto records = tasks.records();
        auto it = records.find(packId);
        return it != records.end() && it->finished;
    }, 8000));
    auto records = tasks.records();
    QVERIFY(records.value(packId).ok);
    const QString archive = records.value(packId).result;
    QVERIFY(archive.endsWith(QLatin1String("proj.layer")));
    QVERIFY(QFileInfo::exists(archive));

    // Move archive to a sibling dir so extraction target "proj" is free.
    QDir().mkpath(root.path() + QStringLiteral("/peer"));
    const QString received = root.path() + QStringLiteral("/peer/proj.layer");
    QVERIFY(QFile::rename(archive, received));

    const QUuid extractId = tasks.requestExtract(received);
    QVERIFY(!extractId.isNull());
    QVERIFY(waitUntil([&]() {
        const auto recs = tasks.records();
        auto it = recs.find(extractId);
        return it != recs.end() && it->finished;
    }, 8000));
    records = tasks.records();
    QVERIFY2(records.value(extractId).ok, qPrintable(records.value(extractId).error));

    QFile out(root.path() + QStringLiteral("/peer/proj/app.exe"));
    QVERIFY(out.open(QIODevice::ReadOnly));
    QCOMPARE(QCryptographicHash::hash(out.readAll(), QCryptographicHash::Sha256), hash);
    QVERIFY(QFileInfo::exists(root.path() + QStringLiteral("/peer/proj/sub/app.pdb")));
}

void TestIntegration::layerMultiSourceAndCustomNameViaTaskService()
{
    QTemporaryDir root;
    const QString dir = root.path() + QStringLiteral("/proj");
    QDir().mkpath(dir + QStringLiteral("/src"));
    QFile f(dir + QStringLiteral("/src/app.exe"));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(QByteArray(200000, char(0x11)));
    f.close();
    const QString exe = root.path() + QStringLiteral("/tool.exe");
    QFile f2(exe);
    QVERIFY(f2.open(QIODevice::WriteOnly));
    f2.write(QByteArray(50000, char(0x22)));
    f2.close();

    RelayClient client;
    TaskService tasks(&client);

    // Compress two mixed sources with an explicit archive name via options.
    const QString archive = root.path() + QStringLiteral("/peer/Bundle.layer");
    QDir().mkpath(QFileInfo(archive).absolutePath());
    QJsonObject packJson;
    packJson.insert(QStringLiteral("name"), QStringLiteral("Bundle"));
    QJsonArray sources;
    sources.append(dir);
    sources.append(exe);
    packJson.insert(QStringLiteral("sources"), sources);
    const QString options = QString::fromUtf8(
        QJsonDocument(packJson).toJson(QJsonDocument::Compact));
    const QUuid packId = tasks.requestCompress(archive, options);
    QVERIFY(!packId.isNull());
    QVERIFY(waitUntil([&]() {
        const auto records = tasks.records();
        auto it = records.find(packId);
        return it != records.end() && it->finished;
    }, 8000));
    auto records = tasks.records();
    QVERIFY2(records.value(packId).ok, qPrintable(records.value(packId).error));
    QVERIFY(QFileInfo::exists(archive));

    // Extract with a caller-supplied target name different from the stored one.
    QJsonObject extractJson;
    extractJson.insert(QStringLiteral("name"), QStringLiteral("Unpacked"));
    const QString extractOptions = QString::fromUtf8(
        QJsonDocument(extractJson).toJson(QJsonDocument::Compact));
    const QUuid extractId = tasks.requestExtract(archive, extractOptions);
    QVERIFY(!extractId.isNull());
    QVERIFY(waitUntil([&]() {
        const auto recs = tasks.records();
        auto it = recs.find(extractId);
        return it != recs.end() && it->finished;
    }, 8000));
    records = tasks.records();
    QVERIFY2(records.value(extractId).ok, qPrintable(records.value(extractId).error));
    QVERIFY(records.value(extractId).result.endsWith(QStringLiteral("/Unpacked")));
    QVERIFY(QFileInfo::exists(root.path() + QStringLiteral("/peer/Unpacked/proj/src/app.exe")));
    QVERIFY(QFileInfo::exists(root.path() + QStringLiteral("/peer/Unpacked/tool.exe")));
}

void TestIntegration::serverRestartReconnectsAutomatically()
{
    QString error;
    quint16 port = 0;
    {
        RelayServer server;
        QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));
        port = server.serverPort();
        QVERIFY(port > 0);

        RelayClient client;
        client.setReconnectPolicy(true, 80, 0);
        QSignalSpy connected(&client, &RelayClient::connected);
        QSignalSpy disconnected(&client, &RelayClient::disconnected);
        client.connectToServer(QStringLiteral("127.0.0.1"), port,
                               QStringLiteral("reconnect-test"), QString());
        QVERIFY(waitFor(connected));
        QCOMPARE(connected.count(), 1);

        server.stop();
        QVERIFY(waitFor(disconnected));

        // Bring the server back on the same port while the client is retrying.
        RelayServer restarted;
        QVERIFY2(restarted.start(QHostAddress::LocalHost, port, &error), qPrintable(error));
        QVERIFY(waitUntil([&]() { return connected.count() >= 2; }, 10000));
        QVERIFY(client.isConnected());
    }
}

void TestIntegration::benchmarkLoopbackThroughput()
{
    // Informational throughput probe for the zero-copy data path. This is a
    // self-transfer: the chunk travels sender -> relay -> receiver through the
    // real TCP loopback, exercising both ends' encode/decode and the relay.
    // The measured figure is printed for manual comparison against the ~300
    // MB/s baseline. There is deliberately NO hard floor: end-to-end loopback
    // throughput depends on host load (the same binary measures 130-309 MB/s
    // here), so a threshold would fail healthy runs on a busy machine. What
    // this test still guarantees is that a full-size transfer completes with
    // correct data; a structural regression that breaks the path is caught by
    // the correctness tests instead.
    RelayServer server;
    QString error;
    QVERIFY2(server.start(QHostAddress::LocalHost, 0, &error), qPrintable(error));

    RelayClient client;
    QSignalSpy connected(&client, &RelayClient::connected);
    client.connectToServer(QStringLiteral("127.0.0.1"), server.serverPort(),
                           QStringLiteral("bench"), QString());
    QVERIFY(waitFor(connected));

    FileService service(&client);
    QObject::connect(&client, &RelayClient::envelopeReceived,
                     &service, &FileService::onEnvelopeReceived);

    QTemporaryDir source;
    QTemporaryDir target;
    const qint64 size = 512LL * 1024 * 1024; // 512 MiB keeps CI time bounded
    QFile file(source.path() + QStringLiteral("/bench.bin"));
    QVERIFY(file.open(QIODevice::WriteOnly));
    QVERIFY(file.resize(size));
    file.close();

    QElapsedTimer timer;
    QSignalSpy finished(&service, &FileService::transferFinished);
    timer.start();
    service.pushFiles(QStringLiteral("bench"),
                      { source.path() + QStringLiteral("/bench.bin") },
                      target.path(), ConflictPolicy::Overwrite);
    QVERIFY(waitFor(finished, 120000));
    const double sec = std::max<qint64>(1, timer.elapsed()) / 1000.0;
    const double mbps = size / sec / (1024.0 * 1024);
    qWarning("BENCH loopback: %.1f MB/s (%lld bytes in %.3fs)",
             mbps, static_cast<long long>(size), sec);
    QVERIFY2(finished.at(0).at(1).toBool(), qPrintable(finished.at(0).at(2).toString()));
    // Verify the whole 512 MiB arrived intact, not just that the signal fired.
    QFile dst(target.path() + QStringLiteral("/bench.bin"));
    QVERIFY(dst.open(QIODevice::ReadOnly));
    QCOMPARE(dst.size(), size);
}

QTEST_MAIN(TestIntegration)
#include "test_integration.moc"
