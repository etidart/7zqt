#include <QApplication>
#include "FileManagerWindow.h"

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("7zqt"));
    QApplication::setOrganizationName(QStringLiteral("7zqt"));

    FileManagerWindow window;
    window.show();
    return app.exec();
}
