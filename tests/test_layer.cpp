#include "layer_archive.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QTemporaryDir>
#include <QtTest/QtTest>

using namespace relayer::core;

class TestLayer : public QObject
{
    Q_OBJECT

private slots:
    void roundTripPreservesTreeAndContent();
    void incompressibleAndEmptyFiles();
    void multiBlockFile();
    void rejectsCorruptArchive();
    void rejectsPathTraversal();
    void refusesToOverwriteExistingTarget();
    void suffixDetection();
    void multiSourcePackPreservesAllItems();
    void customExtractName();
    void tempSuffixCleanedUpAfterPack();
};

namespace {
QByteArray hashOf(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QCryptographicHash::hash(file.readAll(), QCryptographicHash::Sha256);
}

void writeFile(const QString& path, const QByteArray& data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(data);
}
}

void TestLayer::roundTripPreservesTreeAndContent()
{
    QTemporaryDir root;
    const QString src = root.path() + QStringLiteral("/src");
    QDir().mkpath(src + QStringLiteral("/sub/deep"));
    writeFile(src + QStringLiteral("/a.txt"), "hello layer\n");
    writeFile(src + QStringLiteral("/sub/deep/b.bin"), QByteArray(200000, char(0x5A)));

    const QByteArray aHash = hashOf(src + QStringLiteral("/a.txt"));
    const QByteArray bHash = hashOf(src + QStringLiteral("/sub/deep/b.bin"));

    LayerResult pack = packLayer(src);
    QVERIFY2(pack.ok, qPrintable(pack.error));
    QCOMPARE(pack.files, quint64(2));
    QCOMPARE(pack.directories, quint64(3)); // root + sub + deep
    QVERIFY(pack.outputPath.endsWith(QLatin1String("src.layer")));
    QVERIFY(isLayerArchive(pack.outputPath));

    // Move archive aside so its extraction target does not collide with src.
    QDir().mkpath(root.path() + QStringLiteral("/archives"));
    const QString moved = root.path() + QStringLiteral("/archives/moved.layer");
    QVERIFY(QFile::rename(pack.outputPath, moved));

    LayerResult unpack = unpackLayer(moved);
    QVERIFY2(unpack.ok, qPrintable(unpack.error));
    QCOMPARE(unpack.files, quint64(2));
    QCOMPARE(unpack.directories, quint64(3));

    const QString dst = unpack.outputPath;
    QVERIFY(QFileInfo::exists(dst + QStringLiteral("/a.txt")));
    QVERIFY(QFileInfo::exists(dst + QStringLiteral("/sub/deep/b.bin")));
    QCOMPARE(hashOf(dst + QStringLiteral("/a.txt")), aHash);
    QCOMPARE(hashOf(dst + QStringLiteral("/sub/deep/b.bin")), bHash);
}

void TestLayer::incompressibleAndEmptyFiles()
{
    QTemporaryDir root;
    const QString src = root.path() + QStringLiteral("/src");
    QDir().mkpath(src);
    // Pseudo-random bytes: LZ4 will not shrink these, so raw fallback is used.
    QByteArray random;
    for (int i = 0; i < 100000; ++i)
        random.append(static_cast<char>((i * 37 + 11) % 256));
    writeFile(src + QStringLiteral("/random.bin"), random);
    writeFile(src + QStringLiteral("/empty.dat"), QByteArray());

    const QByteArray hash = hashOf(src + QStringLiteral("/random.bin"));
    LayerResult pack = packLayer(src);
    QVERIFY2(pack.ok, qPrintable(pack.error));
    QCOMPARE(pack.files, quint64(2)); // empty file still counts
    QDir().mkpath(root.path() + QStringLiteral("/archives"));
    const QString moved = root.path() + QStringLiteral("/archives/m.layer");
    QVERIFY(QFile::rename(pack.outputPath, moved));

    LayerResult unpack = unpackLayer(moved);
    QVERIFY2(unpack.ok, qPrintable(unpack.error));
    QVERIFY(QFileInfo::exists(unpack.outputPath + QStringLiteral("/empty.dat")));
    QCOMPARE(QFile(unpack.outputPath + QStringLiteral("/empty.dat")).size(), qint64(0));
    QCOMPARE(hashOf(unpack.outputPath + QStringLiteral("/random.bin")), hash);
}

void TestLayer::multiBlockFile()
{
    QTemporaryDir root;
    const QString src = root.path() + QStringLiteral("/src");
    QDir().mkpath(src);
    // > 1 MiB so multiple blocks are exercised (kLayerBlockSize = 1 MiB).
    QByteArray data;
    data.reserve(2 * 1024 * 1024 + 777);
    for (int i = 0; i < 2 * 1024 * 1024 + 777; ++i)
        data.append(static_cast<char>('A' + (i % 26)));
    writeFile(src + QStringLiteral("/big.txt"), data);

    const QByteArray hash = hashOf(src + QStringLiteral("/big.txt"));
    LayerResult pack = packLayer(src);
    QVERIFY2(pack.ok, qPrintable(pack.error));
    QDir().mkpath(root.path() + QStringLiteral("/archives"));
    const QString moved = root.path() + QStringLiteral("/archives/m.layer");
    QVERIFY(QFile::rename(pack.outputPath, moved));

    LayerResult unpack = unpackLayer(moved);
    QVERIFY2(unpack.ok, qPrintable(unpack.error));
    QCOMPARE(QFile(unpack.outputPath + QStringLiteral("/big.txt")).size(),
             static_cast<qint64>(data.size()));
    QCOMPARE(hashOf(unpack.outputPath + QStringLiteral("/big.txt")), hash);
}

void TestLayer::rejectsCorruptArchive()
{
    QTemporaryDir root;
    const QString src = root.path() + QStringLiteral("/src");
    QDir().mkpath(src);
    writeFile(src + QStringLiteral("/f.txt"), QByteArray(50000, 'x'));

    LayerResult pack = packLayer(src);
    QVERIFY2(pack.ok, qPrintable(pack.error));
    QDir().mkpath(root.path() + QStringLiteral("/archives"));
    const QString moved = root.path() + QStringLiteral("/archives/m.layer");
    QVERIFY(QFile::rename(pack.outputPath, moved));

    QFile file(moved);
    QVERIFY(file.open(QIODevice::ReadWrite));
    const qint64 mid = file.size() / 2;
    file.seek(mid);
    const int original = static_cast<quint8>(file.read(1).at(0));
    file.seek(mid);
    file.write(QByteArray(1, static_cast<char>(original ^ 0xFF)));
    file.close();

    LayerResult unpack = unpackLayer(moved);
    QVERIFY(!unpack.ok);
    QVERIFY(!unpack.error.isEmpty());
}

void TestLayer::rejectsPathTraversal()
{
    QTemporaryDir root;
    // Craft a minimal archive with a malicious root name containing "../".
    const QString archive = root.path() + QStringLiteral("/evil.layer");
    QFile file(archive);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QDataStream stream(&file);
    stream.setByteOrder(QDataStream::BigEndian);
    stream.writeRawData(kLayerMagic, sizeof(kLayerMagic));
    stream << kLayerVersion << static_cast<quint32>(0);
    stream << QStringLiteral("../escape"); // must be rejected
    stream << static_cast<quint64>(0);
    file.close();

    LayerResult unpack = unpackLayer(archive);
    QVERIFY(!unpack.ok);
    QVERIFY(!QFileInfo::exists(root.path() + QStringLiteral("/escape")));
}

void TestLayer::refusesToOverwriteExistingTarget()
{
    QTemporaryDir root;
    const QString src = root.path() + QStringLiteral("/src");
    QDir().mkpath(src);
    writeFile(src + QStringLiteral("/f.txt"), "data");

    LayerResult pack = packLayer(src);
    QVERIFY2(pack.ok, qPrintable(pack.error));
    // Do not move: extraction target "src" already exists next to src.layer.
    LayerResult unpack = unpackLayer(pack.outputPath);
    QVERIFY(!unpack.ok);
    QVERIFY(unpack.error.contains(QStringLiteral("目标已存在")));
}

void TestLayer::suffixDetection()
{
    QVERIFY(isLayerArchive(QStringLiteral("foo.layer")));
    QVERIFY(isLayerArchive(QStringLiteral("foo.LAYER")));
    QVERIFY(!isLayerArchive(QStringLiteral("foo.zip")));
    QVERIFY(!isLayerArchive(QStringLiteral("layer")));
}

void TestLayer::multiSourcePackPreservesAllItems()
{
    QTemporaryDir root;
    const QString dirA = root.path() + QStringLiteral("/proj");
    QDir().mkpath(dirA + QStringLiteral("/src"));
    writeFile(dirA + QStringLiteral("/src/main.cpp"), "int main(){}\n");
    writeFile(dirA + QStringLiteral("/notes.txt"), "hello\n");
    const QString single = root.path() + QStringLiteral("/standalone.exe");
    writeFile(single, QByteArray(5000, 'E'));

    const QByteArray aHash = hashOf(dirA + QStringLiteral("/src/main.cpp"));
    const QByteArray bHash = hashOf(single);

    const QString archive = root.path() + QStringLiteral("/archives/Bundle.layer");
    QDir().mkpath(QFileInfo(archive).absolutePath());
    LayerResult pack = packLayers({ dirA, single }, archive, QStringLiteral("Bundle"));
    QVERIFY2(pack.ok, qPrintable(pack.error));
    QCOMPARE(pack.outputPath, archive);
    QCOMPARE(pack.files, quint64(3)); // main.cpp + notes.txt + standalone.exe

    // Extract into a fresh directory; both sources must reappear by name.
    const QString outParent = root.path() + QStringLiteral("/unpacked");
    QDir().mkpath(outParent);
    const QString copied = outParent + QStringLiteral("/Bundle.layer");
    QVERIFY(QFile::copy(archive, copied));
    LayerResult unpack = unpackLayer(copied);
    QVERIFY2(unpack.ok, qPrintable(unpack.error));

    const QString top = unpack.outputPath;
    QVERIFY(QFileInfo::exists(top + QStringLiteral("/proj/src/main.cpp")));
    QVERIFY(QFileInfo::exists(top + QStringLiteral("/proj/notes.txt")));
    QVERIFY(QFileInfo::exists(top + QStringLiteral("/standalone.exe")));
    QCOMPARE(hashOf(top + QStringLiteral("/proj/src/main.cpp")), aHash);
    QCOMPARE(hashOf(top + QStringLiteral("/standalone.exe")), bHash);
}

void TestLayer::customExtractName()
{
    QTemporaryDir root;
    const QString src = root.path() + QStringLiteral("/src");
    QDir().mkpath(src);
    writeFile(src + QStringLiteral("/a.txt"), "data");
    LayerResult pack = packLayer(src);
    QVERIFY2(pack.ok, qPrintable(pack.error));

    QDir().mkpath(root.path() + QStringLiteral("/archives"));
    const QString moved = root.path() + QStringLiteral("/archives/m.layer");
    QVERIFY(QFile::rename(pack.outputPath, moved));

    LayerResult unpack = unpackLayer(moved, QStringLiteral("MyExtract"));
    QVERIFY2(unpack.ok, qPrintable(unpack.error));
    QVERIFY(unpack.outputPath.endsWith(QStringLiteral("/MyExtract")));
    QVERIFY(QFileInfo::exists(unpack.outputPath + QStringLiteral("/a.txt")));

    // Invalid name (path separator) must be rejected.
    LayerResult bad = unpackLayer(moved, QStringLiteral("../escape"));
    QVERIFY(!bad.ok);
}

void TestLayer::tempSuffixCleanedUpAfterPack()
{
    QTemporaryDir root;
    const QString src = root.path() + QStringLiteral("/src");
    QDir().mkpath(src);
    writeFile(src + QStringLiteral("/f.txt"), QByteArray(100000, 'z'));

    LayerResult pack = packLayer(src);
    QVERIFY2(pack.ok, qPrintable(pack.error));
    QVERIFY(QFileInfo::exists(pack.outputPath));
    // The .layerd temporary must be gone once the final .layer is in place.
    QString temp = pack.outputPath;
    temp.chop(static_cast<qsizetype>(QLatin1String(kLayerSuffix).size()));
    temp += QLatin1String(kLayerTempSuffix);
    QVERIFY(!QFileInfo::exists(temp));
}

QTEST_MAIN(TestLayer)
#include "test_layer.moc"
