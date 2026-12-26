#include <QtTest/QtTest>

#include "auth.h"
#include "client_id.h"
#include "config_path.h"
#include "framecodec.h"
#include "instance_lock.h"
#include "messages.h"
#include "path_util.h"
#include "protocol.h"
#include "quick_check.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>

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
    void fileMessagesRoundTrip();
    void transferProbeRoundTrip();
    void transferAckRoundTrip();
    void adaptiveWindowGrowsAndShrinks();
    void taskMessagesRoundTrip();
    void generatedClientIdIsValid();
    void mappingPathsResolveName();
    void transferRelativePathSafety();
    void commonParentDirGroupsDestinations();
    void quickFingerprintBasics();
    void quickFingerprintSamplesWholeFile();
    void fingerprintModeBoundaryAndFullHash();
    void transferEntryKeepsFingerprintMode();
    void configPathIsUnderHome();
    void mappingFilePathIsSiblingOfIni();
    void applicationVersionMatchesProject();
    void buildVersionIncludesCommit();
    void multiInstanceOptOutIsExplicit();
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
    Challenge challenge;
    challenge.nonce = randomNonce();
    challenge.authRequired = true;
    Challenge decodedChallenge;
    QVERIFY(msg::decode(msg::encode(challenge), &decodedChallenge));
    QCOMPARE(decodedChallenge.nonce, challenge.nonce);
    QVERIFY(decodedChallenge.authRequired);

    Register reg;
    reg.channel = Channel::Data;
    reg.id = QStringLiteral("客户端-1");
    reg.clientVersion = applicationVersion();
    reg.capabilities = 7;
    reg.hmac = QByteArray(32, char(0xA5));
    Register decodedReg;
    QVERIFY(msg::decode(msg::encode(reg), &decodedReg));
    QCOMPARE(decodedReg.channel, Channel::Data);
    QCOMPARE(decodedReg.id, reg.id);
    QCOMPARE(decodedReg.hmac, reg.hmac);

    RegisterAck ack { true, QString(), applicationVersion() };
    RegisterAck decodedAck;
    QVERIFY(msg::decode(msg::encode(ack), &decodedAck));
    QVERIFY(decodedAck.ok);

    PeerList list;
    list.peers.append({ QStringLiteral("c1"), QStringLiteral("192.168.1.2:51234"), true });
    list.peers.append({ QStringLiteral("c2"), QStringLiteral("192.168.1.3:51235"), false });
    PeerList decodedList;
    QVERIFY(msg::decode(msg::encode(list), &decodedList));
    QCOMPARE(decodedList.peers.size(), 2);
    QCOMPARE(decodedList.peers.at(0).id, QStringLiteral("c1"));
    QCOMPARE(decodedList.peers.at(0).address, QStringLiteral("192.168.1.2:51234"));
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

void TestProtocol::fileMessagesRoundTrip()
{
    ListDirRequest listReq { QStringLiteral("/tmp/中文 目录"), QStringLiteral("*.txt") };
    ListDirRequest decodedListReq;
    QVERIFY(msg::decode(msg::encode(listReq), &decodedListReq));
    QCOMPARE(decodedListReq.path, listReq.path);
    QCOMPARE(decodedListReq.filter, listReq.filter);

    FileEntry file { QStringLiteral("报告.txt"), false, 12345, 1700000000000LL, 0751u };
    FileEntry dir { QStringLiteral("子目录"), true, 0, 1700000000001LL, 0755u };
    ListDirResponse listResp { true, {}, listReq.path, { file, dir }, QStringLiteral("C:/Users/test") };
    ListDirResponse decodedListResp;
    QVERIFY(msg::decode(msg::encode(listResp), &decodedListResp));
    QCOMPARE(decodedListResp.resolvedPath, listResp.resolvedPath);
    QCOMPARE(decodedListResp.entries.size(), 2);
    QCOMPARE(decodedListResp.entries.at(0).name, file.name);
    QCOMPARE(decodedListResp.entries.at(0).size, quint64(12345));
    QCOMPARE(decodedListResp.entries.at(0).permissions, quint32(0751));
    QVERIFY(decodedListResp.entries.at(1).isDir);
    QCOMPARE(decodedListResp.entries.at(1).permissions, quint32(0755));
    // Older peers omit the trailing permission field; decode stays lenient.
    QByteArray oldEntry = msg::encode(file);
    oldEntry.chop(4);
    FileEntry legacyFile;
    QVERIFY(msg::decode(oldEntry, &legacyFile));
    QCOMPARE(legacyFile.permissions, quint32(0));

    PathRequest mkdirReq { QStringLiteral("/tmp/new") };
    PathRequest decodedPathReq;
    QVERIFY(msg::decode(msg::encode(mkdirReq), &decodedPathReq));
    QCOMPARE(decodedPathReq.path, mkdirReq.path);

    PathResponse pathResp { false, QStringLiteral("already exists"), mkdirReq.path };
    PathResponse decodedPathResp;
    QVERIFY(msg::decode(msg::encode(pathResp), &decodedPathResp));
    QCOMPARE(decodedPathResp.error, pathResp.error);

    RenameRequest renameReq { QStringLiteral("/a"), QStringLiteral("/b") };
    RenameRequest decodedRename;
    QVERIFY(msg::decode(msg::encode(renameReq), &decodedRename));
    QCOMPARE(decodedRename.to, renameReq.to);

    FileInfoResponse infoResp { true, {}, file.name, file };
    FileInfoResponse decodedInfo;
    QVERIFY(msg::decode(msg::encode(infoResp), &decodedInfo));
    QCOMPARE(decodedInfo.entry.modifiedMs, file.modifiedMs);

    RootsResponse rootsResp { { QStringLiteral("C:/Users/test"), QStringLiteral("C:/"),
                                QStringLiteral("D:/") } };
    RootsResponse decodedRoots;
    QVERIFY(msg::decode(msg::encode(rootsResp), &decodedRoots));
    QCOMPARE(decodedRoots.roots, rootsResp.roots);

    TransferOffer offer;
    offer.id = QUuid::createUuid();
    offer.role = TransferRole::Pull;
    offer.targetDir = QStringLiteral("D:/downloads");
    offer.conflict = ConflictPolicy::Rename;
    offer.entries.append({ QStringLiteral("/remote/a.bin"), QStringLiteral("a.bin"),
                           false, 99, {}, {}, 0755u });
    offer.resolutions.append({ QStringLiteral("a.bin"), TransferAction::Send,
                               QStringLiteral("a_1.bin") });
    offer.resolutions.append({ QStringLiteral("b.bin"), TransferAction::Skip, QString() });
    TransferOffer decodedOffer;
    QVERIFY(msg::decode(msg::encode(offer), &decodedOffer));
    QCOMPARE(decodedOffer.id, offer.id);
    QCOMPARE(decodedOffer.role, TransferRole::Pull);
    QCOMPARE(decodedOffer.targetDir, offer.targetDir);
    QCOMPARE(decodedOffer.entries.at(0).relativePath, QStringLiteral("a.bin"));
    QCOMPARE(decodedOffer.entries.at(0).permissions, quint32(0755));
    QCOMPARE(decodedOffer.resolutions.size(), 2);
    QCOMPARE(decodedOffer.resolutions.at(0).action, TransferAction::Send);
    QCOMPARE(decodedOffer.resolutions.at(0).targetName, QStringLiteral("a_1.bin"));
    QCOMPARE(decodedOffer.resolutions.at(1).action, TransferAction::Skip);

    TransferAccept accept { offer.id, true, {}, ConflictPolicy::Overwrite,
                            { { QStringLiteral("a.bin"), TransferAction::Skip, QString() } } };
    TransferAccept decodedAccept;
    QVERIFY(msg::decode(msg::encode(accept), &decodedAccept));
    QVERIFY(decodedAccept.accepted);
    QCOMPARE(decodedAccept.conflict, ConflictPolicy::Overwrite);
    QCOMPARE(decodedAccept.resolutions.size(), 1);
    QCOMPARE(decodedAccept.resolutions.at(0).action, TransferAction::Skip);

    TransferData data { offer.id, QStringLiteral("a.bin"), 4096, 8192,
                        QByteArray::fromHex("000102ff00"), 17 };
    TransferData decodedData;
    QVERIFY(msg::decode(msg::encode(data), &decodedData));
    QCOMPARE(decodedData.id, offer.id);
    QCOMPARE(decodedData.offset, quint64(4096));
    QCOMPARE(decodedData.data, data.data);
    QCOMPARE(decodedData.sequence, quint64(17));

    TransferEnd end { offer.id, false, QStringLiteral("cancelled"), 4096 };
    TransferEnd decodedEnd;
    QVERIFY(msg::decode(msg::encode(end), &decodedEnd));
    QCOMPARE(decodedEnd.error, end.error);

    TransferCancel cancel { offer.id, QStringLiteral("user cancelled") };
    TransferCancel decodedCancel;
    QVERIFY(msg::decode(msg::encode(cancel), &decodedCancel));
    QCOMPARE(decodedCancel.reason, cancel.reason);
}

void TestProtocol::transferProbeRoundTrip()
{
    const QUuid id = QUuid::createUuid();
    TransferProbeRequest request { id, QStringLiteral("D:/downloads"),
                                   ConflictPolicy::Rename,
                                   { { QStringLiteral("remote/a.bin"),
                                       QStringLiteral("a.bin"), false, 99, {} } } };
    TransferProbeRequest decodedRequest;
    QVERIFY(msg::decode(msg::encode(request), &decodedRequest));
    QCOMPARE(decodedRequest.id, id);
    QCOMPARE(decodedRequest.conflict, ConflictPolicy::Rename);
    QCOMPARE(decodedRequest.entries.size(), 1);
    QCOMPARE(decodedRequest.entries.at(0).relativePath, QStringLiteral("a.bin"));

    TransferProbeResponse response {
        id, QStringLiteral("D:/downloads"), true, {},
        { { QStringLiteral("a.bin"), true, 123,
            QStringLiteral("fingerprint"), QStringLiteral("a_1.bin") } }
    };
    TransferProbeResponse decodedResponse;
    QVERIFY(msg::decode(msg::encode(response), &decodedResponse));
    QVERIFY(decodedResponse.ok);
    QCOMPARE(decodedResponse.entries.at(0).size, quint64(123));
    QCOMPARE(decodedResponse.entries.at(0).fingerprint, QStringLiteral("fingerprint"));
    QCOMPARE(decodedResponse.entries.at(0).targetName, QStringLiteral("a_1.bin"));

    // Unknown peer types must be logged with their number so an old client
    // receiving a newer message shows UNKNOWN(26), not a misleading INVALID.
    QCOMPARE(typeName(PeerMessageType::FileProbeRequest), QStringLiteral("FILE_PROBE_REQ"));
    QCOMPARE(typeName(PeerMessageType::FileProbeResponse), QStringLiteral("FILE_PROBE_RESP"));
    QCOMPARE(typeName(static_cast<PeerMessageType>(98)), QStringLiteral("UNKNOWN(98)"));
}

void TestProtocol::transferAckRoundTrip()
{
    const QUuid id = QUuid::createUuid();
    TransferAck ack { id, 12345 };
    TransferAck decoded;
    QVERIFY(msg::decode(msg::encode(ack), &decoded));
    QCOMPARE(decoded.id, id);
    QCOMPARE(decoded.ackedSequence, quint64(12345));

    // Flow-control constants must describe a bounded window of whole chunks,
    // with enough slack for a slow receiver and a generous ack timeout.
    QVERIFY(kMinTransferWindowChunks > 0);
    QVERIFY(kMaxTransferWindowChunks >= kMinTransferWindowChunks);
    // A small window must still span at least one full ack batch, otherwise
    // the receiver never reaches a boundary and the transfer deadlocks.
    QVERIFY(kAckEveryChunks > 0 && kAckEveryChunks <= kMinTransferWindowChunks);
    // Max in-flight bytes stay below the relay's per-socket backstop; the
    // ceiling (32 MiB) was measured to saturate loopback without stalling.
    QCOMPARE(kMaxTransferWindowChunks * kChunkSize, 32 * 1024 * 1024);
    QVERIFY(static_cast<quint64>(kMaxTransferWindowChunks) * kChunkSize < 160ULL * 1024 * 1024);
    QVERIFY(kWindowGrowStepChunks > 0);
    QVERIFY(kWindowGrowMaxRttMs < kWindowShrinkMinRttMs);
    QVERIFY(kAckTimeoutMs >= 60'000);
    QVERIFY(kProbeTimeoutMs > 0 && kProbeTimeoutMs < kAckTimeoutMs);
}

void TestProtocol::adaptiveWindowGrowsAndShrinks()
{
    // Fast acks grow additively and clamp at the ceiling.
    QCOMPARE(nextAdaptiveWindow(2, 10), 2 + kWindowGrowStepChunks);
    QCOMPARE(nextAdaptiveWindow(kMaxTransferWindowChunks - 1, 0),
             kMaxTransferWindowChunks);
    QCOMPARE(nextAdaptiveWindow(kMaxTransferWindowChunks, 1), kMaxTransferWindowChunks);

    // Slow acks shrink multiplicatively and clamp at the floor.
    QCOMPARE(nextAdaptiveWindow(32, kWindowShrinkMinRttMs + 1), 16);
    QCOMPARE(nextAdaptiveWindow(kMinTransferWindowChunks, 5000),
             kMinTransferWindowChunks);

    // Hysteresis band and unknown RTT hold the current window steady.
    QCOMPARE(nextAdaptiveWindow(20, kWindowGrowMaxRttMs + 1), 20);
    QCOMPARE(nextAdaptiveWindow(20, kWindowShrinkMinRttMs), 20);
    QCOMPARE(nextAdaptiveWindow(20, -1), 20);
}

void TestProtocol::taskMessagesRoundTrip()
{
    TaskRequest request;
    request.id = QUuid::createUuid();
    request.kind = TaskKind::Sha256;
    request.path = QStringLiteral("D:/data/report.txt");
    request.options = QStringLiteral("{}");
    TaskRequest decodedRequest;
    QVERIFY(msg::decode(msg::encode(request), &decodedRequest));
    QCOMPARE(decodedRequest.id, request.id);
    QCOMPARE(decodedRequest.kind, TaskKind::Sha256);
    QCOMPARE(decodedRequest.path, request.path);
    QCOMPARE(decodedRequest.options, request.options);

    // Rough-check comparison carries the initiator's FingerprintMode, never
    // a threshold, so both ends hash the same way across size boundaries.
    TaskRequest quick = request;
    quick.kind = TaskKind::QuickCheck;
    quick.options = QString::number(static_cast<int>(FingerprintMode::FullHash));
    TaskRequest decodedQuick;
    QVERIFY(msg::decode(msg::encode(quick), &decodedQuick));
    QCOMPARE(decodedQuick.kind, TaskKind::QuickCheck);
    QCOMPARE(decodedQuick.options, quick.options);

    // .layer pack / extract task kinds round-trip through the same codec.
    TaskRequest pack = request;
    pack.kind = TaskKind::CompressDir;
    TaskRequest decodedPack;
    QVERIFY(msg::decode(msg::encode(pack), &decodedPack));
    QCOMPARE(decodedPack.kind, TaskKind::CompressDir);
    TaskRequest extract = request;
    extract.kind = TaskKind::ExtractLayer;
    TaskRequest decodedExtract;
    QVERIFY(msg::decode(msg::encode(extract), &decodedExtract));
    QCOMPARE(decodedExtract.kind, TaskKind::ExtractLayer);

    TaskResponse response { request.id, true, {}, QByteArray("aabbcc"), 321 };
    TaskResponse decodedResponse;
    QVERIFY(msg::decode(msg::encode(response), &decodedResponse));
    QCOMPARE(decodedResponse.id, request.id);
    QVERIFY(decodedResponse.ok);
    QCOMPARE(decodedResponse.result, response.result);
    QCOMPARE(decodedResponse.elapsedMs, quint64(321));

    TaskResponse failure { request.id, false, QStringLiteral("path missing"), {}, 5 };
    TaskResponse decodedFailure;
    QVERIFY(msg::decode(msg::encode(failure), &decodedFailure));
    QCOMPARE(decodedFailure.error, failure.error);
    QVERIFY(!decodedFailure.ok);

    // Unknown task kinds must be rejected rather than executed.
    QByteArray bad = msg::encode(request);
    bad[16] = static_cast<char>(99); // QUuid is 16 bytes on the wire; kind follows
    TaskRequest rejected;
    QVERIFY(!msg::decode(bad, &rejected));
}

void TestProtocol::generatedClientIdIsValid()
{
    QSet<QString> seen;
    for (int i = 0; i < 200; ++i) {
        const QString id = generateRandomClientId();
        QVERIFY(!id.isEmpty());
        QVERIFY(!id.contains(QLatin1Char(' ')));
        QVERIFY(id.toUtf8().size() <= static_cast<qsizetype>(kMaxStringBytes));
        seen.insert(id);
    }
    QVERIFY(seen.size() > 1);
}

void TestProtocol::mappingPathsResolveName()
{
    using namespace relayer::core;
    QCOMPARE(fileNamePart(QStringLiteral("D:/data/report.txt")),
             QStringLiteral("report.txt"));
    QCOMPARE(parentPathPart(QStringLiteral("D:/data/report.txt")),
             QStringLiteral("D:/data"));
    // Files directly under a root keep the root separator.
    QCOMPARE(parentPathPart(QStringLiteral("D:/xx.txt")),
             QStringLiteral("D:/"));
    QCOMPARE(parentPathPart(QStringLiteral("D:\\xx.txt")),
             QStringLiteral("D:\\"));
    QCOMPARE(parentPathPart(QStringLiteral("/xx.txt")),
             QStringLiteral("/"));
    // Roots have no parent: "上一级" must stay on D:/ or /, never jump to
    // another drive or to the home directory.
    QVERIFY(isRootPath(QStringLiteral("D:/")));
    QVERIFY(isRootPath(QStringLiteral("D:\\")));
    QVERIFY(isRootPath(QStringLiteral("D:")));
    QVERIFY(isRootPath(QStringLiteral("/")));
    QVERIFY(isRootPath(QStringLiteral("//server/share")));
    QVERIFY(!isRootPath(QStringLiteral("D:/Users")));
    QVERIFY(!isRootPath(QStringLiteral("/home")));
    QVERIFY(!isRootPath(QStringLiteral("//server/share/dir")));
    QCOMPARE(joinPath(QStringLiteral("D:/data/"), QStringLiteral("report.txt")),
             QStringLiteral("D:/data/report.txt"));

    // 目录列 + 文件名列：传输时必须拼出完整路径。
    QCOMPARE(resolvePathWithName(QStringLiteral("D:/out"), QStringLiteral("report.txt")),
             QStringLiteral("D:/out/report.txt"));
    QCOMPARE(pathDirectory(QStringLiteral("D:/out"), QStringLiteral("report.txt")),
             QStringLiteral("D:/out"));

    // 历史配置里目录列已是完整路径，不能重复拼接文件名。
    QCOMPARE(resolvePathWithName(QStringLiteral("D:/out/report.txt"),
                                 QStringLiteral("report.txt")),
             QStringLiteral("D:/out/report.txt"));
    QCOMPARE(pathDirectory(QStringLiteral("D:/out/report.txt"),
                           QStringLiteral("report.txt")),
             QStringLiteral("D:/out"));

    // 目录行：名字与路径末段一致，同样不重复拼接。
    QCOMPARE(resolvePathWithName(QStringLiteral("/srv/my.dir"), QStringLiteral("my.dir")),
             QStringLiteral("/srv/my.dir"));
    QCOMPARE(pathDirectory(QStringLiteral("/srv/my.dir"), QStringLiteral("my.dir")),
             QStringLiteral("/srv"));
}

void TestProtocol::transferRelativePathSafety()
{
    // Consecutive dots inside a name are legal; only "." / ".." segments are
    // path traversal. A substring check used to reject "A.K.D..flac".
    QVERIFY(isSafeTransferRelativePath(QStringLiteral("A.K.D..flac")));
    QVERIFY(isSafeTransferRelativePath(QStringLiteral("dir/A.K.D..flac")));
    QVERIFY(isSafeTransferRelativePath(QStringLiteral("dir..name/file.")));
    QVERIFY(isSafeTransferRelativePath(QStringLiteral(".hidden")));

    QVERIFY(!isSafeTransferRelativePath(QStringLiteral("")));
    QVERIFY(!isSafeTransferRelativePath(QStringLiteral("../evil")));
    QVERIFY(!isSafeTransferRelativePath(QStringLiteral("dir/../evil")));
    QVERIFY(!isSafeTransferRelativePath(QStringLiteral("dir\\..\\evil")));
    QVERIFY(!isSafeTransferRelativePath(QStringLiteral("dir/./evil")));
    QVERIFY(!isSafeTransferRelativePath(QStringLiteral("/abs/file")));
}

void TestProtocol::commonParentDirGroupsDestinations()
{
    using namespace relayer::core;
    // Distinct sub-directories share a parent: one offer can carry both by
    // prefixing each entry's relative path with its sub-directory.
    QCOMPARE(commonParentDir({ QStringLiteral("D:/music"), QStringLiteral("D:/video") }),
             QStringLiteral("D:/"));
    QCOMPARE(commonParentDir({ QStringLiteral("/srv/a"), QStringLiteral("/srv/b") }),
             QStringLiteral("/srv"));
    QCOMPARE(commonParentDir({ QStringLiteral("D:/a/x"), QStringLiteral("D:/a/y") }),
             QStringLiteral("D:/a"));
    // Do not cut through a component name.
    QCOMPARE(commonParentDir({ QStringLiteral("D:/a"), QStringLiteral("D:/ab") }),
             QStringLiteral("D:/"));
    // Different drives / no shared root cannot be merged.
    QCOMPARE(commonParentDir({ QStringLiteral("C:/x"), QStringLiteral("D:/y") }),
             QString());
    QVERIFY(commonParentDir({}).isEmpty());
    // One destination keeps its own directory.
    QCOMPARE(commonParentDir({ QStringLiteral("D:/only") }),
             QStringLiteral("D:/only"));
}

void TestProtocol::quickFingerprintBasics()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString a = dir.filePath("a.bin");
    const QString b = dir.filePath("b.bin");
    const QString c = dir.filePath("c.bin");
    auto writeFile = [](const QString& path, const QByteArray& data) {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
    };
    const QByteArray payload("0123456789ABCDEF");
    QVERIFY(writeFile(a, payload));
    QVERIFY(writeFile(b, payload));
    QVERIFY(writeFile(c, "different content"));

    using namespace relayer::core;
    const QString fingerprint = quickFingerprint(a);
    QVERIFY(!fingerprint.isEmpty());
    QCOMPARE(fingerprint, quickFingerprint(b));
    QVERIFY(fingerprint != quickFingerprint(c));
    QVERIFY(quickFingerprint(dir.filePath("missing.bin")).isEmpty());
    QVERIFY(quickCheckMatches(a, quickFingerprint(b), payload.size()));
    // Wrong size is treated as "not the same", never assumed equal.
    QVERIFY(!quickCheckMatches(a, quickFingerprint(b), payload.size() - 1));

    TransferEntry entry { a, QStringLiteral("a.bin"), false,
                          static_cast<quint64>(payload.size()), fingerprint };
    TransferEntry decoded;
    QVERIFY(msg::decode(msg::encode(entry), &decoded));
    QCOMPARE(decoded.fingerprint, fingerprint);
}

void TestProtocol::quickFingerprintSamplesWholeFile()
{
    // Sampling constants are part of the UI description and the fingerprint
    // algorithm; guard them so a silent change cannot desync the two.
    QCOMPARE(kQuickSampleCount, 10);
    QCOMPARE(kQuickSampleBlockSize, 4 * 1024);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString a = dir.filePath("a.bin");
    const QString b = dir.filePath("b.bin");
    const QString c = dir.filePath("c.bin");
    const QString d = dir.filePath("d.bin");
    auto writeFile = [](const QString& path, const QByteArray& data) {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
    };
    // 1 MiB: every copy shares the first 64 KiB, which the old head-only
    // fingerprint could not distinguish.
    const QByteArray payload(1024 * 1024, 'A');
    QVERIFY(writeFile(a, payload));

    QByteArray tailChanged = payload;
    tailChanged[tailChanged.size() - 1] = 'B'; // last byte: inside the final sample block
    QVERIFY(writeFile(b, tailChanged));

    QByteArray middleChanged = payload;
    const qsizetype middleOffset =
            static_cast<qsizetype>((static_cast<quint64>(payload.size())
                                    - kQuickSampleBlockSize)
                                   * 4 / 9)
            + 16; // inside a middle sample block
    middleChanged[middleOffset] = 'C';
    QVERIFY(writeFile(c, middleChanged));

    QVERIFY(writeFile(d, payload)); // identical copy

    const QString fa = quickFingerprint(a);
    QVERIFY(!fa.isEmpty());
    QCOMPARE(fa, quickFingerprint(d));  // identical content -> identical fingerprint
    QVERIFY(fa != quickFingerprint(b)); // tail-only difference is now detected
    QVERIFY(fa != quickFingerprint(c)); // middle-only difference is now detected

    quint64 size = 0;
    const QString fb = quickFingerprint(b, &size);
    QCOMPARE(size, static_cast<quint64>(payload.size()));
    QVERIFY(!quickCheckMatches(a, fb, size)); // same size, different sampled bytes
}

void TestProtocol::fingerprintModeBoundaryAndFullHash()
{
    // Threshold is inclusive for FullHash; 0 disables full hashing entirely.
    QCOMPARE(fingerprintModeForSize(0, 512), FingerprintMode::FullHash);
    QCOMPARE(fingerprintModeForSize(512, 512), FingerprintMode::FullHash);
    QCOMPARE(fingerprintModeForSize(513, 512), FingerprintMode::Samples);
    QCOMPARE(fingerprintModeForSize(1, 0), FingerprintMode::Samples);
    QCOMPARE(fingerprintModeForSize(0, 0), FingerprintMode::Samples);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString a = dir.filePath("a.bin");
    const QString b = dir.filePath("b.bin");
    auto writeFile = [](const QString& path, const QByteArray& data) {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
    };
    QByteArray payload(64 * 1024, 'A');
    QVERIFY(writeFile(a, payload));
    // A single byte changed in the very last position: distributed sampling
    // can miss it, but full hashing must always catch it.
    payload[payload.size() - 1] = 'B';
    QVERIFY(writeFile(b, payload));
    QVERIFY(quickFingerprint(a, nullptr, FingerprintMode::FullHash)
            != quickFingerprint(b, nullptr, FingerprintMode::FullHash));
    // Same content hashes identical; output stays a 64-char hex digest.
    const QString hash = quickFingerprint(a, nullptr, FingerprintMode::FullHash);
    QCOMPARE(hash.length(), 64);
    QCOMPARE(quickFingerprint(a, nullptr, FingerprintMode::FullHash), hash);
}

void TestProtocol::transferEntryKeepsFingerprintMode()
{
    TransferEntry entry { QStringLiteral("/src/a.bin"), QStringLiteral("a.bin"), false,
                          256, QStringLiteral("deadbeef"), FingerprintMode::FullHash };
    TransferEntry decoded;
    QVERIFY(msg::decode(msg::encode(entry), &decoded));
    QCOMPARE(decoded.fingerprintMode, FingerprintMode::FullHash);
    QCOMPARE(decoded.fingerprint, QStringLiteral("deadbeef"));

    // Default (sampling) survives a round trip and an unknown mode falls back
    // to sampling rather than corrupting the entry.
    TransferEntry sampled { QStringLiteral("/src/b.bin"), QStringLiteral("b.bin"), false,
                            4096, QStringLiteral("abc") };
    TransferEntry out;
    QVERIFY(msg::decode(msg::encode(sampled), &out));
    QCOMPARE(out.fingerprintMode, FingerprintMode::Samples);
}

void TestProtocol::configPathIsUnderHome()
{
    const QString path = configFilePath();
    QVERIFY(path.endsWith(QStringLiteral("/.config/relayer/relayer.ini")));
    const QFileInfo info(path);
    QCOMPARE(info.fileName(), QStringLiteral("relayer.ini"));
    // configFilePath() creates the parent directory on demand.
    QVERIFY(QDir(info.absolutePath()).exists());
    QVERIFY(!QFileInfo(path).isBundle());
}

void TestProtocol::mappingFilePathIsSiblingOfIni()
{
    const QString ini = configFilePath();
    const QString mapping = mappingFilePath();
    QCOMPARE(QFileInfo(mapping).absolutePath(), QFileInfo(ini).absolutePath());
    QCOMPARE(QFileInfo(mapping).fileName(), QStringLiteral("mappings.json"));
    QVERIFY(mapping != ini + QStringLiteral("/mappings.json"));
}

void TestProtocol::applicationVersionMatchesProject()
{
    // Wire messages keep the semantic version so it must track
    // project(VERSION) instead of a hard-coded release number.
    QCOMPARE(applicationVersion(), QStringLiteral(RELAYER_VERSION));
}

void TestProtocol::buildVersionIncludesCommit()
{
    // Human-facing title/banner appends the short commit embedded by CMake.
    QVERIFY(!buildRevision().isEmpty());
    QCOMPARE(versionWithRevision(),
             QStringLiteral("%1 %2").arg(applicationVersion(), buildRevision()));
}

void TestProtocol::multiInstanceOptOutIsExplicit()
{
    char arg0[] = "relayer";
    char arg1[] = "--allow-multi-instance";
    char* withFlag[] = { arg0, arg1 };
    char* withoutFlag[] = { arg0 };

    qunsetenv("RELAYER_ALLOW_MULTI");
    QVERIFY(!multiInstanceAllowed(1, withoutFlag));
    QVERIFY(multiInstanceAllowed(2, withFlag));

    qputenv("RELAYER_ALLOW_MULTI", "1");
    QVERIFY(multiInstanceAllowed(1, withoutFlag));
    qputenv("RELAYER_ALLOW_MULTI", "0");
    QVERIFY(!multiInstanceAllowed(1, withoutFlag));
    qunsetenv("RELAYER_ALLOW_MULTI");
}

QTEST_MAIN(TestProtocol)
#include "test_protocol.moc"
