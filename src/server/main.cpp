#include "platform.h"
#include "protocol.h"
#include "relay_server.h"

#include <QCoreApplication>
#include <QCommandLineParser>
#include <QDateTime>
#include <QHostAddress>
#include <QTextStream>

#include <csignal>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

using namespace relayer::core;
using namespace relayer::server;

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
} // namespace

int main(int argc, char* argv[])
{
    enableUtf8ConsoleOutput();

    QCoreApplication app(argc, argv);
    g_app = &app;
    QCoreApplication::setApplicationName(QStringLiteral("relayerd"));
    QCoreApplication::setApplicationVersion(applicationVersion());

#ifdef Q_OS_WIN
    SetConsoleCtrlHandler(consoleHandler, TRUE);
#else
    std::signal(SIGINT, signalHandler);
    std::signal(SIGTERM, signalHandler);
#endif

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Relay server for relayer clients"));
    parser.addHelpOption();
    parser.addVersionOption();
    parser.addOption({ QStringLiteral("host"), QStringLiteral("bind address"),
                       QStringLiteral("addr"), QStringLiteral("0.0.0.0") });
    parser.addOption({ QStringLiteral("port"), QStringLiteral("listen port"),
                       QStringLiteral("port"), QString::number(kDefaultPort) });
    parser.addOption({ QStringLiteral("token"), QStringLiteral("shared authentication token"),
                       QStringLiteral("token"), QString() });
    parser.process(app);

    const QString token = parser.value(QStringLiteral("token"));
    if (token.isEmpty()) {
        QTextStream(stderr) << QStringLiteral("error: --token must not be empty\n");
        return 2;
    }

    bool portOk = false;
    const quint16 port = parser.value(QStringLiteral("port")).toUShort(&portOk);
    if (!portOk || port == 0) {
        QTextStream(stderr) << QStringLiteral("error: invalid --port value\n");
        return 2;
    }

    RelayServer server;
    server.setToken(token);
    QObject::connect(&server, &RelayServer::log, [](const QString& message) {
        QTextStream out(stdout);
        out << '[' << QDateTime::currentDateTime().toString(QStringLiteral("hh:mm:ss"))
            << "] " << message << '\n';
        out.flush();
    });
    QObject::connect(&app, &QCoreApplication::aboutToQuit, &server, &RelayServer::stop);

    QString error;
    if (!server.start(QHostAddress(parser.value(QStringLiteral("host"))), port, &error)) {
        QTextStream(stderr) << QStringLiteral("error: %1\n").arg(error);
        return 1;
    }

    return app.exec();
}
