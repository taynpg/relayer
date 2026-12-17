#include "instance_lock.h"
#include "config_path.h"

#include <QFileInfo>
#include <QString>

namespace relayer::core {

bool multiInstanceAllowed(int argc, char* argv[])
{
    for (int i = 1; i < argc; ++i) {
        if (QString::fromLocal8Bit(argv[i]) == QStringLiteral("--allow-multi-instance"))
            return true;
    }
    return !qEnvironmentVariableIsEmpty("RELAYER_ALLOW_MULTI")
            && qEnvironmentVariable("RELAYER_ALLOW_MULTI") != QStringLiteral("0");
}

std::unique_ptr<QLockFile> acquireClientLock(QString* error)
{
    const QString dir = QFileInfo(configFilePath()).absolutePath();
    auto lock = std::make_unique<QLockFile>(dir + QStringLiteral("/.client.lock"));
    // A crashed process leaves its lock file behind. QLockFile records the
    // owning pid/host, so a stale lock is dropped after this grace period.
    lock->setStaleLockTime(30 * 1000);

    if (lock->tryLock())
        return lock;

    if (error) {
        switch (lock->error()) {
        case QLockFile::LockFailedError:
            *error = QStringLiteral("已有 relayer 或 relayer-cli 客户端在运行；"
                                    "同一设备只允许一个文件操作客户端（换 ID 也无法规避）。");
            break;
        case QLockFile::PermissionError:
            *error = QStringLiteral("无法创建客户端锁文件，请检查配置目录权限：%1")
                         .arg(lock->fileName());
            break;
        case QLockFile::UnknownError:
        default:
            *error = QStringLiteral("无法获取客户端锁：%1").arg(lock->fileName());
            break;
        }
    }
    return nullptr;
}

} // namespace relayer::core
