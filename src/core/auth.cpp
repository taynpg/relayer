#include "auth.h"

#include <QtCore/QMessageAuthenticationCode>
#include <QtCore/QRandomGenerator>

namespace relayer::core {

QByteArray makeTokenHmac(const QByteArray& nonce, const QString& token)
{
    return QMessageAuthenticationCode::hash(nonce, token.toUtf8(),
                                            QCryptographicHash::Sha256);
}

QByteArray randomNonce(int byteCount)
{
    QByteArray nonce;
    nonce.resize(byteCount);
    auto* generator = QRandomGenerator::global();
    for (int i = 0; i < byteCount; ++i)
        nonce[i] = static_cast<char>(generator->generate());
    return nonce;
}

bool constantTimeEquals(const QByteArray& lhs, const QByteArray& rhs)
{
    if (lhs.size() != rhs.size())
        return false;
    unsigned char diff = 0;
    for (qsizetype i = 0; i < lhs.size(); ++i)
        diff |= static_cast<unsigned char>(lhs.at(i)) ^ static_cast<unsigned char>(rhs.at(i));
    return diff == 0;
}

} // namespace relayer::core
