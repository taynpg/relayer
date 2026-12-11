#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QString>

namespace relayer::core {

// HMAC-SHA256(nonce, token). The shared token itself never goes on the wire.
QByteArray makeTokenHmac(const QByteArray& nonce, const QString& token);

QByteArray randomNonce(int byteCount = 32);

// Avoid leaking token validity through early-exit timing differences.
bool constantTimeEquals(const QByteArray& lhs, const QByteArray& rhs);

} // namespace relayer::core
