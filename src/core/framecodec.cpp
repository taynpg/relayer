#include "framecodec.h"

#include <QtCore/QDataStream>

namespace relayer::core {

FrameDecoder::FrameDecoder(quint32 maxPayloadSize)
    : m_maxPayloadSize(maxPayloadSize)
{
}

void FrameDecoder::feed(const QByteArray& bytes)
{
    if (hasError() || bytes.isEmpty())
        return;
    m_buffer.append(bytes);
}

bool FrameDecoder::next(Frame* out)
{
    if (!out || hasError())
        return false;

    if (m_buffer.size() < kHeaderSize)
        return false;

    QDataStream header(m_buffer);
    header.setByteOrder(QDataStream::BigEndian);
    quint32 magic = 0;
    quint16 version = 0;
    quint16 type = 0;
    quint32 length = 0;
    quint64 sequence = 0;
    quint32 reserved = 0;
    header >> magic >> version >> type >> length >> sequence >> reserved;

    if (magic != kMagic) {
        m_error = QStringLiteral("bad frame magic");
        m_buffer.clear();
        return false;
    }
    if (version != kProtocolVersion) {
        m_error = QStringLiteral("unsupported protocol version %1").arg(version);
        m_buffer.clear();
        return false;
    }
    if (reserved != 0) {
        m_error = QStringLiteral("non-zero reserved field");
        m_buffer.clear();
        return false;
    }
    if (length > m_maxPayloadSize) {
        m_error = QStringLiteral("payload too large: %1 bytes").arg(length);
        m_buffer.clear();
        return false;
    }

    const qsizetype total = kHeaderSize + static_cast<qsizetype>(length);
    if (m_buffer.size() < total)
        return false;

    out->type = static_cast<MessageType>(type);
    out->sequence = sequence;
    out->payload = QByteArray(m_buffer.constData() + kHeaderSize, static_cast<qsizetype>(length));
    m_buffer.remove(0, total);
    return true;
}

} // namespace relayer::core
