#include "path_util.h"

#include <QtCore/QFileInfo>

#include <algorithm>

namespace relayer::core {

QString fileNamePart(const QString& path)
{
    QString trimmed = path;
    while (trimmed.endsWith('/') || trimmed.endsWith('\\'))
        trimmed.chop(1);
    const int slash = std::max(trimmed.lastIndexOf('/'), trimmed.lastIndexOf('\\'));
    return slash < 0 ? trimmed : trimmed.mid(slash + 1);
}

QString parentPathPart(const QString& path)
{
    QString trimmed = path;
    while (trimmed.endsWith('/') || trimmed.endsWith('\\'))
        trimmed.chop(1);
    const int slash = std::max(trimmed.lastIndexOf('/'), trimmed.lastIndexOf('\\'));
    return slash < 0 ? QString() : trimmed.left(slash);
}

QString joinPath(const QString& dir, const QString& name)
{
    if (dir.isEmpty())
        return name;
    if (name.isEmpty())
        return dir;
    if (dir.endsWith('/') || dir.endsWith('\\'))
        return dir + name;
    const QChar separator = dir.contains('\\') && !dir.contains('/') ? QChar('\\') : QChar('/');
    return dir + separator + name;
}

QString resolvePathWithName(const QString& dirOrPath, const QString& name)
{
    if (name.isEmpty())
        return dirOrPath;
    // A full path already ends with the name: leave it alone. Comparison is
    // case-insensitive on Windows; on other platforms names are case-sensitive.
#ifdef Q_OS_WIN
    const Qt::CaseSensitivity sensitivity = Qt::CaseInsensitive;
#else
    const Qt::CaseSensitivity sensitivity = Qt::CaseSensitive;
#endif
    if (fileNamePart(dirOrPath).compare(name, sensitivity) == 0)
        return dirOrPath;
    return joinPath(dirOrPath, name);
}

QString pathDirectory(const QString& dirOrPath, const QString& name)
{
    if (name.isEmpty())
        return dirOrPath;
#ifdef Q_OS_WIN
    const Qt::CaseSensitivity sensitivity = Qt::CaseInsensitive;
#else
    const Qt::CaseSensitivity sensitivity = Qt::CaseSensitive;
#endif
    if (fileNamePart(dirOrPath).compare(name, sensitivity) == 0)
        return parentPathPart(dirOrPath);
    return dirOrPath;
}

} // namespace relayer::core
