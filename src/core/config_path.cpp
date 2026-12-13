#include "config_path.h"

#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>

namespace relayer::core {

QString configFilePath()
{
    const QString home = QStandardPaths::writableLocation(QStandardPaths::HomeLocation);
    const QString dir = (home.isEmpty() ? QDir::homePath() : home)
                        + QStringLiteral("/.config/relayer");
    QDir().mkpath(dir);
    return dir + QStringLiteral("/relayer.ini");
}

QString mappingFilePath()
{
    return QFileInfo(configFilePath()).absolutePath()
            + QStringLiteral("/mappings.json");
}

} // namespace relayer::core
