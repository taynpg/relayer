#include "framecodec.h"

namespace relayer::core {
namespace {

// Big-endian readers straight from the wire bytes — no QByteArray/QDataStream
// temporary, so header parsing stays allocation-free.
quint32 readU32(const char* p)
{
    return (static_cast<quint32>(static_cast<unsigned char>(p[0])) << 24)
            | (static_cast<quint32>(static_cast<unsigned char>(p[1])) << 16)
            | (static_cast<quint32>(static_cast<unsigned char>(p[2])) << 8)
            | static_cast<quint32>(static_cast<unsigned char>(p[3]));
}

quint16 readU16(const char* p)
{
    return static_cast<quint16>((static_cast<quint16>(static_cast<unsigned char>(p[0])) << 8)
                                | static_cast<unsigned char>(p[1]));
}

quint64 readU64(const char* p)
{
    return (static_cast<quint64>(readU32(p)) << 32) | readU32(p + 4);
}

} // namespace

FrameDecoder::FrameDecoder(quint32 maxPayloadSize)
    : m_maxPayloadSize(maxPayloadSize)
{
}

void FrameDecoder::compact()
{
    if (m_offset == m_buffer.size()) {
        m_buffer.clear();
        m_offset = 0;
    } else if (m_offset > 0 && m_offset >= m_buffer.size() / 2) {
        m_buffer.remove(0, static_cast<qsizetype>(m_offset));
        m_offset = 0;
    }
}

void FrameDecoder::feed(const QByteArray& bytes)
{
    if (hasError() || bytes.isEmpty())
        return;
    // Previous frames were consumed synchronously before this feed, so views
    // handed to them are no longer in use and the buffer may be compacted.
    compact();
    m_buffer.append(bytes);
}

void FrameDecoder::feed(QByteArray&& bytes)
{
    if (hasError() || bytes.isEmpty())
        return;
    compact();
    if (m_offset == 0 && m_buffer.isEmpty()) {
        // Fast path: the socket's readAll() temporary becomes the buffer with
        // no copy at all. Most readyRead turns start with an empty decoder.
        m_buffer = std::move(bytes);
    } else {
        m_buffer.append(bytes);
    }
}

bool FrameDecoder::next(Frame* out)
{
    if (!out || hasError())
        return false;

    const qsizetype available = m_buffer.size() - m_offset;
    if (available < kHeaderSize)
        return false;

    const char* head = m_buffer.constData() + m_offset;
    const quint32 magic = readU32(head);
    const quint16 version = readU16(head + 4);
    const quint16 type = readU16(head + 6);
    const quint32 length = readU32(head + 8);
    const quint64 sequence = readU64(head + 12);
    const quint32 reserved = readU32(head + 20);

    if (magic != kMagic) {
        m_error = QStringLiteral("bad frame magic");
        m_buffer.clear();
        m_offset = 0;
        return false;
    }
    if (version != kProtocolVersion) {
        m_error = QStringLiteral("unsupported protocol version %1").arg(version);
        m_buffer.clear();
        m_offset = 0;
        return false;
    }
    if (reserved != 0) {
        m_error = QStringLiteral("non-zero reserved field");
        m_buffer.clear();
        m_offset = 0;
        return false;
    }
    if (length > m_maxPayloadSize) {
        m_error = QStringLiteral("payload too large: %1 bytes").arg(length);
        m_buffer.clear();
        m_offset = 0;
        return false;
    }

    const qsizetype total = kHeaderSize + static_cast<qsizetype>(length);
    if (available < total)
        return false;

    out->type = static_cast<MessageType>(type);
    out->sequence = sequence;
    // A view into m_buffer: valid until the next feed() compacts/appends.
    // Callers handle frames synchronously within one readyRead turn.
    out->payload = QByteArray::fromRawData(head + kHeaderSize, static_cast<qsizetype>(length));
    m_offset += total;
    return true;
}

} // namespace relayer::core
