#include "path_util.h"

#include <QtCore/QDir>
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

QString commonParentDir(const QStringList& dirs)
{
    if (dirs.isEmpty())
        return {};
    QStringList normalised;
    normalised.reserve(dirs.size());
    for (const QString& dir : dirs) {
        QString path = QDir::cleanPath(dir);
        path.replace(QLatin1Char('\\'), QLatin1Char('/'));
        normalised.append(path);
    }
    QString prefix = normalised.first();
    for (int i = 1; i < normalised.size(); ++i) {
        const QString& current = normalised.at(i);
        int equal = 0;
        const int limit = qMin(prefix.size(), current.size());
        while (equal < limit && prefix.at(equal) == current.at(equal))
            ++equal;
        prefix.truncate(equal);
    }
    // The character prefix must end on a component boundary for every dir:
    // "D:/a" is not a valid parent of "D:/ab" even though it is one input.
    bool boundary = true;
    for (const QString& dir : normalised) {
        if (dir == prefix)
            continue;
        if (!dir.startsWith(prefix) || (prefix.endsWith(QLatin1Char('/'))
                                            ? dir.mid(prefix.size()).isEmpty()
                                            : dir.at(prefix.size()) != QLatin1Char('/'))) {
            boundary = false;
            break;
        }
    }
    if (!boundary) {
        const int slash = prefix.lastIndexOf(QLatin1Char('/'));
        if (slash < 0)
            return {}; // different roots -> cannot merge
        prefix.truncate(slash + 1);
    }
    // "/srv/" -> "/srv", but keep drive roots like "D:/" intact.
    return QDir::cleanPath(prefix);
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
