#include "FileManagerWindow.h"
#include "FileManagerWindowUtils.h"
#include "FileSystemViewModel.h"

#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileDevice>
#include <QFileInfo>
#include <QInputDialog>
#include <QItemSelectionModel>
#include <QLineEdit>
#include <QMessageBox>
#include <QStandardItemModel>
#include <QStatusBar>
#include <QTreeView>
#include <QUuid>

using namespace FileManagerWindowUtils;

void FileManagerWindow::copyOrMoveSelected(bool move)
{
    const QStringList paths = selectedFilePaths();
    if (paths.isEmpty())
        return;
    const QString destination = QFileDialog::getExistingDirectory(
        this, move ? QStringLiteral("Move to") : QStringLiteral("Copy to"),
        currentFileSystemPath(), QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);
    if (!destination.isEmpty())
        copySelectedTo(destination, move);
}

void FileManagerWindow::copySelectedTo(const QString &destination, bool move)
{
    const QStringList sources = selectedFilePaths();
    if (sources.isEmpty())
        return;

    QStringList actualSources;
    for (const QString &source : sources) {
        const QFileInfo info(source);
        if (!info.isDir() || info.isSymLink())
        {
            const QString target = QDir(destination).filePath(info.fileName());
            if (QDir::cleanPath(info.absoluteFilePath()) == QDir::cleanPath(target)) {
                continue;
            }
            actualSources.append(source);
            continue;
        }
        const QString canonicalSource = info.canonicalFilePath();
        const QString target = QDir(destination).filePath(info.fileName());
        const QString relative = QDir(canonicalSource).relativeFilePath(target);
        if (relative != QStringLiteral("..")
            && !relative.startsWith(QStringLiteral("../"))) {
            QMessageBox::warning(this, QStringLiteral("Invalid destination"),
                                 QStringLiteral("A folder cannot be copied or moved inside itself."));
            return;
        }
        if (QDir::cleanPath(info.absoluteFilePath()) == QDir::cleanPath(target)) {
            if (move)
                continue;
            continue;
        }
        actualSources.append(source);
    }
    if (actualSources.isEmpty())
        return;
    const QStringList &sourcesToProcess = actualSources;

    QStringList conflicts;
    for (const QString &source : sourcesToProcess) {
        const QString target = QDir(destination).filePath(QFileInfo(source).fileName());
        if (QFileInfo::exists(target))
            conflicts.append(target);
    }
    if (!conflicts.isEmpty()
        && !confirmNoDefault(
               this, QStringLiteral("Replace existing items?"),
               QStringLiteral("%1 destination item(s) already exist. Replace them?")
                   .arg(conflicts.size())))
        return;

    QStringList errors;
    for (const QString &source : sourcesToProcess) {
        const QString target = QDir(destination).filePath(QFileInfo(source).fileName());
        QString error;
        if (move && renameFilesystemPath(source, target))
            continue;
        if (!copyPath(source, target, error)) {
            errors.append(error);
            continue;
        }
        if (move && !removePath(source, error))
            errors.append(error);
    }
    if (!errors.isEmpty())
        QMessageBox::warning(this, QStringLiteral("File operation incomplete"),
                             errors.join(QLatin1Char('\n')));
    refreshCurrentView();
}

bool FileManagerWindow::copyPath(const QString &source, const QString &destination, QString &error)
{
    const QString suffix = QStringLiteral(".7zqt-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    const QString stagingPath = destination + suffix;
    const QString backupPath = destination + suffix + QStringLiteral("-backup");
    if (!copyIntoEmptyPath(source, stagingPath, error)) {
        if (QFileInfo::exists(stagingPath) || QFileInfo(stagingPath).isSymLink()) {
            QString cleanupError;
            if (!removePath(stagingPath, cleanupError))
                error += QStringLiteral("\nCleanup failed: %1").arg(cleanupError);
        }
        return false;
    }

    const bool destinationExists = QFileInfo::exists(destination)
        || QFileInfo(destination).isSymLink();
    if (destinationExists && !renameFilesystemPath(destination, backupPath)) {
        QString cleanupError;
        const bool cleaned = removePath(stagingPath, cleanupError);
        error = QStringLiteral("Could not preserve the existing destination: %1").arg(destination);
        if (!cleaned)
            error += QStringLiteral("\nCleanup failed: %1").arg(cleanupError);
        return false;
    }

    if (!renameFilesystemPath(stagingPath, destination)) {
        const bool restored = !destinationExists || renameFilesystemPath(backupPath, destination);
        QString cleanupError;
        const bool cleaned = removePath(stagingPath, cleanupError);
        error = QStringLiteral("Could not move copied item into place: %1").arg(destination);
        if (!restored)
            error += QStringLiteral("\nThe previous destination remains at %1").arg(backupPath);
        if (!cleaned)
            error += QStringLiteral("\nCleanup failed: %1").arg(cleanupError);
        return false;
    }

    if (destinationExists && !removePath(backupPath, error))
        return false;
    return true;
}

bool FileManagerWindow::removePath(const QString &path, QString &error)
{
    const QFileInfo info(path);
    if (info.isSymLink() || !info.isDir()) {
        if (QFile::remove(path))
            return true;
        error = QStringLiteral("Could not remove %1").arg(path);
        return false;
    }

    QDir dir(path);
    const QFileInfoList children = dir.entryInfoList(
        QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System);
    for (const QFileInfo &child : children) {
        if (!removePath(child.filePath(), error))
            return false;
    }
    if (dir.rmdir(path))
        return true;
    error = QStringLiteral("Could not remove directory %1").arg(path);
    return false;
}

void FileManagerWindow::showProperties()
{
    const QModelIndexList rows = m_view->selectionModel()->selectedRows(0);
    if (rows.isEmpty())
        return;

    QStringList details;
    for (const QModelIndex &index : rows) {
        if (m_archivePath.isEmpty()) {
            if (index.data(FileSystemViewModel::ParentEntryRole).toBool())
                continue;
            const QModelIndex sourceIndex = m_fileSystemViewModel->mapToSource(index);
            const QFileInfo info(m_fileSystemModel->filePath(sourceIndex));
            details.append(QStringLiteral("%1\nType: %2\nSize: %3\nModified: %4\nPermissions: %5")
                               .arg(info.absoluteFilePath(),
                                    info.isDir() ? QStringLiteral("Folder") : QStringLiteral("File"),
                                    info.isDir() ? QStringLiteral("—") : formatSize(info.size()),
                                    info.lastModified().toString(Qt::ISODate),
                                    info.permissions() & QFileDevice::ReadOwner
                                        ? QStringLiteral("Readable")
                                        : QStringLiteral("Restricted")));
        } else {
            details.append(QStringLiteral("%1\nArchive: %2\nSize: %3\nModified: %4\nAttributes: %5")
                               .arg(index.data(MemberPathRole).toString(), m_archivePath,
                                    index.siblingAtColumn(1).data().toString(),
                                    index.siblingAtColumn(2).data().toString(),
                                    index.siblingAtColumn(3).data().toString()));
        }
    }
    if (details.isEmpty())
        return;
    QMessageBox::information(this, QStringLiteral("Properties"),
                             details.join(QStringLiteral("\n\n")));
}

void FileManagerWindow::renameSelected()
{
    const QStringList paths = selectedFilePaths();
    if (paths.size() != 1 || !m_archivePath.isEmpty())
        return;
    const QString source = paths.constFirst();
    const QFileInfo info(source);
    bool accepted = false;
    const QString newName = QInputDialog::getText(
        this, QStringLiteral("Rename"), QStringLiteral("New name:"),
        QLineEdit::Normal, info.fileName(), &accepted);
    if (!accepted || newName.isEmpty() || newName == info.fileName())
        return;
    if (QFileInfo(newName).fileName() != newName) {
        QMessageBox::warning(this, QStringLiteral("Invalid name"),
                             QStringLiteral("Enter a name, not a path."));
        return;
    }
    const QString destination = QDir(info.absolutePath()).filePath(newName);
    if (QFileInfo::exists(destination) || QFileInfo(destination).isSymLink()) {
        QMessageBox::warning(this, QStringLiteral("Name already exists"),
                             QStringLiteral("An item named %1 already exists.").arg(newName));
        return;
    }
    if (!renameFilesystemPath(source, destination)) {
        QMessageBox::critical(this, QStringLiteral("Rename failed"),
                              QStringLiteral("Could not rename %1").arg(source));
        return;
    }
    refreshCurrentView();
}

void FileManagerWindow::createFolder()
{
    if (!m_archivePath.isEmpty())
        return;
    bool accepted = false;
    const QString name = QInputDialog::getText(
        this, QStringLiteral("New folder"), QStringLiteral("Folder name:"),
        QLineEdit::Normal, QString(), &accepted);
    if (!accepted || name.isEmpty())
        return;
    if (QFileInfo(name).fileName() != name || name == QStringLiteral(".")
        || name == QStringLiteral("..")) {
        QMessageBox::warning(this, QStringLiteral("Invalid name"),
                             QStringLiteral("Enter a folder name, not a path."));
        return;
    }
    const QString path = QDir(currentFileSystemPath()).filePath(name);
    if (!QDir().mkdir(path)) {
        QMessageBox::critical(this, QStringLiteral("Create folder failed"),
                              QStringLiteral("Could not create %1").arg(path));
        return;
    }
    refreshCurrentView();
}
