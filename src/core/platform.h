#pragma once

namespace relayer::core {

// Windows consoles default to a legacy code page; Qt strings printed by the
// CLI/server would otherwise show mojibake. No-op on other platforms.
void enableUtf8ConsoleOutput();

} // namespace relayer::core
