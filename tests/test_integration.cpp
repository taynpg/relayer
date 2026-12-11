#include <QtTest/QtTest>

#include "relay_client.h"
#include "relay_server.h"

#include <QElapsedTimer>
#include <QHostAddress>

using namespace relayer::client;
using namespace relayer::core;
using namespace relayer::server;

class TestIntegration : public QObject
{
    Q_OBJECT

private slots:
    void twoClientsCanRelayOnBothChannels();
    void rejectsWrongToken();
    void peerListUpdatesOnDisconnect();

private:
    static bool waitFor(QSignalSpy& spy, int timeoutMs = 3000)
    {
        QElapsedTimer timer;
        timer.start();
        while (spy.isEmpty() && timer.elapsed() < timeoutMs)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        return !spy.isEmpty();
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
                            QStringLiteral("Alpha"), QStringLiteral("correct-token"));
    clientB.connectToServer(QStringLiteral("127.0.0.1"), port, QStringLiteral("B"),
                            QStringLiteral("Beta"), QStringLiteral("correct-token"));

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
                        QStringLiteral("BAD"), QStringLiteral("Bad"), QStringLiteral("wrong"));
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
    a.connectToServer(QStringLiteral("127.0.0.1"), port, "A", "A", "token");
    b.connectToServer(QStringLiteral("127.0.0.1"), port, "B", "B", "token");
    QVERIFY(waitFor(connectedA));
    QVERIFY(waitFor(connectedB));
    QCOMPARE(a.peers().size(), 2);

    b.disconnectFromServer();
    QTRY_VERIFY_WITH_TIMEOUT(a.peers().size() == 1, 3000);
    QCOMPARE(a.peers().first().id, QStringLiteral("A"));
}

QTEST_MAIN(TestIntegration)
#include "test_integration.moc"
