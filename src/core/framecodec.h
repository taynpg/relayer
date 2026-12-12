#pragma once

#include "protocol.h"

#include <QtCore/QByteArray>
#include <QtCore/QString>

namespace relayer::core {

// Incremental decoder: TCP gives byte streams, not messages. feed() accepts
// arbitrary chunks and next() extracts complete frames. A protocol violation
// latches an error state and discards buffered bytes; the owner should close
// the connection in that case.
//
// To avoid copying large file chunks twice per frame (once into the internal
// buffer, once into the frame payload), frames are returned as views into the
// retained buffer via QByteArray::fromRawData. The caller consumes each frame
// synchronously inside the same feed/next loop, before the buffer is compacted
// or appended to again.
class FrameDecoder {
public:
    explicit FrameDecoder(quint32 maxPayloadSize = kMaxPayloadSize);

    void feed(const QByteArray& bytes);
    void feed(QByteArray&& bytes);
    bool next(Frame* out);

    bool hasError() const { return !m_error.isEmpty(); }
    QString errorString() const { return m_error; }
    qsizetype bufferedSize() const { return m_buffer.size() - m_offset; }

private:
    void compact();

    QByteArray m_buffer;
    qsizetype m_offset = 0;
    QString m_error;
    quint32 m_maxPayloadSize;
};

} // namespace relayer::core
