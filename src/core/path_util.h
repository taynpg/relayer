#pragma once

#include <QtCore/QString>

namespace relayer::core {

QString fileNamePart(const QString& path);
QString parentPathPart(const QString& path);
QString joinPath(const QString& dir, const QString& name);

// Mapping rows keep the file/folder name in its own column and the parent
// directory in the path column. Older profiles may already store a full path;
// these helpers accept both without appending the name twice.
QString resolvePathWithName(const QString& dirOrPath, const QString& name);
QString pathDirectory(const QString& dirOrPath, const QString& name);

} // namespace relayer::core
