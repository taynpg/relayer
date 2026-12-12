#pragma once

#include <QString>

namespace relayer::core {

// Single source of truth for the GUI settings file. Config lives under the
// current user's home ( ~/.config/relayer/relayer.ini ), never beside the
// executable: portable zips and per-user installs share the same file and a
// non-admin user can always write it. The parent directory is created on
// demand so first launch works without manual setup.
QString configFilePath();

} // namespace relayer::core
