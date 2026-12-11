#pragma once

#include "protocol.h"

#include <QtCore/QList>

namespace relayer::core {

enum class ErrorCode : quint32 {
    BadRequest = 1,
    Unauthorized = 2,
    DuplicateId = 3,
    PeerOffline = 4,
    PeerHasNoDataChannel = 5,
    InvalidChannel = 6,
    ProtocolError = 7,
    ServerShuttingDown = 8,
};

struct Challenge {
    QByteArray nonce;
};

struct Register {
    Channel channel = Channel::Control;
    QString id;
    QString name;
    QString clientVersion;
    quint32 capabilities = 0;
    QByteArray hmac;
};

struct RegisterAck {
    bool ok = false;
    QString error;
    QString serverVersion;
};

struct PeerInfo {
    QString id;
    QString name;
    QString address;
    bool hasDataChannel = false;
};

struct PeerList {
    QList<PeerInfo> peers;
};

struct Envelope {
    QString fromId;
    QString toId;
    PeerMessageType type = PeerMessageType::Invalid;
    QByteArray body;
};

struct ErrorInfo {
    ErrorCode code = ErrorCode::BadRequest;
    QString text;
    quint64 relatedSequence = 0;
};

struct HelloPayload {
    QString name;
    QString version;
};

struct EchoPayload {
    quint64 timestamp = 0;
    QByteArray data;
};

QString errorText(ErrorCode code);

// Every encode() returns an empty QByteArray when a value violates a protocol
// limit; every decode() returns false on truncated or malformed input.
namespace msg {

QByteArray encode(const Challenge& value);
bool decode(const QByteArray& bytes, Challenge* out);

QByteArray encode(const Register& value);
bool decode(const QByteArray& bytes, Register* out);

QByteArray encode(const RegisterAck& value);
bool decode(const QByteArray& bytes, RegisterAck* out);

QByteArray encode(const PeerInfo& value);
bool decode(const QByteArray& bytes, PeerInfo* out);

QByteArray encode(const PeerList& value);
bool decode(const QByteArray& bytes, PeerList* out);

QByteArray encode(const Envelope& value);
bool decode(const QByteArray& bytes, Envelope* out);

QByteArray encode(const ErrorInfo& value);
bool decode(const QByteArray& bytes, ErrorInfo* out);

QByteArray encodeTimestamp(quint64 value);
bool decodeTimestamp(const QByteArray& bytes, quint64* out);

QByteArray encode(const HelloPayload& value);
bool decode(const QByteArray& bytes, HelloPayload* out);

QByteArray encode(const EchoPayload& value);
bool decode(const QByteArray& bytes, EchoPayload* out);

} // namespace msg
} // namespace relayer::core
