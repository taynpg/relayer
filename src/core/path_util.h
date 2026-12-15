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

// Longest directory all the given directories live under, normalised to '/'.
// Empty when they have no common root (e.g. different Windows drives). Used
// to merge several destinations into one transfer without changing the
// one-targetDir-per-offer protocol: the common parent becomes targetDir and
// each entry's relative path gains its sub-directory prefix.
QString commonParentDir(const QStringList& dirs);

} // namespace relayer::core
