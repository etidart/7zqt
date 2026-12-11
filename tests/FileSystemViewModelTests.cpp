#include "FileSystemViewModel.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QFileSystemModel>
#include <QPersistentModelIndex>
#include <QTemporaryDir>
#include <QThread>

#include <iostream>

namespace {

bool createFile(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly);
}

bool waitForDirectory(QApplication &app, QFileSystemModel &model, const QString &path)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 5000) {
        app.processEvents();
        const QModelIndex root = model.index(path);
        if (root.isValid() && model.rowCount(root) == 2)
            return true;
        QThread::msleep(10);
    }
    return false;
}

} // namespace

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    QTemporaryDir directory;
    if (!directory.isValid()
        || !createFile(directory.filePath(QStringLiteral("alpha.txt")))
        || !createFile(directory.filePath(QStringLiteral("zeta.txt")))) {
        std::cerr << "Could not create sorting test files.\n";
        return 1;
    }

    QFileSystemModel source;
    source.setRootPath(directory.path());
    if (!waitForDirectory(app, source, directory.path())) {
        std::cerr << "Timed out waiting for the test directory to load.\n";
        return 1;
    }

    FileSystemViewModel model(&source);
    const QModelIndex sourceRoot = source.index(directory.path());
    model.setRootSourceIndex(sourceRoot);
    const QPersistentModelIndex root(model.mapFromSource(sourceRoot));

    model.sort(0, Qt::DescendingOrder);
    app.processEvents();
    if (!root.isValid() || model.rowCount(root) != 2
        || model.index(0, 0, root).data().toString() != QStringLiteral("zeta.txt")
        || model.index(1, 0, root).data().toString() != QStringLiteral("alpha.txt")) {
        std::cerr << "Descending sort lost the list root or returned the wrong order.\n";
        return 1;
    }

    model.sort(0, Qt::AscendingOrder);
    app.processEvents();
    if (!root.isValid() || model.rowCount(root) != 2
        || model.index(0, 0, root).data().toString() != QStringLiteral("alpha.txt")
        || model.index(1, 0, root).data().toString() != QStringLiteral("zeta.txt")) {
        std::cerr << "Ascending sort lost the list root or returned the wrong order.\n";
        return 1;
    }
    return 0;
}
