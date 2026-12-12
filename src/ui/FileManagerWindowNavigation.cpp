#include "FileManagerWindow.h"
#include "FileManagerWindowUtils.h"
#include "FileSystemViewModel.h"

#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QHeaderView>
#include <QInputDialog>
#include <QLineEdit>
#include <QMap>
#include <QMetaObject>
#include <QMessageBox>
#include <QProgressDialog>
#include <QSettings>
#include <QStatusBar>
#include <QStandardItemModel>
#include <QStyle>
#include <QTreeView>
#include <QUrl>

using namespace FileManagerWindowUtils;

namespace {
bool sameArchiveLocation(const ArchiveLocation &left, const ArchiveLocation &right)
{
    return QDir::cleanPath(QFileInfo(left.path).absoluteFilePath())
               == QDir::cleanPath(QFileInfo(right.path).absoluteFilePath())
        && left.nestedMembers == right.nestedMembers;
}
} // namespace

void FileManagerWindow::refreshActionState()
{
    const bool running = m_operationRunning;
    const bool inArchive = !m_archivePath.isEmpty();
    const int selected = inArchive ? selectedArchivePaths().size()
                                   : selectedFilePaths().size();
    const bool hasArchiveCore = SevenZipBackend::isAvailable();
    bool selectedArchivesOnly = selected > 0;
    if (!inArchive) {
        for (const QString &path : selectedFilePaths())
            selectedArchivesOnly &= QFileInfo(path).isFile() && isArchiveFile(path);
    }
    m_addAction->setEnabled(!running && hasArchiveCore && !inArchive);
    m_extractAction->setEnabled(!running && hasArchiveCore
                                && ((inArchive && !m_archiveHasUnsafePaths)
                                    || (!inArchive && selectedArchivesOnly)));
    m_testAction->setEnabled(!running && hasArchiveCore && (inArchive || selectedArchivesOnly));
    m_copyAction->setEnabled(!running && !inArchive && selected > 0);
    m_moveAction->setEnabled(!running && !inArchive && selected > 0);
    m_deleteAction->setEnabled(!running && selected > 0);
    m_infoAction->setEnabled(!running && selected > 0);
    m_renameAction->setEnabled(!running && !inArchive && selected == 1);
    m_newFolderAction->setEnabled(!running && !inArchive);
    m_upAction->setEnabled(!running);
    m_refreshAction->setEnabled(!running);
    m_view->setEnabled(!running);
    m_location->setEnabled(!running);
}

void FileManagerWindow::navigateTo(const QString &path)
{
    const QFileInfo info(path);
    if (info.isDir()) {
        SevenZipBackend::clearTemporaryArchiveCache();
        clearCachedPassword();
        m_archivePath.clear();
        m_nestedArchiveMembers.clear();
        m_archivePrefix.clear();
        m_archiveEntries.clear();
        m_archiveHasUnsafePaths = false;
        m_view->setModel(m_fileSystemViewModel);
        connectSelectionModel();
        const QModelIndex sourceRoot = m_fileSystemModel->index(info.absoluteFilePath());
        m_fileSystemViewModel->setRootSourceIndex(sourceRoot);
        m_view->setRootIndex(m_fileSystemViewModel->mapFromSource(sourceRoot));
        m_location->setText(QDir::toNativeSeparators(info.absoluteFilePath()));
        QSettings settings;
        settings.setValue(QStringLiteral("lastDirectory"), info.absoluteFilePath());
        updateStatus();
        refreshActionState();
        return;
    }
    if (info.isFile() && isArchiveFile(path)) {
        openArchive(info.absoluteFilePath());
        return;
    }

    m_location->setText(QDir::toNativeSeparators(
        m_archivePath.isEmpty() ? currentFileSystemPath() : m_archivePath));
    statusBar()->showMessage(QStringLiteral("Not a folder or supported archive: %1").arg(path), 5000);
}

void FileManagerWindow::navigateUp()
{
    if (!m_archivePath.isEmpty()) {
        if (!m_archivePrefix.isEmpty()) {
            const qsizetype separator = m_archivePrefix.lastIndexOf(QLatin1Char('/'));
            showArchiveFolder(separator < 0 ? QString() : m_archivePrefix.left(separator));
        } else if (!m_nestedArchiveMembers.isEmpty()) {
            m_nestedArchiveMembers.removeLast();
            openArchive(currentArchiveLocation());
        } else {
            navigateTo(QFileInfo(m_archivePath).absolutePath());
        }
        return;
    }

    const QString currentPath = currentFileSystemPath();
    const QString parent = QFileInfo(currentPath).absolutePath();
    if (parent != currentPath)
        navigateTo(parent);
}

void FileManagerWindow::openFile(const QString &path)
{
    if (isArchiveFile(path)) {
        openArchive(path);
        return;
    }
    if (!QDesktopServices::openUrl(QUrl::fromLocalFile(path)))
        QMessageBox::warning(this, QStringLiteral("Open file"),
                             QStringLiteral("No application could open %1").arg(path));
}

void FileManagerWindow::openArchive(const QString &path)
{
    openArchive(ArchiveLocation{QFileInfo(path).absoluteFilePath(), {}});
}

ArchiveLocation FileManagerWindow::currentArchiveLocation() const
{
    return {m_archivePath, m_nestedArchiveMembers};
}

void FileManagerWindow::clearCachedPassword()
{
    m_cachedArchivePassword.fill(QChar(u'\0'));
    m_cachedArchivePassword.clear();
    m_cachedPasswordLocation = {};
    m_hasCachedArchivePassword = false;
}

SevenZipBackend::PasswordCallback FileManagerWindow::passwordCallback(
    const ArchiveLocation &location) const
{
    QPointer<FileManagerWindow> guard(const_cast<FileManagerWindow *>(this));
    ArchiveLocation passwordLocation = location;
    passwordLocation.path = QFileInfo(location.path).absoluteFilePath();
    const bool locationMatches = m_hasCachedArchivePassword
        && sameArchiveLocation(m_cachedPasswordLocation, passwordLocation);
    const std::optional<QString> cachedPassword = locationMatches
        ? std::optional<QString>(m_cachedArchivePassword) : std::nullopt;
    auto triedCachedPassword = std::make_shared<bool>(false);

    return [guard, passwordLocation, cachedPassword, triedCachedPassword]() mutable
               -> std::optional<QString> {
        if (!guard)
            return std::nullopt;
        if (!*triedCachedPassword) {
            *triedCachedPassword = true;
            if (cachedPassword)
                return cachedPassword;
        }

        std::optional<QString> password;
        const bool invoked = QMetaObject::invokeMethod(
            guard,
            [&password, guard, passwordLocation] {
                if (!guard)
                    return;
                guard->m_passwordPromptActive = true;
                QPointer<QProgressDialog> progress = guard->m_progress;
                const bool resumeProgress = progress && progress->isVisible();
                if (progress) {
                    // stop QProgressDialog's own show timer during the nested password dialog.
                    progress->reset();
                    progress->hide();
                }
                bool accepted = false;
                const QString value = QInputDialog::getText(
                    guard, QStringLiteral("Archive password"),
                    QStringLiteral("Enter the password for this archive:"),
                    QLineEdit::Password, QString(), &accepted);
                if (accepted) {
                    password = value;
                    guard->m_cachedPasswordLocation = passwordLocation;
                    guard->m_cachedArchivePassword = value;
                    guard->m_hasCachedArchivePassword = true;
                }
                if (guard) {
                    guard->m_passwordPromptActive = false;
                    if (accepted && resumeProgress && progress && guard->m_operationRunning)
                        progress->show();
                }
            },
            Qt::BlockingQueuedConnection);
        return invoked ? password : std::nullopt;
    };
}

void FileManagerWindow::openArchive(const ArchiveLocation &location)
{
    if (m_operationRunning)
        return;
    if (!m_archivePath.isEmpty()
        && QDir::cleanPath(QFileInfo(m_archivePath).absoluteFilePath())
            != QDir::cleanPath(QFileInfo(location.path).absoluteFilePath()))
        SevenZipBackend::clearTemporaryArchiveCache();
    if (m_hasCachedArchivePassword
        && !sameArchiveLocation(m_cachedPasswordLocation, location))
        clearCachedPassword();
    const bool reopeningCurrentLocation = !m_archivePath.isEmpty()
        && sameArchiveLocation(currentArchiveLocation(), location);
    const QString prefix = reopeningCurrentLocation ? m_archivePrefix : QString();
    const SevenZipBackend::PasswordCallback password = passwordCallback(location);
    runArchiveOperation(
        QStringLiteral("Reading archive contents..."),
        [location, password](const std::atomic_bool &cancel,
                             const SevenZipBackend::ProgressCallback &progress) {
            ArchiveOperationResult result;
            result.success = SevenZipBackend::listArchive(
                location, result.entries, result.error, cancel, progress, password);
            result.canceled = cancel.load(std::memory_order_relaxed);
            return result;
        },
        [this, location, prefix](const ArchiveOperationResult &result) {
        if (!result.success) {
            QMessageBox::warning(this, QStringLiteral("Cannot open archive"), result.error);
            return;
        }

        m_archiveEntries = result.entries;
        m_archiveHasUnsafePaths = false;
        for (const ArchiveEntry &entry : m_archiveEntries)
            m_archiveHasUnsafePaths |= !entry.safePath;
        m_archivePath = location.path;
        m_nestedArchiveMembers = location.nestedMembers;
        m_archivePrefix = prefix;
        m_view->setModel(m_archiveModel);
        connectSelectionModel();
        showArchiveFolder(prefix);
        if (m_archiveHasUnsafePaths)
            statusBar()->showMessage(
                QStringLiteral("Archive contains unsafe paths; extraction is disabled."), 10000);
        refreshActionState();
    });
}

void FileManagerWindow::showArchiveFolder(const QString &prefix)
{
    m_archivePrefix = cleanMemberPath(prefix);
    m_archiveModel->removeRows(0, m_archiveModel->rowCount());
    m_archiveModel->setHorizontalHeaderLabels({
        QStringLiteral("Name"), QStringLiteral("Size"), QStringLiteral("Modified"),
        QStringLiteral("Attributes"), QStringLiteral("CRC")
    });

    QMap<QString, ArchiveEntry> children;
    const QString prefixWithSlash = m_archivePrefix.isEmpty()
        ? QString() : m_archivePrefix + QLatin1Char('/');
    for (const ArchiveEntry &entry : m_archiveEntries) {
        const QString member = cleanMemberPath(entry.path);
        if (!entry.safePath || (!m_archivePrefix.isEmpty()
                                && !member.startsWith(prefixWithSlash)))
            continue;
        const QString relative = m_archivePrefix.isEmpty()
            ? member : member.mid(prefixWithSlash.size());
        if (relative.isEmpty())
            continue;

        const qsizetype slash = relative.indexOf(QLatin1Char('/'));
        const QString childName = slash < 0 ? relative : relative.left(slash);
        ArchiveEntry &child = children[childName];
        child.path = m_archivePrefix.isEmpty()
            ? childName : prefixWithSlash + childName;
        if (slash >= 0 || entry.isDirectory) {
            child.isDirectory = true;
        } else {
            child.size = entry.size;
            child.modified = entry.modified;
            child.attributes = entry.attributes;
            child.crc = entry.crc;
            child.safePath = entry.safePath;
        }
    }

    for (auto it = children.cbegin(); it != children.cend(); ++it) {
        const ArchiveEntry &entry = it.value();
        auto *name = new QStandardItem(it.key());
        name->setIcon(style()->standardIcon(entry.isDirectory
                                                ? QStyle::SP_DirIcon : QStyle::SP_FileIcon));
        name->setData(entry.path, MemberPathRole);
        name->setData(entry.isDirectory, IsDirectoryRole);
        name->setData(entry.safePath, IsSafeRole);
        auto *size = new QStandardItem(entry.isDirectory ? QString() : formatSize(entry.size));
        size->setData(QVariant::fromValue<qulonglong>(entry.size), Qt::UserRole);
        auto *modified = new QStandardItem(entry.modified);
        auto *attributes = new QStandardItem(entry.attributes);
        auto *crc = new QStandardItem(entry.crc);
        m_archiveModel->appendRow({name, size, modified, attributes, crc});
    }

    m_archiveModel->sort(m_view->header()->sortIndicatorSection(),
                         m_view->header()->sortIndicatorOrder());
    m_view->setRootIndex({});
    QString displayPath = m_archivePath;
    for (const QString &member : m_nestedArchiveMembers)
        displayPath += QStringLiteral("!/%1").arg(member);
    if (!m_archivePrefix.isEmpty())
        displayPath += QStringLiteral("/%1").arg(m_archivePrefix);
    m_location->setText(QDir::toNativeSeparators(displayPath));
    updateStatus();
    refreshActionState();
}

void FileManagerWindow::refreshCurrentView()
{
    if (!m_archivePath.isEmpty()) {
        openArchive(currentArchiveLocation());
        return;
    }
    const QString path = currentFileSystemPath();
    m_fileSystemModel->setRootPath(QString());
    m_fileSystemModel->setRootPath(path);
    const QModelIndex sourceRoot = m_fileSystemModel->index(path);
    m_fileSystemViewModel->setRootSourceIndex(sourceRoot);
    m_view->setRootIndex(m_fileSystemViewModel->mapFromSource(sourceRoot));
    updateStatus();
}

QStringList FileManagerWindow::selectedFilePaths() const
{
    QStringList paths;
    for (const QModelIndex &index : m_view->selectionModel()->selectedRows(0)) {
        paths.append(m_fileSystemModel->filePath(m_fileSystemViewModel->mapToSource(index)));
    }
    return paths;
}

QStringList FileManagerWindow::selectedArchivePaths() const
{
    QStringList paths;
    for (const QModelIndex &index : m_view->selectionModel()->selectedRows(0)) {
        const QString path = index.data(MemberPathRole).toString();
        if (!path.isEmpty())
            paths.append(path);
    }
    return paths;
}

QString FileManagerWindow::currentFileSystemPath() const
{
    return m_fileSystemModel->filePath(
        m_fileSystemViewModel->mapToSource(m_view->rootIndex()));
}
