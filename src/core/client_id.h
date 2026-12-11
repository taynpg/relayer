#pragma once

#include <QtCore/QString>

namespace relayer::core {

// First-run identity, following relayFile's "adjective + noun" style:
// e.g. "快乐的小猫". The result is persisted by the caller so it stays
// stable across restarts.
QString generateRandomClientId();

} // namespace relayer::core
