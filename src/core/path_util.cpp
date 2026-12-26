#include "path_util.h"

#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QStandardPaths>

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
    if (slash < 0)
        return QString();
    // A file directly under a root keeps that root's separator; "D:" alone is
    // a drive-relative reference, not the directory "D:\" / "D:/".
    if (slash == 2 && trimmed.at(1) == QLatin1Char(':'))
        return trimmed.left(2) + QString(path.at(slash));
    if (slash == 0)
        return QString(trimmed.at(0));
    return trimmed.left(slash);
}

bool isRootPath(const QString& path)
{
    QString trimmed = path;
    trimmed.replace(QLatin1Char('\\'), QLatin1Char('/'));
    while (trimmed.endsWith(QLatin1Char('/')))
        trimmed.chop(1);
    if (trimmed.isEmpty())
        return true; // "/" or a path with only separators
    // Windows drive root ("C:/", "D:\\"); a bare "C:" is drive-relative, not
    // a parent directory either, so treat it as the top of that drive.
    if (trimmed.size() == 2 && trimmed.at(1) == QLatin1Char(':'))
        return true;
    // UNC share root: "//server/share".
    if (trimmed.startsWith(QStringLiteral("//")))
        return trimmed.mid(2).count(QLatin1Char('/')) <= 1;
    return false;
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

bool isSafeTransferRelativePath(const QString& relativePath)
{
    if (relativePath.isEmpty())
        return false;
    QString normalized = relativePath;
    normalized.replace(QLatin1Char('\\'), QLatin1Char('/'));
    if (normalized.startsWith(QLatin1Char('/')))
        return false;
    for (const QString& part : normalized.split(QLatin1Char('/'), Qt::SkipEmptyParts)) {
        if (part == QStringLiteral("..") || part == QStringLiteral("."))
            return false;
    }
    return true;
}

QStringList localPathRoots()
{
    QStringList roots;
    auto add = [&roots](QString path) {
        path.replace(QLatin1Char('\\'), QLatin1Char('/'));
        while (path.size() > 1 && path.endsWith(QLatin1Char('/')))
            path.chop(1);
        // Keep the trailing slash on a Windows drive root ("C:/") and on "/".
        if (path.size() == 2 && path.at(1) == QLatin1Char(':'))
            path += QLatin1Char('/');
        if (!path.isEmpty() && !roots.contains(path))
            roots.append(path);
    };

    const QString home = QStandardPaths::writableLocation(QStandardPaths::HomeLocation);
    add(home.isEmpty() ? QDir::homePath() : home);
    for (const QFileInfo& drive : QDir::drives())
        add(drive.absoluteFilePath());
    return roots;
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

    // Compare path components, not characters: "D:/a" and "D:/ab" share the
    // character prefix "D:/a" but no directory component, so their common
    // parent is "D:/", never "D:/a".
    QString root;
    QList<QStringList> split;
    split.reserve(dirs.size());
    for (const QString& dir : dirs) {
        QString path = QDir::cleanPath(dir);
        path.replace(QLatin1Char('\\'), QLatin1Char('/'));

        QString thisRoot;
        if (path.size() >= 2 && path.at(1) == QLatin1Char(':')) {
            thisRoot = path.left(2) + QStringLiteral("/"); // Windows drive root
        } else if (path.startsWith(QLatin1Char('/'))) {
            thisRoot = QStringLiteral("/");
        }
        if (root.isEmpty())
            root = thisRoot;
        else if (root != thisRoot)
            return {}; // different drives / roots cannot be merged

        const QString rest = thisRoot.isEmpty() ? path : path.mid(thisRoot.size());
        split.append(rest.split(QLatin1Char('/'), Qt::SkipEmptyParts));
    }

    QStringList common = split.first();
    for (int i = 1; i < split.size(); ++i) {
        const QStringList& parts = split.at(i);
#ifdef Q_OS_WIN
        const Qt::CaseSensitivity sensitivity = Qt::CaseInsensitive;
#else
        const Qt::CaseSensitivity sensitivity = Qt::CaseSensitive;
#endif
        int shared = 0;
        while (shared < common.size() && shared < parts.size()
               && common.at(shared).compare(parts.at(shared), sensitivity) == 0) {
            ++shared;
        }
        common = common.mid(0, shared);
    }

    if (common.isEmpty())
        return root; // "D:/", "/" or an empty relative prefix
    if (root.endsWith(QLatin1Char('/')))
        return root + common.join(QLatin1Char('/'));
    return root + QStringLiteral("/") + common.join(QLatin1Char('/'));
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
