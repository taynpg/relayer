#include "mainwindow.h"

#include <QApplication>
#include <QIcon>

using namespace relayer::gui;

int main(int argc, char* argv[])
{
    QApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("relayer"));
    QCoreApplication::setOrganizationName(QStringLiteral("relayer"));
    QCoreApplication::setApplicationVersion(QStringLiteral(RELAYER_VERSION));
    QApplication::setWindowIcon(QIcon(QStringLiteral(":/Resource/Gui.ico")));

    MainWindow window;
    window.show();
    return app.exec();
}
