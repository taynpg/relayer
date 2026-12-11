#include "mainwindow.h"

#include <QApplication>

using namespace relayer::gui;

int main(int argc, char* argv[])
{
    QApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("relayer"));
    QCoreApplication::setOrganizationName(QStringLiteral("relayer"));

    MainWindow window;
    window.show();
    return app.exec();
}
