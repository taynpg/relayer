#include "quick_check.h"

#include <QByteArray>
#include <QFile>
#include <QCryptographicHash>

namespace relayer::core {
namespace {

QByteArray le64(quint64 value)
{
    QByteArray bytes(8, '\0');
    for (int i = 0; i < 8; ++i)
        bytes[i] = static_cast<char>((value >> (i * 8)) & 0xff);
    return bytes;
}

} // namespace

QString quickFingerprint(const QString& path, quint64* size)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    const quint64 total = static_cast<quint64>(file.size());
    if (size)
        *size = total;

    // Spread sample points over [0, total - blockSize] so the head AND the tail
    // are covered: a difference anywhere in the file gets 10 chances to show up
    // instead of only being visible in the first 64 KiB. Short files collapse
    // onto offset 0 and are sampled in full (zero padded), so the fingerprint
    // stays deterministic. Each sample contributes only to the digest -- the
    // on-wire fingerprint is still one fixed-size SHA256 hex string.
    const quint64 blockSize = static_cast<quint64>(kQuickSampleBlockSize);
    const quint64 lastOffset = total > blockSize ? total - blockSize : 0;

    QByteArray block(kQuickSampleBlockSize, '\0');
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(le64(total));
    for (int i = 0; i < kQuickSampleCount; ++i) {
        const quint64 offset = kQuickSampleCount > 1
                ? lastOffset * static_cast<quint64>(i)
                          / static_cast<quint64>(kQuickSampleCount - 1)
                : 0;
        // Missing bytes stay zero (partial downloads remain comparable), but
        // the byte count actually read also feeds the digest so a truncated
        // file can never hash equal to a complete one.
        quint64 got = 0;
        if (file.seek(static_cast<qint64>(offset))) {
            const quint64 want = qMin(blockSize, total - offset);
            while (got < want) {
                const qint64 n = file.read(block.data() + static_cast<qsizetype>(got),
                                           static_cast<qint64>(want - got));
                if (n <= 0)
                    break;
                got += static_cast<quint64>(n);
            }
        }
        hash.addData(le64(got));
        hash.addData(block);
        block.fill('\0'); // clear before the next sample so short reads cannot leak data
    }
    return QString::fromLatin1(hash.result().toHex());
}

bool quickCheckMatches(const QString& localPath, const QString& incomingFingerprint,
                       quint64 incomingSize)
{
    if (incomingFingerprint.isEmpty())
        return false;
    quint64 localSize = 0;
    const QString localFingerprint = quickFingerprint(localPath, &localSize);
    return !localFingerprint.isEmpty() && localSize == incomingSize
            && localFingerprint == incomingFingerprint;
}

} // namespace relayer::core
