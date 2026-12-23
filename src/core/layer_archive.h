#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QFileInfo>
#include <QtCore/QString>

namespace relayer::core {

// ".layer" is a self-describing archive format owned by relayer. It is NOT
// compatible with zip/7z/lz4frame on purpose: only the two ends of a relayer
// transfer need to read it, so we keep the container small and carry exactly
// the metadata we care about (directory layout, permissions, timestamps,
// symlinks) alongside LZ4-compressed file blocks.
//
// Layout (all integers big-endian, matching the wire protocol):
//
//   magic       5 bytes   "LAYER"                       -- reject other files
//   version     quint16   1
//   flags       quint32   reserved, 0
//   rootName    string    UTF-8 name of the archived root (no path separators)
//   entryCount  quint64   number of entries that follow
//
//   entry[]:
//     kind        quint8    0=file 1=dir 2=symlink
//     flags       quint8    reserved, 0
//     path        string    UTF-8 relative path using '/' ("" for the root dir)
//     mode        quint32   permission bits (st_mode-style low 16 bits)
//     modifiedMs  qint64    Unix msecs since epoch, 0 if unknown
//     --- file only ---
//       originalSize quint64
//       blockCount   quint64
//       block[]:
//         storedSize   quint32   bytes following (LZ4 block or raw fallback)
//         originalSize quint32   decoded size of this block
//         crc32        quint32   CRC32 of the *decoded* block
//         data         storedSize bytes
//     --- symlink only ---
//       target   string   UTF-8 link target
//
// Files are read in fixed-size blocks (kLayerBlockSize). Each block is LZ4
// compressed; if compression does not shrink it, the raw bytes are stored
// verbatim (storedSize == originalSize) so decompression can skip LZ4. A CRC32
// is kept per block so corruption is detected before writing to disk. Paths are
// validated on read (no absolute paths, no "..") to prevent zip-slip escapes.

inline constexpr char kLayerMagic[5] = { 'L', 'A', 'Y', 'E', 'R' };
inline constexpr quint16 kLayerVersion = 1;
inline constexpr int kLayerBlockSize = 1024 * 1024; // 1 MiB blocks
inline constexpr const char* kLayerSuffix = ".layer";
// While packing, bytes go to "<name>.layerd" and are atomically renamed to
// "<name>.layer" only after the whole archive has been written successfully.
// A partially written archive therefore never carries the final suffix.
inline constexpr const char* kLayerTempSuffix = ".layerd";

struct LayerResult {
    bool ok = false;
    QString error;
    QString outputPath;   // archive written (pack) or root dir extracted (unpack)
    quint64 files = 0;
    quint64 directories = 0;
    quint64 symlinks = 0;
    quint64 bytesWritten = 0; // compressed bytes written into the archive
};

// Pack a single directory into <parent>/<sourceDirName>.layer. Kept as a thin
// convenience wrapper around packLayers(). The archive stores the root
// directory itself as an entry, so unpacking recreates <name>/.
LayerResult packLayer(const QString& sourceDir);

// Pack one or more files/directories into `archivePath` (which must end in
// .layer). Every source becomes a top-level entry under a virtual root named
// `rootName`; unpacking recreates <parent>/<rootName>/<sourceName>... .
// Mixed file/directory selections are supported. While packing, data is
// written to the .layerd sibling and renamed to .layer only on success.
LayerResult packLayers(const QStringList& sourcePaths, const QString& archivePath,
                       const QString& rootName);

// Unpack `archivePath` into <parent>/<targetName>/. If `targetName` is empty the
// archive's stored root name is used. Fails if the target already exists (never
// silently overwrites an existing tree). Permissions are applied on platforms
// that can represent them; elsewhere they are ignored safely.
LayerResult unpackLayer(const QString& archivePath, const QString& targetName = {});

// True when the path ends in the .layer suffix (case-insensitive, since the
// browser shows files created by other tools too).
bool isLayerArchive(const QString& path);

// Shared POSIX permission helpers (low 9 rwx bits only, no setuid/setgid).
// Used by both .layer archives and file transfers so Linux<->Linux transfers
// keep executable bits; 0 means unknown and leaves the receiver's default.
quint32 filePermissions(const QFileInfo& info, bool isDir = false);
void applyFilePermissions(const QString& path, quint32 bits, bool isDir = false);

} // namespace relayer::core
