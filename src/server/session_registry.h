#pragma once

#include "messages.h"
#include "protocol.h"

#include <QHash>
#include <QObject>

namespace relayer::server {

using core::Channel;
using core::PeerList;

class ClientSession;

struct RegisteredClient {
    QString id;
    QString name;
    QString address;
    ClientSession* control = nullptr;
    ClientSession* data = nullptr;
};

class SessionRegistry : public QObject
{
    Q_OBJECT

public:
    explicit SessionRegistry(QObject* parent = nullptr);

    // Returns false when this id is already registered on the same channel.
    bool add(ClientSession* session);
    void remove(ClientSession* session);

    ClientSession* find(const QString& id, Channel channel) const;
    bool contains(const QString& id) const;

    QList<RegisteredClient> clients() const;
    PeerList peerList() const;

signals:
    void changed();

private:
    QHash<QString, RegisteredClient> m_clients;
};

} // namespace relayer::server
