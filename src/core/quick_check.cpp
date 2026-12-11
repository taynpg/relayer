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

    constexpr quint64 kProbe = 64 * 1024;
    const quint64 want = total < kProbe ? total : kProbe;
    // Missing bytes are zero-filled, matching relayFile's Mem/StdFileStore:
    // a partially downloaded file is comparable but not equal to the source.
    QByteArray head(static_cast<qsizetype>(want), '\0');
    quint64 got = 0;
    while (got < want) {
        const qint64 n = file.read(head.data() + static_cast<qsizetype>(got),
                                   static_cast<qint64>(want - got));
        if (n <= 0)
            break;
        got += static_cast<quint64>(n);
    }

    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(le64(total));
    hash.addData(head);
    hash.addData(le64(got));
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
