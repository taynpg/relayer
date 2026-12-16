#include "mainwindow.h"
#include "protocol.h"

#include <QApplication>
#include <QIcon>
#include <SingleApplication>

using namespace relayer::gui;

int main(int argc, char* argv[])
{
    SingleApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("relayer"));
    QCoreApplication::setOrganizationName(QStringLiteral("relayer"));
    QCoreApplication::setApplicationVersion(relayer::core::versionWithRevision());
    QApplication::setWindowIcon(QIcon(QStringLiteral(":/Resource/Gui.ico")));
	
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
