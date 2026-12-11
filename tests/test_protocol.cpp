#include <QtTest/QtTest>

#include "auth.h"
#include "framecodec.h"
#include "messages.h"
#include "protocol.h"

using namespace relayer::core;

class TestProtocol : public QObject
{
    Q_OBJECT

private slots:
    void frameEncodeDecode();
    void frameRejectsOversizedPayload();
    void decoderHandlesPartialFrames();
    void decoderHandlesTwoFramesInOneChunk();
    void decoderRejectsCorruption();
    void tokenHmacMatchesKnownVector();
    void messageRoundTrips();
    void envelopeKeepsBinaryBody();
};

void TestProtocol::frameEncodeDecode()
{
    Frame frame;
    frame.type = MessageType::S2cDeliver;
    frame.sequence = 0x0102030405060708ULL;
    frame.payload = "hello";
    const QByteArray bytes = encodeFrame(frame);
    QCOMPARE(bytes.size(), kHeaderSize + 5);
    QCOMPARE(static_cast<unsigned char>(bytes.at(0)), 0x52u); // "RLYR"
    QCOMPARE(static_cast<unsigned char>(bytes.at(1)), 0x4Cu);
    QCOMPARE(static_cast<unsigned char>(bytes.at(2)), 0x59u);
    QCOMPARE(static_cast<unsigned char>(bytes.at(3)), 0x52u);

    FrameDecoder decoder;
    decoder.feed(bytes);
    Frame decoded;
    QVERIFY(decoder.next(&decoded));
    QCOMPARE(decoded.type, MessageType::S2cDeliver);
    QCOMPARE(decoded.sequence, frame.sequence);
    QCOMPARE(decoded.payload, frame.payload);
    QVERIFY(!decoder.next(&decoded));
    QVERIFY(!decoder.hasError());
}

void TestProtocol::frameRejectsOversizedPayload()
{
    Frame frame;
    frame.type = MessageType::C2sSend;
    frame.payload = QByteArray(kMaxPayloadSize + 1, 'x');
    QVERIFY(encodeFrame(frame).isEmpty());
}

void TestProtocol::decoderHandlesPartialFrames()
{
    Frame frame;
    frame.type = MessageType::C2sPing;
    frame.sequence = 42;
    frame.payload = "0123456789";
    const QByteArray bytes = encodeFrame(frame);

    FrameDecoder decoder;
    Frame decoded;
    decoder.feed(bytes.left(3));
    QVERIFY(!decoder.next(&decoded));
    decoder.feed(bytes.mid(3, 18));
    QVERIFY(!decoder.next(&decoded));
    decoder.feed(bytes.mid(21));
    QVERIFY(decoder.next(&decoded));
    QCOMPARE(decoded.type, MessageType::C2sPing);
    QCOMPARE(decoded.sequence, quint64(42));
    QCOMPARE(decoded.payload, QByteArray("0123456789"));
}

void TestProtocol::decoderHandlesTwoFramesInOneChunk()
{
    Frame first;
    first.type = MessageType::C2sPing;
    first.sequence = 1;
    Frame second;
    second.type = MessageType::S2cPong;
    second.sequence = 2;
    second.payload = "ok";

    FrameDecoder decoder;
    decoder.feed(encodeFrame(first) + encodeFrame(second));
    Frame decoded;
    QVERIFY(decoder.next(&decoded));
    QCOMPARE(decoded.sequence, quint64(1));
    QVERIFY(decoder.next(&decoded));
    QCOMPARE(decoded.sequence, quint64(2));
    QCOMPARE(decoded.payload, QByteArray("ok"));
    QVERIFY(!decoder.next(&decoded));
}

void TestProtocol::decoderRejectsCorruption()
{
    Frame frame;
    frame.type = MessageType::C2sPing;
    const QByteArray good = encodeFrame(frame);

    QByteArray badMagic = good;
    badMagic[0] = 'X';
    FrameDecoder decoder;
    decoder.feed(badMagic);
    Frame decoded;
    QVERIFY(!decoder.next(&decoded));
    QVERIFY(decoder.hasError());

    QByteArray badVersion = good;
    badVersion[5] = 99;
    FrameDecoder decoder2;
    decoder2.feed(badVersion);
    QVERIFY(!decoder2.next(&decoded));
    QVERIFY(decoder2.hasError());

    Frame oversized;
    oversized.type = MessageType::C2sSend;
    oversized.payload = QByteArray(32, 'x');
    FrameDecoder smallLimit(16);
    smallLimit.feed(encodeFrame(oversized));
    QVERIFY(!smallLimit.next(&decoded));
    QVERIFY(smallLimit.hasError());
    QVERIFY(smallLimit.errorString().contains(QStringLiteral("payload too large")));
}

void TestProtocol::tokenHmacMatchesKnownVector()
{
    // RFC 4231, test case 2 (HMAC-SHA256).
    const QByteArray digest = makeTokenHmac("what do ya want for nothing?", QStringLiteral("Jefe"));
    QCOMPARE(digest.toHex(), QByteArray("5bdcc146bf60754e6a042426089575c7"
                                        "5a003f089d2739839dec58b964ec3843"));
    QVERIFY(constantTimeEquals(digest, digest));
    QVERIFY(!constantTimeEquals(digest, digest.left(31)));
}

void TestProtocol::messageRoundTrips()
{
    Challenge challenge { randomNonce() };
    Challenge decodedChallenge;
    QVERIFY(msg::decode(msg::encode(challenge), &decodedChallenge));
    QCOMPARE(decodedChallenge.nonce, challenge.nonce);

    Register reg;
    reg.channel = Channel::Data;
    reg.id = QStringLiteral("客户端-1");
    reg.name = QStringLiteral("书房 PC");
    reg.clientVersion = applicationVersion();
    reg.capabilities = 7;
    reg.hmac = QByteArray(32, char(0xA5));
    Register decodedReg;
    QVERIFY(msg::decode(msg::encode(reg), &decodedReg));
    QCOMPARE(decodedReg.channel, Channel::Data);
    QCOMPARE(decodedReg.id, reg.id);
    QCOMPARE(decodedReg.name, reg.name);
    QCOMPARE(decodedReg.hmac, reg.hmac);

    RegisterAck ack { true, QString(), applicationVersion() };
    RegisterAck decodedAck;
    QVERIFY(msg::decode(msg::encode(ack), &decodedAck));
    QVERIFY(decodedAck.ok);

    PeerList list;
    list.peers.append({ QStringLiteral("c1"), QStringLiteral("甲"), QStringLiteral("192.168.1.2:51234"), true });
    list.peers.append({ QStringLiteral("c2"), QStringLiteral("乙"), QStringLiteral("192.168.1.3:51235"), false });
    PeerList decodedList;
    QVERIFY(msg::decode(msg::encode(list), &decodedList));
    QCOMPARE(decodedList.peers.size(), 2);
    QCOMPARE(decodedList.peers.at(0).name, QStringLiteral("甲"));
    QVERIFY(decodedList.peers.at(0).hasDataChannel);

    ErrorInfo error { ErrorCode::PeerOffline, QStringLiteral("对方离线"), 99 };
    ErrorInfo decodedError;
    QVERIFY(msg::decode(msg::encode(error), &decodedError));
    QCOMPARE(decodedError.code, ErrorCode::PeerOffline);
    QCOMPARE(decodedError.text, error.text);

    const quint64 stamp = 1234567890ULL;
    quint64 decodedStamp = 0;
    QVERIFY(msg::decodeTimestamp(msg::encodeTimestamp(stamp), &decodedStamp));
    QCOMPARE(decodedStamp, stamp);

    HelloPayload hello { QStringLiteral("书房"), applicationVersion() };
    HelloPayload decodedHello;
    QVERIFY(msg::decode(msg::encode(hello), &decodedHello));
    QCOMPARE(decodedHello.name, hello.name);
}

void TestProtocol::envelopeKeepsBinaryBody()
{
    Envelope envelope;
    envelope.fromId = QStringLiteral("c1");
    envelope.toId = QStringLiteral("c2");
    envelope.type = PeerMessageType::EchoRequest;
    envelope.body = QByteArray::fromHex("000102ff00");

    Envelope decoded;
    QVERIFY(msg::decode(msg::encode(envelope), &decoded));
    QCOMPARE(decoded.fromId, envelope.fromId);
    QCOMPARE(decoded.toId, envelope.toId);
    QCOMPARE(decoded.type, envelope.type);
    QCOMPARE(decoded.body, envelope.body);

    EchoPayload echo { 7, QByteArray::fromHex("000102ff00") };
    EchoPayload decodedEcho;
    QVERIFY(msg::decode(msg::encode(echo), &decodedEcho));
    QCOMPARE(decodedEcho.timestamp, quint64(7));
    QCOMPARE(decodedEcho.data, echo.data);
}

QTEST_MAIN(TestProtocol)
#include "test_protocol.moc"
