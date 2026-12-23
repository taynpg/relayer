#include "layer_archive.h"

#include "lz4.h"

#include <QtCore/QDataStream>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QDirIterator>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QFileDevice>
#include <QtCore/QSysInfo>

#include <algorithm>
#include <vector>

using namespace relayer::core;

namespace {

// --- CRC32 (IEEE 802.3, reflected) ---------------------------------------
quint32 crcTable[256];
bool crcTableReady = false;

void initCrcTable()
{
    if (crcTableReady)
        return;
    for (quint32 i = 0; i < 256; ++i) {
        quint32 c = i;
        for (int k = 0; k < 8; ++k)
            c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        crcTable[i] = c;
    }
    crcTableReady = true;
}

quint32 crc32Of(const char* data, qsizetype size)
{
    initCrcTable();
    quint32 crc = 0xFFFFFFFFu;
    for (qsizetype i = 0; i < size; ++i)
        crc = crcTable[(crc ^ static_cast<quint8>(data[i])) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

// --- stream helpers ------------------------------------------------------
// All strings are length-prefixed UTF-8 with a hard cap, so a corrupt file
// cannot make us allocate unbounded memory.
constexpr quint32 kMaxStringBytes = 64 * 1024;

void writeString(QDataStream& out, const QString& value)
{
    const QByteArray bytes = value.toUtf8();
    out << static_cast<quint32>(bytes.size());
    out.writeRawData(bytes.constData(), bytes.size());
}

bool readString(QDataStream& in, QString* out)
{
    quint32 len = 0;
    in >> len;
    if (len > kMaxStringBytes || in.status() != QDataStream::Ok)
        return false;
    QByteArray bytes(static_cast<qsizetype>(len), Qt::Uninitialized);
    if (len > 0 && in.readRawData(bytes.data(), static_cast<int>(len)) != static_cast<int>(len))
        return false;
    *out = QString::fromUtf8(bytes);
    return in.status() == QDataStream::Ok;
}

// --- permission mapping --------------------------------------------------
// We store the POSIX permission bits in the low 16 bits of `mode`, regardless
// of platform, so an archive moved Linux<->Linux fully preserves rwx bits.
// Windows maps its read-only attribute onto the owner/group/other write bits
// and cannot represent exec bits; applying there is best-effort only.
quint32 permissionBits(const QFileInfo& info, bool isDir, bool isSymlink)
{
    if (isSymlink)
        return 0777; // symlink permissions are not meaningful on most systems
    const QFile::Permissions p = info.permissions();
    quint32 bits = 0;
    auto map = [&](QFileDevice::Permission flag, quint32 bit) {
        if (p.testFlag(flag))
            bits |= bit;
    };
    map(QFileDevice::ReadOwner, 0400);
    map(QFileDevice::WriteOwner, 0200);
    map(QFileDevice::ExeOwner, 0100);
    map(QFileDevice::ReadGroup, 0040);
    map(QFileDevice::WriteGroup, 0020);
    map(QFileDevice::ExeGroup, 0010);
    map(QFileDevice::ReadOther, 0004);
    map(QFileDevice::WriteOther, 0002);
    map(QFileDevice::ExeOther, 0001);
    // Qt reports no explicit permissions for a directory on some platforms;
    // give it a sane default so it stays traversable after extraction.
    if (isDir && bits == 0)
        bits = 0755;
    return bits & 0xFFFF;
}

void applyPermissions(const QString& path, quint32 mode, int kind)
{
    if (kind == 2) // symlink: skip, chmod would follow the link
        return;
    QFile::Permissions p;
    auto map = [&](quint32 bit, QFileDevice::Permission flag) {
        if (mode & bit)
            p |= flag;
    };
    map(0400, QFileDevice::ReadOwner);
    map(0200, QFileDevice::WriteOwner);
    map(0100, QFileDevice::ExeOwner);
    map(0040, QFileDevice::ReadGroup);
    map(0020, QFileDevice::WriteGroup);
    map(0010, QFileDevice::ExeGroup);
    map(0004, QFileDevice::ReadOther);
    map(0002, QFileDevice::WriteOther);
    map(0001, QFileDevice::ExeOther);
    if (kind == 1) {
        // Directory: ensure the owner keeps write+execute so extraction can
        // continue writing children even if the archive had a read-only mode.
        p |= QFileDevice::WriteOwner | QFileDevice::ExeOwner;
        QFile::setPermissions(path, p);
    } else {
        QFile::setPermissions(path, p);
    }
}

// --- path safety ---------------------------------------------------------
bool isSafeRelativePath(const QString& path)
{
    if (path.isEmpty())
        return true; // the root directory entry
    if (path.startsWith(QLatin1Char('/')) || path.startsWith(QLatin1Char('\\')))
        return false;
    if (path.contains(QLatin1Char(':'))) // Windows drive / NTFS ADS
        return false;
    const QStringList parts = path.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    for (const QString& part : parts) {
        if (part == QStringLiteral("..") || part == QStringLiteral("."))
            return false;
    }
    return true;
}

} // namespace

bool relayer::core::isLayerArchive(const QString& path)
{
    return path.endsWith(QLatin1String(kLayerSuffix), Qt::CaseInsensitive);
}

namespace {

struct PackItem {
    QString rel;
    QString abs;
    int kind; // 0 file, 1 dir, 2 symlink
};

void collectTree(const QString& absBase, const QString& relBase,
                 std::vector<PackItem>& items)
{
    QDirIterator it(absBase,
                    QDir::NoDotAndDotDot | QDir::AllEntries | QDir::Hidden | QDir::System,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        const QFileInfo info = it.fileInfo();
        const QString abs = info.absoluteFilePath();
        QString rel = QDir(absBase).relativeFilePath(abs);
        rel.replace(QLatin1Char('\\'), QLatin1Char('/'));
        if (!relBase.isEmpty())
            rel = relBase + QLatin1Char('/') + rel;
        int kind = 0;
        if (info.isSymLink())
            kind = 2;
        else if (info.isDir())
            kind = 1;
        items.push_back({ rel, abs, kind });
    }
}

// Shared writer: writes magic/header + all items directly to `tempPath`
// (the .layerd file, visible under that exact name for the whole compression).
// On success the caller renames tempPath -> finalPath, an atomic operation that
// makes a partially written archive never carry the final ".layer" suffix.
bool writeArchive(const QString& tempPath, const QString& rootName,
                  const std::vector<PackItem>& items, LayerResult& result)
{
    QFile out(tempPath);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        result.error = QStringLiteral("压缩失败：无法创建 %1：%2").arg(tempPath, out.errorString());
        return false;
    }
    QDataStream stream(&out);
    stream.setByteOrder(QDataStream::BigEndian);

    stream.writeRawData(kLayerMagic, sizeof(kLayerMagic));
    stream << kLayerVersion;
    stream << static_cast<quint32>(0); // flags
    writeString(stream, rootName);
    stream << static_cast<quint64>(items.size());

    QByteArray blockBuf;
    blockBuf.resize(kLayerBlockSize);
    const int compressBound = LZ4_compressBound(kLayerBlockSize);
    QByteArray compressed;
    compressed.resize(compressBound);

    for (const PackItem& item : items) {
        QFileInfo info(item.abs);
        // Symlinks report target via symLinkTarget() even if broken; stat() of
        // a broken link fails, so query permissions through QFileInfo only.
        stream << static_cast<quint8>(item.kind);
        stream << static_cast<quint8>(0); // flags
        writeString(stream, item.rel);
        stream << permissionBits(info, item.kind == 1, item.kind == 2);
        const qint64 mtime = info.exists() || item.kind == 2
                                 ? info.lastModified().toMSecsSinceEpoch()
                                 : 0;
        stream << static_cast<qint64>(mtime);

        if (item.kind == 2) {
            writeString(stream, info.symLinkTarget());
            ++result.symlinks;
            continue;
        }
        if (item.kind == 1) {
            ++result.directories;
            continue;
        }

        QFile file(item.abs);
        if (!file.open(QIODevice::ReadOnly)) {
            result.error = QStringLiteral("压缩失败：无法读取 %1").arg(item.abs);
            return false;
        }
        const quint64 originalSize = static_cast<quint64>(file.size());
        stream << originalSize;
        const quint64 blockCount = (originalSize + kLayerBlockSize - 1) / kLayerBlockSize;
        stream << blockCount;
        ++result.files; // count the file even when it has zero data blocks
        for (quint64 b = 0; b < blockCount; ++b) {
            const qint64 got = file.read(blockBuf.data(), kLayerBlockSize);
            if (got <= 0) {
                result.error = QStringLiteral("压缩失败：读取中断 %1").arg(item.abs);
                return false;
            }
            const int rawSize = static_cast<int>(got);
            const int compSize = LZ4_compress_default(blockBuf.constData(), compressed.data(),
                                                      rawSize, compressBound);
            const bool useLz4 = compSize > 0 && compSize < rawSize;
            const char* payload = useLz4 ? compressed.constData() : blockBuf.constData();
            const quint32 stored = static_cast<quint32>(useLz4 ? compSize : rawSize);
            // CRC covers the decoded (original) block, not the stored bytes.
            stream << stored << static_cast<quint32>(rawSize)
                   << crc32Of(blockBuf.constData(), rawSize);
            stream.writeRawData(payload, stored);
            result.bytesWritten += stored;
        }
        file.close();
        if (stream.status() != QDataStream::Ok) {
            result.error = QStringLiteral("压缩失败：写入归档时出错");
            return false;
        }
    }

    out.flush();
    out.close();
    if (stream.status() != QDataStream::Ok || out.error() != QFileDevice::NoError) {
        result.error = QStringLiteral("压缩失败：保存 %1 失败：%2")
                           .arg(tempPath, out.errorString());
        return false;
    }
    return true;
}

} // namespace

LayerResult relayer::core::packLayers(const QStringList& sourcePaths,
                                      const QString& archivePath,
                                      const QString& rootName)
{
    LayerResult result;
    if (sourcePaths.isEmpty()) {
        result.error = QStringLiteral("压缩失败：未选择任何项目");
        return result;
    }
    if (!archivePath.endsWith(QLatin1String(kLayerSuffix), Qt::CaseInsensitive)) {
        result.error = QStringLiteral("压缩失败：输出文件名必须以 %1 结尾").arg(
            QLatin1String(kLayerSuffix));
        return result;
    }

    // Validate all sources first.
    for (const QString& source : sourcePaths) {
        if (!QFileInfo::exists(source)) {
            result.error = QStringLiteral("压缩失败：项目不存在：%1").arg(source);
            return result;
        }
    }

    // Collect all sources. A single directory is stored flat (the directory
    // IS the archive root) so unpacking recreates it directly — this matches
    // the historical single-dir layout. Anything else (multiple items, or a
    // lone file/symlink) lives under a virtual root, each source keyed by its
    // own name, so a mixed selection survives intact.
    std::vector<PackItem> items;
    const bool flatSingleDir = sourcePaths.size() == 1
        && QFileInfo(sourcePaths.first()).isDir();
    if (flatSingleDir) {
        const QString abs = QFileInfo(sourcePaths.first()).absoluteFilePath();
        items.push_back({ QString(), abs, 1 });
        collectTree(abs, QString(), items);
    } else {
        items.push_back({ QString(), QString(), 1 }); // virtual root
        for (const QString& source : sourcePaths) {
            const QFileInfo info(source);
            const QString name = info.fileName();
            if (name.isEmpty()) {
                result.error = QStringLiteral("压缩失败：无法获取项目名称：%1").arg(source);
                return result;
            }
            int kind = 0;
            if (info.isSymLink())
                kind = 2;
            else if (info.isDir())
                kind = 1;
            items.push_back({ name, info.absoluteFilePath(), kind });
            if (kind == 1)
                collectTree(info.absoluteFilePath(), name, items);
        }
    }

    if (QFileInfo::exists(archivePath)) {
        result.error = QStringLiteral("压缩失败：目标已存在：%1").arg(archivePath);
        return result;
    }
    // Write to the .layerd sibling first, then rename on success.
    QString tempPath = archivePath;
    tempPath.chop(static_cast<qsizetype>(QLatin1String(kLayerSuffix).size()));
    tempPath += QLatin1String(kLayerTempSuffix);
    if (QFileInfo::exists(tempPath))
        QFile::remove(tempPath);

    if (!writeArchive(tempPath, rootName, items, result)) {
        QFile::remove(tempPath);
        return result;
    }
    if (!QFile::rename(tempPath, archivePath)) {
        result.error = QStringLiteral("压缩失败：无法将临时文件改名为 %1").arg(archivePath);
        QFile::remove(tempPath);
        return result;
    }
    result.ok = true;
    result.outputPath = archivePath;
    return result;
}

LayerResult relayer::core::packLayer(const QString& sourceDir)
{
    QFileInfo rootInfo(sourceDir);
    if (!rootInfo.exists() || !rootInfo.isDir()) {
        LayerResult result;
        result.error = QStringLiteral("压缩失败：目录不存在或不是文件夹：%1").arg(sourceDir);
        return result;
    }
    const QString rootName = rootInfo.fileName();
    const QString outputPath = rootInfo.absoluteDir().filePath(
        rootName + QLatin1String(kLayerSuffix));
    return packLayers({ sourceDir }, outputPath, rootName);
}

LayerResult relayer::core::unpackLayer(const QString& archivePath,
                                       const QString& targetName)
{
    LayerResult result;
    QFile in(archivePath);
    if (!in.open(QIODevice::ReadOnly)) {
        result.error = QStringLiteral("解压失败：无法读取 %1：%2")
                           .arg(archivePath, in.errorString());
        return result;
    }
    QDataStream stream(&in);
    stream.setByteOrder(QDataStream::BigEndian);

    char magic[sizeof(kLayerMagic)];
    if (in.read(magic, sizeof(magic)) != static_cast<qint64>(sizeof(magic))
        || std::memcmp(magic, kLayerMagic, sizeof(magic)) != 0) {
        result.error = QStringLiteral("解压失败：不是有效的 .layer 归档（魔数不匹配）");
        return result;
    }
    quint16 version = 0;
    stream >> version;
    if (version != kLayerVersion) {
        result.error = QStringLiteral("解压失败：不支持的归档版本 %1").arg(version);
        return result;
    }
    quint32 flags = 0;
    stream >> flags;
    QString rootName;
    if (!readString(stream, &rootName) || rootName.isEmpty()
        || rootName.contains(QLatin1Char('/')) || rootName.contains(QLatin1Char('\\'))
        || !isSafeRelativePath(rootName)) {
        result.error = QStringLiteral("解压失败：归档根目录名无效");
        return result;
    }
    quint64 entryCount = 0;
    stream >> entryCount;
    if (entryCount > 10'000'000) {
        result.error = QStringLiteral("解压失败：条目数量异常");
        return result;
    }

    // A caller-supplied name overrides the stored root name. Validate it with
    // the same path-safety rules so the user cannot escape the archive folder.
    QString effectiveRoot = rootName;
    if (!targetName.isEmpty()) {
        const QString cleaned = targetName.trimmed();
        if (cleaned.isEmpty() || cleaned.contains(QLatin1Char('/'))
            || cleaned.contains(QLatin1Char('\\'))
            || !isSafeRelativePath(cleaned)) {
            result.error = QStringLiteral("解压失败：目标目录名无效：%1").arg(targetName);
            return result;
        }
        effectiveRoot = cleaned;
    }

    const QFileInfo archiveInfo(archivePath);
    const QString targetRoot = archiveInfo.absoluteDir().filePath(effectiveRoot);
    if (QFileInfo::exists(targetRoot)) {
        result.error = QStringLiteral("解压失败：目标已存在，为避免覆盖请先移除：%1")
                           .arg(targetRoot);
        return result;
    }
    if (!QDir().mkpath(targetRoot)) {
        result.error = QStringLiteral("解压失败：无法创建目录 %1").arg(targetRoot);
        return result;
    }

    QByteArray scratch; // holds the incoming compressed block
    scratch.resize(kLayerBlockSize + kLayerBlockSize / 16 + 64);
    QByteArray decodedBuf; // separate output so LZ4 never reads/writes the same bytes
    decodedBuf.resize(kLayerBlockSize);

    for (quint64 e = 0; e < entryCount; ++e) {
        quint8 kind = 0, entryFlags = 0;
        QString rel;
        quint32 mode = 0;
        qint64 modifiedMs = 0;
        stream >> kind >> entryFlags;
        if (kind > 2 || !readString(stream, &rel)) {
            result.error = QStringLiteral("解压失败：条目 %1 元数据损坏").arg(e);
            return result;
        }
        stream >> mode >> modifiedMs;
        if (!isSafeRelativePath(rel)) {
            result.error = QStringLiteral("解压失败：条目包含不安全路径：%1").arg(rel);
            return result;
        }

        const QString abs = rel.isEmpty() ? targetRoot : targetRoot + QLatin1Char('/') + rel;
        if (kind == 1) { // directory
            if (!QDir().mkpath(abs)) {
                result.error = QStringLiteral("解压失败：无法创建目录 %1").arg(abs);
                return result;
            }
            ++result.directories;
            continue;
        }
        if (kind == 2) { // symlink
            QString target;
            if (!readString(stream, &target)) {
                result.error = QStringLiteral("解压失败：符号链接目标损坏：%1").arg(rel);
                return result;
            }
            QDir().mkpath(QFileInfo(abs).absolutePath());
            if (!QFile::link(target, abs)) {
                result.error = QStringLiteral("解压失败：无法创建符号链接 %1").arg(abs);
                return result;
            }
            ++result.symlinks;
            continue;
        }

        // file
        quint64 originalSize = 0, blockCount = 0;
        stream >> originalSize >> blockCount;
        if (blockCount > 10'000'000) {
            result.error = QStringLiteral("解压失败：文件块数量异常：%1").arg(rel);
            return result;
        }
        QDir().mkpath(QFileInfo(abs).absolutePath());
        QFile file(abs);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            result.error = QStringLiteral("解压失败：无法写入 %1").arg(abs);
            return result;
        }
        quint64 written = 0;
        for (quint64 b = 0; b < blockCount; ++b) {
            quint32 stored = 0, blockOriginal = 0, expectedCrc = 0;
            stream >> stored >> blockOriginal >> expectedCrc;
            if (stored > static_cast<quint32>(scratch.size()) || blockOriginal > kLayerBlockSize) {
                result.error = QStringLiteral("解压失败：块大小异常：%1").arg(rel);
                return result;
            }
            if (stored > 0 && in.read(scratch.data(), stored) != static_cast<qint64>(stored)) {
                result.error = QStringLiteral("解压失败：块数据不完整：%1").arg(rel);
                return result;
            }
            const char* decoded = nullptr;
            int decodedSize = 0;
            if (stored == blockOriginal) {
                decoded = scratch.constData();
                decodedSize = static_cast<int>(blockOriginal);
            } else {
                decodedSize = LZ4_decompress_safe(scratch.constData(), decodedBuf.data(),
                                                  static_cast<int>(stored),
                                                  static_cast<int>(blockOriginal));
                if (decodedSize < 0 || decodedSize != static_cast<int>(blockOriginal)) {
                    result.error = QStringLiteral("解压失败：块解压错误：%1").arg(rel);
                    return result;
                }
                decoded = decodedBuf.constData();
            }
            if (crc32Of(decoded, decodedSize) != expectedCrc) {
                result.error = QStringLiteral("解压失败：块校验和不匹配：%1").arg(rel);
                return result;
            }
            if (file.write(decoded, decodedSize) != decodedSize) {
                result.error = QStringLiteral("解压失败：写入中断：%1").arg(rel);
                return result;
            }
            written += static_cast<quint64>(decodedSize);
        }
        file.close();
        if (written != originalSize) {
            result.error = QStringLiteral("解压失败：文件大小不符：%1").arg(rel);
            return result;
        }
        if (modifiedMs > 0) {
            // Preserve mtime where the filesystem supports it.
            QFile fileForTime(abs);
            fileForTime.setFileTime(QDateTime::fromMSecsSinceEpoch(modifiedMs),
                                    QFileDevice::FileModificationTime);
        }
        applyPermissions(abs, mode, 0);
        ++result.files;
        if (stream.status() != QDataStream::Ok) {
            result.error = QStringLiteral("解压失败：读取归档时出错");
            return result;
        }
    }

    applyPermissions(targetRoot, 0, 1); // ensure root stays writable
    result.ok = true;
    result.outputPath = targetRoot;
    return result;
}

namespace relayer::core {

quint32 filePermissions(const QFileInfo& info, bool isDir)
{
    return permissionBits(info, isDir, false) & 0777u;
}

void applyFilePermissions(const QString& path, quint32 bits, bool isDir)
{
    if (bits == 0)
        return;
    applyPermissions(path, bits & 0777u, isDir ? 1 : 0);
}

} // namespace relayer::core
