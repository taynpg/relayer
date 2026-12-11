#pragma once

#include "protocol.h"

#include <QtCore/QByteArray>
#include <QtCore/QString>

namespace relayer::core {

// Incremental decoder: TCP gives byte streams, not messages. Feed() accepts
// arbitrary chunks and next() extracts complete frames. A protocol violation
// latches an error state and discards buffered bytes; the owner should close
// the connection in that case.
class FrameDecoder {
public:
    explicit FrameDecoder(quint32 maxPayloadSize = kMaxPayloadSize);

    void feed(const QByteArray& bytes);
    bool next(Frame* out);

    bool hasError() const { return !m_error.isEmpty(); }
    QString errorString() const { return m_error; }
    qsizetype bufferedSize() const { return m_buffer.size(); }

private:
    QByteArray m_buffer;
    QString m_error;
    quint32 m_maxPayloadSize;
};

} // namespace relayer::core
