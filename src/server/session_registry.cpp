#include "session_registry.h"

#include "client_session.h"

using namespace relayer::core;

namespace relayer::server {

SessionRegistry::SessionRegistry(QObject* parent)
    : QObject(parent)
{
}

bool SessionRegistry::add(ClientSession* session)
{
    auto it = m_clients.find(session->clientId());
    if (it == m_clients.end()) {
        RegisteredClient entry;
        entry.id = session->clientId();
        entry.name = session->displayName();
        if (session->channel() == Channel::Control) {
            entry.address = session->address();
            entry.control = session;
        } else {
            entry.data = session;
        }
        m_clients.insert(entry.id, std::move(entry));
        emit changed();
        return true;
    }

    if (session->channel() == Channel::Control) {
        if (it->control)
            return false;
        it->control = session;
        it->name = session->displayName();
        it->address = session->address();
    } else {
        if (it->data)
            return false;
        it->data = session;
    }

    emit changed();
    return true;
}

void SessionRegistry::remove(ClientSession* session)
{
    auto it = m_clients.find(session->clientId());
    if (it == m_clients.end())
        return;

    if (it->control == session)
        it->control = nullptr;
    if (it->data == session)
        it->data = nullptr;

    if (!it->control && !it->data)
        m_clients.erase(it);
    emit changed();
}

ClientSession* SessionRegistry::find(const QString& id, Channel channel) const
{
    const auto it = m_clients.constFind(id);
    if (it == m_clients.cend())
        return nullptr;
    return channel == Channel::Control ? it->control : it->data;
}

bool SessionRegistry::contains(const QString& id) const
{
    return m_clients.contains(id);
}

QList<RegisteredClient> SessionRegistry::clients() const
{
    return m_clients.values();
}

PeerList SessionRegistry::peerList() const
{
    PeerList result;
    for (const RegisteredClient& entry : m_clients) {
        result.peers.append(PeerInfo { entry.id, entry.name, entry.address,
                                       entry.data != nullptr });
    }
    return result;
}

} // namespace relayer::server
