#include "instance_lock.h"
#include "mainwindow.h"
#include "protocol.h"

#include <QApplication>
#include <QIcon>
#include <QMessageBox>
#include <SingleApplication>

using namespace relayer::gui;

int main(int argc, char* argv[])
{
    SingleApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("relayer"));
    QCoreApplication::setOrganizationName(QStringLiteral("relayer"));
    QCoreApplication::setApplicationVersion(relayer::core::versionWithRevision());
    QApplication::setWindowIcon(QIcon(QStringLiteral(":/Resource/Gui.ico")));

    // A relayer-cli running under a different id would compete for the same
    // local files. Second instance: refuse with an explicit reason instead of
    // silently sharing the working directories.
    QString lockError;
    std::unique_ptr<QLockFile> instanceLock;
    if (!relayer::core::multiInstanceAllowed(argc, argv)) {
        instanceLock = relayer::core::acquireClientLock(&lockError);
        if (!instanceLock) {
            QMessageBox::critical(nullptr, QStringLiteral("relayer"), lockError);
            return 3;
        }
    }

#if _WIN32
	app.setStyle("windows");
#endif

    MainWindow window;
    // A second launch exits inside SingleApplication's constructor after
    // notifying the primary instance; bring that existing window forward.
    QObject::connect(&app, &SingleApplication::instanceStarted, &window, [&window]() {
        window.showNormal();
        window.raise();
        window.activateWindow();
    });
    window.show();
    return app.exec();
}
