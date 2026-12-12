#include "FileManagerWindow.h"
#include "FileManagerWindowUtils.h"
#include "FileSystemViewModel.h"

#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QInputDialog>
#include <QLineEdit>
#include <QMessageBox>
#include <QMetaObject>
#include <QPointer>
#include <QProgressDialog>
#include <QStatusBar>

#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>

using namespace FileManagerWindowUtils;

void FileManagerWindow::runArchiveOperation(
    const QString &message,
    const std::function<ArchiveOperationResult(
        const std::atomic_bool &, const SevenZipBackend::ProgressCallback &)> &operation,
    const std::function<void(const ArchiveOperationResult &)> &completion)
{
    struct PendingProgress {
        std::mutex mutex;
        quint64 completed = 0;
        quint64 total = 0;
        bool queued = false;
    };

    auto canceled = std::make_shared<std::atomic_bool>(false);
    auto pendingProgress = std::make_shared<PendingProgress>();
    auto *progress = new QProgressDialog(message, QStringLiteral("Cancel"), 0, 0, this);
    progress->setWindowModality(Qt::WindowModal);
    progress->setMinimumDuration(0);
    progress->setAutoClose(false);
    progress->setAutoReset(false);
    progress->show();
    m_progress = progress;
    m_operationRunning = true;
    m_operationCancellation = canceled;
    connect(progress, &QProgressDialog::canceled, this, [canceled] {
        canceled->store(true, std::memory_order_relaxed);
    });

    QPointer<FileManagerWindow> guard(this);
    QPointer<QProgressDialog> progressGuard(progress);
    auto *watcher = new QFutureWatcher<ArchiveOperationResult>(this);
    connect(watcher, &QFutureWatcher<ArchiveOperationResult>::finished, this,
            [this, watcher, progress, completion] {
        const ArchiveOperationResult result = watcher->result();
        m_operationRunning = false;
        m_operationCancellation.reset();
        m_progress = nullptr;
        progress->close();
        progress->deleteLater();
        watcher->deleteLater();
        if (result.canceled)
            statusBar()->showMessage(QStringLiteral("Canceled. Partial operation results may remain."),
                                     8000);
        else
            completion(result);
        refreshActionState();
    });

    watcher->setFuture(QtConcurrent::run(
        [operation, canceled, guard, progressGuard, pendingProgress] {
        const SevenZipBackend::ProgressCallback report =
            [guard, progressGuard, pendingProgress](quint64 completed, quint64 total) {
            if (!guard)
                return;
            bool queueUpdate = false;
            {
                std::lock_guard<std::mutex> lock(pendingProgress->mutex);
                pendingProgress->completed = completed;
                pendingProgress->total = total;
                if (!pendingProgress->queued) {
                    pendingProgress->queued = true;
                    queueUpdate = true;
                }
            }
            if (!queueUpdate)
                return;
            QMetaObject::invokeMethod(
                guard, [guard, progressGuard, pendingProgress] {
                    quint64 latestCompleted = 0;
                    quint64 latestTotal = 0;
                    {
                        std::lock_guard<std::mutex> lock(pendingProgress->mutex);
                        latestCompleted = pendingProgress->completed;
                        latestTotal = pendingProgress->total;
                        pendingProgress->queued = false;
                    }
                    if (!guard || guard->m_passwordPromptActive || !progressGuard)
                        return;
                    if (!latestTotal) {
                        progressGuard->setRange(0, 0);
                        return;
                    }
                    progressGuard->setRange(0, 1000);
                    const long double ratio =
                        static_cast<long double>(latestCompleted) * 1000.0L
                        / static_cast<long double>(latestTotal);
                    progressGuard->setValue(static_cast<int>(std::min(1000.0L, ratio)));
                }, Qt::QueuedConnection);
        };
        return operation(*canceled, report);
    }));
    statusBar()->showMessage(message);
    refreshActionState();
}

void FileManagerWindow::addToArchive()
{
    QStringList files = selectedFilePaths();
    if (files.isEmpty())
        files = QFileDialog::getOpenFileNames(this, QStringLiteral("Select files to archive"),
                                               currentFileSystemPath());
    if (files.isEmpty())
        return;

    QString archive = QFileDialog::getSaveFileName(
        this, QStringLiteral("Create archive"), currentFileSystemPath() + QStringLiteral("/archive.7z"),
        QStringLiteral("7z archive (*.7z);;ZIP archive (*.zip);;TAR archive (*.tar);;"
                       "GZip archive (*.gz);;BZip2 archive (*.bz2);;XZ archive (*.xz);;All files (*)"));
    if (archive.isEmpty())
        return;
    if (QFileInfo(archive).suffix().isEmpty())
        archive += QStringLiteral(".7z");
    archive = QFileInfo(archive).absoluteFilePath();
    const QString archiveType = archiveTypeForPath(archive);
    if (archiveType.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("Unsupported archive type"),
                             QStringLiteral("This build can create .7z, .zip, .tar, .gz, .bz2, "
                                            "and .xz archives. It does not create RAR archives "
                                            "or compressed TAR files."));
        return;
    }
    if ((archiveType == QStringLiteral("gzip")
         || archiveType == QStringLiteral("bzip2")
         || archiveType == QStringLiteral("xz"))
        && files.size() != 1) {
        QMessageBox::warning(this, QStringLiteral("Select one file"),
                             QStringLiteral("GZip, BZip2, and XZ create single-file streams. "
                                            "Select exactly one input."));
        return;
    }

    QString archivePassword;
    if (archiveType == QStringLiteral("7z") || archiveType == QStringLiteral("zip")) {
        const QMessageBox::StandardButton protectArchive = QMessageBox::question(
            this, QStringLiteral("Protect archive"),
            QStringLiteral("Would you like to protect this archive with a password?"),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (protectArchive == QMessageBox::Yes) {
            bool accepted = false;
            archivePassword = QInputDialog::getText(
                this, QStringLiteral("Archive password"), QStringLiteral("Password:"),
                QLineEdit::Password, QString(), &accepted);
            if (!accepted)
                return;
            if (archivePassword.isEmpty()) {
                QMessageBox::warning(this, QStringLiteral("Invalid password"),
                                     QStringLiteral("The password cannot be empty."));
                return;
            }
            const QString confirmation = QInputDialog::getText(
                this, QStringLiteral("Confirm archive password"),
                QStringLiteral("Re-enter the password:"), QLineEdit::Password,
                QString(), &accepted);
            if (!accepted)
                return;
            if (confirmation != archivePassword) {
                QMessageBox::warning(this, QStringLiteral("Passwords do not match"),
                                     QStringLiteral("The passwords did not match."));
                return;
            }
        }
    }

    QString commonDirectory = QFileInfo(files.constFirst()).absolutePath();
    for (const QString &file : files) {
        const QString fileDirectory = QFileInfo(file).absolutePath();
        while (commonDirectory != fileDirectory
               && !isSameOrChildPath(commonDirectory, fileDirectory)) {
            const QString parent = QFileInfo(commonDirectory).absolutePath();
            if (parent == commonDirectory)
                break;
            commonDirectory = parent;
        }
    }

    runArchiveOperation(
        QStringLiteral("Creating archive..."),
        [archive, files, commonDirectory, archiveType, archivePassword](
            const std::atomic_bool &cancel, const SevenZipBackend::ProgressCallback &progress) {
            return SevenZipBackend::createArchive(archive, files, commonDirectory, archiveType,
                                                  cancel, progress, archivePassword);
        },
        [this, archive](const ArchiveOperationResult &result) {
        if (!result.success) {
            QMessageBox::critical(this, QStringLiteral("Archive creation failed"),
                                  result.error);
            return;
        }
        statusBar()->showMessage(QStringLiteral("Created %1").arg(archive), 5000);
        refreshCurrentView();
    });
}

void FileManagerWindow::extractArchive()
{
    if (m_archivePath.isEmpty()) {
        QStringList archives;
        for (const QString &path : selectedFilePaths()) {
            if (QFileInfo(path).isFile() && isArchiveFile(path))
                archives.append(path);
        }
        if (archives.isEmpty()) {
            archives = QFileDialog::getOpenFileNames(
                this, QStringLiteral("Select archives to extract"), currentFileSystemPath(),
                QStringLiteral("Archives (*.7z *.zip *.rar *.tar *.gz *.bz2 *.xz *.cab *.iso);;"
                               "All files (*)"));
        }
        if (archives.isEmpty())
            return;
        const QString destination = QFileDialog::getExistingDirectory(
            this, QStringLiteral("Extract to"), currentFileSystemPath(),
            QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);
        if (!destination.isEmpty())
            extractArchivesTo(archives, destination);
        return;
    }

    if (m_archiveHasUnsafePaths) {
        QMessageBox::critical(this, QStringLiteral("Unsafe archive paths"),
                              QStringLiteral("Extraction was disabled because this archive "
                                             "contains absolute paths or parent-directory references."));
        return;
    }

    QStringList members = selectedArchivePaths();
    if (members.isEmpty() && !m_archivePrefix.isEmpty())
        members.append(m_archivePrefix);
    if (members.size() == 1) {
        const QString member = members.constFirst();
        const auto entry = std::find_if(m_archiveEntries.cbegin(), m_archiveEntries.cend(),
                                        [&member](const ArchiveEntry &candidate) {
            return cleanMemberPath(candidate.path) == cleanMemberPath(member);
        });
        if (entry != m_archiveEntries.cend() && !entry->isDirectory) {
            const QString suggestedPath =
                QDir::home().filePath(QFileInfo(member).fileName());
            const QString destinationFile = QFileDialog::getSaveFileName(
                this, QStringLiteral("Extract file"), suggestedPath);
            if (destinationFile.isEmpty())
                return;
            if (!SevenZipBackend::isSafeMemberPath(member)) {
                QMessageBox::critical(
                    this, QStringLiteral("Unsafe archive path"),
                    QStringLiteral("The selected entry cannot be extracted safely."));
                return;
            }

            const ArchiveLocation location = currentArchiveLocation();
            const SevenZipBackend::PasswordCallback password = passwordCallback(location);
            runArchiveOperation(
                QStringLiteral("Extracting file..."),
                [location, member, destinationFile, password](
                    const std::atomic_bool &cancel,
                    const SevenZipBackend::ProgressCallback &progress) {
                    return SevenZipBackend::extractArchiveMemberToFile(
                        location, member, destinationFile, cancel, progress, password);
                },
                [this, destinationFile](const ArchiveOperationResult &result) {
                    if (!result.success) {
                        QMessageBox::critical(this, QStringLiteral("Extraction failed"),
                                              result.error);
                        return;
                    }
                    QMessageBox::information(
                        this, QStringLiteral("Extraction complete"),
                        QStringLiteral("File was extracted to %1").arg(destinationFile));
                });
            return;
        }
    }

    const QString destination = QFileDialog::getExistingDirectory(
        this, QStringLiteral("Extract to"), QDir::homePath(),
        QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);
    if (destination.isEmpty())
        return;

    for (const QString &member : members) {
        if (!SevenZipBackend::isSafeMemberPath(member)) {
            QMessageBox::critical(this, QStringLiteral("Unsafe archive path"),
                                  QStringLiteral("The selected entry cannot be extracted safely."));
            return;
        }
    }
    const ArchiveLocation location = currentArchiveLocation();
    const SevenZipBackend::PasswordCallback password = passwordCallback(location);
    runArchiveOperation(
        QStringLiteral("Extracting archive..."),
        [location, destination, members, password](
            const std::atomic_bool &cancel, const SevenZipBackend::ProgressCallback &progress) {
            return SevenZipBackend::extractArchive(
                location, destination, members, cancel, progress, password);
        },
        [this, destination](const ArchiveOperationResult &result) {
        if (!result.success) {
            QMessageBox::critical(this, QStringLiteral("Extraction failed"),
                                  result.error);
            return;
        }
        QMessageBox::information(this, QStringLiteral("Extraction complete"),
                                 QStringLiteral("Files were extracted to %1").arg(destination));
    });
}

void FileManagerWindow::extractArchivesTo(const QStringList &archives, const QString &destination,
                                          int index)
{
    if (index >= archives.size()) {
        statusBar()->showMessage(QStringLiteral("Extraction finished"), 5000);
        return;
    }

    const QString archive = archives.at(index);
    const ArchiveLocation location{QFileInfo(archive).absoluteFilePath(), {}};
    const SevenZipBackend::PasswordCallback password = passwordCallback(location);
    runArchiveOperation(
        QStringLiteral("Extracting %1...").arg(QFileInfo(archive).fileName()),
        [archive, destination, password](
            const std::atomic_bool &cancel, const SevenZipBackend::ProgressCallback &progress) {
            return SevenZipBackend::extractArchive(
                archive, destination, {}, cancel, progress, password);
        },
        [this, archives, destination, index, archive](const ArchiveOperationResult &result) {
        if (!result.success) {
            QMessageBox::critical(this, QStringLiteral("Extraction failed"),
                                  QStringLiteral("%1\n\n%2").arg(archive, result.error));
            return;
        }
        extractArchivesTo(archives, destination, index + 1);
    });
}

void FileManagerWindow::testArchive()
{
    if (m_archivePath.isEmpty()) {
        QStringList archives;
        for (const QString &path : selectedFilePaths()) {
            if (QFileInfo(path).isFile() && isArchiveFile(path))
                archives.append(path);
        }
        if (archives.isEmpty()) {
            archives = QFileDialog::getOpenFileNames(
                this, QStringLiteral("Select archives to test"), currentFileSystemPath(),
                QStringLiteral("Archives (*.7z *.zip *.rar *.tar *.gz *.bz2 *.xz *.cab *.iso);;"
                               "All files (*)"));
        }
        testArchives(archives);
        return;
    }

    const ArchiveLocation location = currentArchiveLocation();
    const QStringList members = selectedArchivePaths();
    const SevenZipBackend::PasswordCallback password = passwordCallback(location);
    runArchiveOperation(
        QStringLiteral("Testing archive..."),
        [location, members, password](
            const std::atomic_bool &cancel, const SevenZipBackend::ProgressCallback &progress) {
            return SevenZipBackend::testArchive(location, members, cancel, progress, password);
        },
        [this](const ArchiveOperationResult &result) {
        if (result.success) {
            QMessageBox::information(this, QStringLiteral("Archive test"),
                                     QStringLiteral("Everything is Ok"));
        } else {
            QMessageBox::critical(this, QStringLiteral("Archive test failed"),
                                  result.error);
        }
    });
}

void FileManagerWindow::testArchives(const QStringList &archives, int index)
{
    if (index >= archives.size())
        return;
    const QString archive = archives.at(index);
    const ArchiveLocation location{QFileInfo(archive).absoluteFilePath(), {}};
    const SevenZipBackend::PasswordCallback password = passwordCallback(location);
    runArchiveOperation(
        QStringLiteral("Testing %1...").arg(QFileInfo(archive).fileName()),
        [archive, password](const std::atomic_bool &cancel,
                            const SevenZipBackend::ProgressCallback &progress) {
            return SevenZipBackend::testArchive(archive, {}, cancel, progress, password);
        },
        [this, archives, index, archive](const ArchiveOperationResult &result) {
        if (!result.success) {
            QMessageBox::critical(this, QStringLiteral("Archive test failed"),
                                  QStringLiteral("%1\n\n%2").arg(archive, result.error));
            return;
        }
        if (index + 1 < archives.size()) {
            testArchives(archives, index + 1);
            return;
        }
        QMessageBox::information(this, QStringLiteral("Archive test"),
                                 QStringLiteral("All selected archives passed the test."));
    });
}

void FileManagerWindow::deleteSelected()
{
    if (!m_archivePath.isEmpty()) {
        const QStringList members = selectedArchivePaths();
        if (members.isEmpty())
            return;
        if (!confirmNoDefault(this, QStringLiteral("Delete archive entries"),
                              QStringLiteral("Remove %1 selected item(s) from the archive?")
                                  .arg(members.size())))
            return;

        const ArchiveLocation location = currentArchiveLocation();
        const SevenZipBackend::PasswordCallback password = passwordCallback(location);
        runArchiveOperation(
            QStringLiteral("Updating archive..."),
            [location, members, password](
                const std::atomic_bool &cancel,
                const SevenZipBackend::ProgressCallback &progress) {
                return SevenZipBackend::removeEntries(
                    location, members, cancel, progress, password);
            },
            [this, location](const ArchiveOperationResult &result) {
            if (!result.success) {
                QMessageBox::critical(this, QStringLiteral("Archive update failed"),
                                      result.error);
                return;
            }
            openArchive(location);
        });
        return;
    }

    const QStringList paths = selectedFilePaths();
    if (paths.isEmpty())
        return;
    if (!confirmNoDefault(this, QStringLiteral("Delete files"),
                          QStringLiteral("Move %1 selected item(s) to the trash?")
                              .arg(paths.size())))
        return;

    QStringList errors;
    for (const QString &path : paths) {
        if (!QFile::moveToTrash(path))
            errors.append(QStringLiteral("Could not move to trash: %1").arg(path));
    }
    if (!errors.isEmpty())
        QMessageBox::warning(this, QStringLiteral("Some items could not be deleted"),
                             errors.join(QLatin1Char('\n')));
    refreshCurrentView();
}
