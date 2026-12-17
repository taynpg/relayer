#pragma once

#include <QLockFile>

#include <memory>

namespace relayer::core {

// relayer and relayer-cli both operate files on the local machine, so only
// one of them may run per user session. relayerd is a relay server and does
// not touch local files, so it is deliberately exempt.
//
// The lock lives next to relayer.ini in the shared config directory, keyed by
// user rather than by target id: a second client with a different --id would
// still be able to read/write the same paths, which is exactly what this
// guard is meant to prevent.
//
// Explicit opt-out for advanced users who intentionally run two clients on
// one machine (e.g. to exercise self-transfer). Pass --allow-multi-instance
// on the command line or set RELAYER_ALLOW_MULTI=1. Both clients must opt in,
// otherwise the one that does not will refuse to start.
bool multiInstanceAllowed(int argc, char* argv[]);

// Returns a live lock on success. On failure returns nullptr and fills `error`
// when provided. Keep the returned object alive for the whole process.
std::unique_ptr<QLockFile> acquireClientLock(QString* error = nullptr);

} // namespace relayer::core
