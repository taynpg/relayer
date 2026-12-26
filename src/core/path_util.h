#pragma once

#include <QtCore/QString>

namespace relayer::core {

QString fileNamePart(const QString& path);
QString parentPathPart(const QString& path);
// True for paths with no parent to climb to: POSIX "/", Windows drive roots
// ("C:/", "D:\\") and UNC share roots ("//server/share").
bool isRootPath(const QString& path);
QString joinPath(const QString& dir, const QString& name);
// True when a transfer's relative path stays inside its target directory:
// no "." or ".." path segments. Consecutive dots inside a file name
// ("A.K.D..flac") are legal, so this must not be a substring check.
bool isSafeTransferRelativePath(const QString& relativePath);

// Home directory plus every drive on this machine (on Windows QDir::drives()
// includes mapped network drives), normalised to '/' and deduplicated. Used for
// the path dropdown of a browser; a remote browser must get this list from the
// peer instead, since the two machines may run different operating systems.
QStringList localPathRoots();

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
