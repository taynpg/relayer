#include "file_service.h"
#include "instance_lock.h"
#include "platform.h"
#include "protocol.h"
#include "relay_client.h"
#include "task_service.h"

#include <QCoreApplication>
#include <QCommandLineParser>
#include <QDateTime>
#include <QTextStream>
#include <QUuid>

#include <csignal>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

using namespace relayer::client;
using namespace relayer::core;

namespace {
QCoreApplication* g_app = nullptr;

#ifdef Q_OS_WIN
BOOL WINAPI consoleHandler(DWORD event)
{
    if (event == CTRL_C_EVENT || event == CTRL_CLOSE_EVENT || event == CTRL_BREAK_EVENT) {
        if (g_app)
            QMetaObject::invokeMethod(g_app, &QCoreApplication::quit, Qt::QueuedConnection);
        return TRUE;
    }
    return FALSE;
}
#else
void signalHandler(int)
{
    if (g_app)
        QMetaObject::invokeMethod(g_app, &QCoreApplication::quit, Qt::QueuedConnection);
}
#endif

void printLog(const QString& message)
{
    QTextStream out(stdout);
    out << '[' << QDateTime::currentDateTime().toString(QStringLiteral("hh:mm:ss"))
        << "] " << message << '\n';
    out.flush();
}
} // namespace

int main(int argc, char* argv[])
{
    enableUtf8ConsoleOutput();

    QCoreApplication app(argc, argv);
    g_app = &app;
    QCoreApplication::setApplicationName(QStringLiteral("relayer-cli"));
    QCoreApplication::setApplicationVersion(versionWithRevision());

#ifdef Q_OS_WIN
    SetConsoleCtrlHandler(consoleHandler, TRUE);
#else
    std::signal(SIGINT, signalHandler);
    std::signal(SIGTERM, signalHandler);
#endif

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("Unattended relayer peer: stays online and accepts transfers"));
    parser.addHelpOption();
    parser.addVersionOption();
    parser.addOption({ QStringLiteral("host"), QStringLiteral("relay server host"),
                       QStringLiteral("addr"), QStringLiteral("127.0.0.1") });
    parser.addOption({ QStringLiteral("port"), QStringLiteral("relay server port"),
                       QStringLiteral("port"), QString::number(kDefaultPort) });
    parser.addOption({ QStringLiteral("id"), QStringLiteral("client id"),
                       QStringLiteral("id"),
                       QStringLiteral("cli-") + QUuid::createUuid().toString(QUuid::WithoutBraces).left(8) });
    parser.addOption({ QStringLiteral("token"),
                       QStringLiteral("shared token (only needed when the server enables auth)"),
                       QStringLiteral("token"), QString() });
    parser.addOption({ QStringLiteral("allow-multi-instance"),
                       QStringLiteral("opt out of the one-client-per-device guard "
                                      "(advanced: self-transfer testing)") });
    parser.addOption({ QStringLiteral("no-reconnect"),
                       QStringLiteral("disable auto-reconnect when the server drops") });
    parser.addOption({ QStringLiteral("reconnect-interval"),
                       QStringLiteral("seconds between reconnect attempts (default 3)"),
                       QStringLiteral("sec"), QString::number(kDefaultReconnectIntervalMs / 1000) });
    parser.addOption({ QStringLiteral("reconnect-attempts"),
                       QStringLiteral("give up after N attempts; 0 means retry forever (default 0)"),
                       QStringLiteral("n"), QString::number(kDefaultReconnectAttempts) });
    parser.process(app);

    // Only one file-operating client per user: a second CLI with a different
    // --id would still race the GUI on the same local paths.
    QString lockError;
    std::unique_ptr<QLockFile> instanceLock;
    if (multiInstanceAllowed(argc, argv)) {
        printLog(QStringLiteral("warning: multi-instance guard disabled; concurrent clients "
                                "may operate on the same local files"));
    } else {
        instanceLock = acquireClientLock(&lockError);
        if (!instanceLock) {
            QTextStream(stderr) << QStringLiteral("error: %1\n").arg(lockError);
            return 3;
        }
    }

    const QString token = parser.value(QStringLiteral("token"));
    bool portOk = false;
    const quint16 port = parser.value(QStringLiteral("port")).toUShort(&portOk);
    if (!portOk || port == 0) {
        QTextStream(stderr) << QStringLiteral("error: invalid --port value\n");
        return 2;
    }

    bool intervalOk = false;
    const int reconnectIntervalSec = parser.value(QStringLiteral("reconnect-interval"))
                                         .toInt(&intervalOk);
    if (!intervalOk || reconnectIntervalSec < 1 || reconnectIntervalSec > 600) {
        QTextStream(stderr) << QStringLiteral("error: --reconnect-interval must be 1-600 seconds\n");
        return 2;
    }
    bool attemptsOk = false;
    const int reconnectAttempts = parser.value(QStringLiteral("reconnect-attempts"))
                                      .toInt(&attemptsOk);
    if (!attemptsOk || reconnectAttempts < 0 || reconnectAttempts > 999) {
        QTextStream(stderr) << QStringLiteral("error: --reconnect-attempts must be 0-999 "
                                              "(0 = forever)\n");
        return 2;
    }

    RelayClient client;
    client.setReconnectPolicy(!parser.isSet(QStringLiteral("no-reconnect")),
                              reconnectIntervalSec * 1000, reconnectAttempts);
    FileService fileService(&client);
    // No GUI to answer conflict prompts: keep the CLI unattended.
    fileService.setConflictPolicy(relayer::core::ConflictPolicy::Overwrite);
    TaskService taskService(&client);
    QObject::connect(&client, &RelayClient::log, &printLog);
    QObject::connect(&client, &RelayClient::envelopeReceived,
                     &fileService, &FileService::onEnvelopeReceived);
    QObject::connect(&fileService, &FileService::log, &printLog);
    QObject::connect(&client, &RelayClient::envelopeReceived,
                     &taskService, &TaskService::onEnvelopeReceived);
    QObject::connect(&taskService, &TaskService::log, &printLog);
    QObject::connect(&taskService, &TaskService::taskUpdated,
                     [](const QUuid&, bool ok, const QString& result, quint64 ms) {
                         printLog(QStringLiteral("后台任务 %1（%2 ms）：%3")
                                      .arg(ok ? QStringLiteral("完成") : QStringLiteral("失败"))
                                      .arg(ms).arg(result));
                     });
    QObject::connect(&fileService, &FileService::transferCreated,
                     [](const QUuid& id, const TransferOffer& offer, bool outgoing) {
                         printLog(QStringLiteral("传输任务 %1：%2，%3 个条目，目标 %4")
                                      .arg(id.toString(), outgoing ? QStringLiteral("发起")
                                                                   : QStringLiteral("接收"),
                                           QString::number(offer.entries.size()),
                                           offer.targetDir));
                     });
    QObject::connect(&fileService, &FileService::transferFinished,
                     [](const QUuid& id, bool ok, const QString& error) {
                         printLog(QStringLiteral("传输 %1 %2：%3")
                                      .arg(id.toString(), ok ? QStringLiteral("完成")
                                                             : QStringLiteral("失败"), error));
                     });
    QObject::connect(&fileService, &FileService::remoteListed,
                     [](const QString& peer, const QString& path, bool ok,
                        const QString& error, const QList<FileEntry>&, const QString&) {
                         printLog(QStringLiteral("%1 列目录 %2：%3")
                                      .arg(peer, path, ok ? QStringLiteral("成功") : error));
                     });
    QObject::connect(&client, &RelayClient::errorOccurred, [](const QString& message) {
        QTextStream(stderr) << QStringLiteral("error: %1\n").arg(message);
    });
    QObject::connect(&client, &RelayClient::connected, [&]() {
        printLog(QStringLiteral("online as %1 (%2)")
                     .arg(client.clientId(), client.serverAddress()));
        printLog(QStringLiteral("type 'help' is reserved for a future release"));
    });
    QObject::connect(&client, &RelayClient::peerListChanged, [](const QList<PeerInfo>& peers) {
        printLog(QStringLiteral("online peers: %1").arg(peers.size()));
        for (const PeerInfo& peer : peers)
            printLog(QStringLiteral("  %1 | %2 | data=%3")
                         .arg(peer.id, peer.address,
                              peer.hasDataChannel ? QStringLiteral("yes") : QStringLiteral("no")));
    });
    QObject::connect(&client, &RelayClient::envelopeReceived,
                     [&client](const Envelope& envelope, Channel channel) {
                         // Chunk data and its ACK are high-frequency flow-control
                         // traffic; printing every frame only floods the console.
                         if (envelope.type != PeerMessageType::FileData
                             && envelope.type != PeerMessageType::FileAck) {
                             printLog(QStringLiteral("from %1 via %2: %3 (%4 bytes)")
                                          .arg(envelope.fromId, typeName(channel),
                                               typeName(envelope.type),
                                               QString::number(envelope.body.size())));
                         }
                         // Answer link probes so a GUI client can test both links.
                         if (envelope.type == PeerMessageType::EchoRequest) {
                             EchoPayload payload;
                             if (msg::decode(envelope.body, &payload))
                                 client.sendTo(envelope.fromId, PeerMessageType::EchoResponse,
                                               msg::encode(payload), channel);
                         }
                     });
    QObject::connect(&app, &QCoreApplication::aboutToQuit, &client,
                     &RelayClient::disconnectFromServer);

    client.connectToServer(parser.value(QStringLiteral("host")), port,
                           parser.value(QStringLiteral("id")), token);
    printLog(QStringLiteral("relayer-cli %1 started (Ctrl+C to quit)")
                 .arg(versionWithRevision()));
    printLog(QStringLiteral("protocol: FILE_PROBE_REQ/RESP supported (peer types 26/27)"));
    return app.exec();
}
