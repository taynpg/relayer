#pragma once

#include <QString>

namespace relayer::core {

// Single source of truth for the GUI settings file. Config lives under the
// current user's home ( ~/.config/relayer/relayer.ini ), never beside the
// executable: portable zips and per-user installs share the same file and a
// non-admin user can always write it. The parent directory is created on
// demand so first launch works without manual setup.
QString configFilePath();

// Hand-editable mapping profiles live next to relayer.ini as mappings.json.
// Always derive the directory from configFilePath()'s parent, never treat the
// ini file path itself as a directory.
QString mappingFilePath();

} // namespace relayer::core
