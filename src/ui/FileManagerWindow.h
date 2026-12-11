#pragma once

#include "../archive/SevenZipBackend.h"

#include <QFileSystemModel>
#include <QMainWindow>
#include <QPointer>
#include <QStandardItemModel>
#include <QStringList>
#include <functional>

#include <atomic>
#include <memory>

class QAction;
class QItemSelectionModel;
class QCloseEvent;
class QLabel;
class QLineEdit;
class QProgressDialog;
class QTreeView;
class FileSystemViewModel;
template <typename T> class QFutureWatcher;

class FileManagerWindow : public QMainWindow
{
public:
    explicit FileManagerWindow(QWidget *parent = nullptr);

private:
    enum ItemRole {
        MemberPathRole = Qt::UserRole + 1,
        IsDirectoryRole,
        IsSafeRole
    };

    QFileSystemModel *m_fileSystemModel = nullptr;
    FileSystemViewModel *m_fileSystemViewModel = nullptr;
    QStandardItemModel *m_archiveModel = nullptr;
    QTreeView *m_view = nullptr;
    QLineEdit *m_location = nullptr;
    QLabel *m_selectionStatus = nullptr;
    QAction *m_addAction = nullptr;
    QAction *m_extractAction = nullptr;
    QAction *m_testAction = nullptr;
    QAction *m_copyAction = nullptr;
    QAction *m_moveAction = nullptr;
    QAction *m_deleteAction = nullptr;
    QAction *m_infoAction = nullptr;
    QAction *m_renameAction = nullptr;
    QAction *m_newFolderAction = nullptr;
    QAction *m_upAction = nullptr;
    QAction *m_refreshAction = nullptr;
    QPointer<QProgressDialog> m_progress;
    QPointer<QItemSelectionModel> m_connectedSelectionModel;
    std::shared_ptr<std::atomic_bool> m_operationCancellation;
    bool m_operationRunning = false;
    bool m_passwordPromptActive = false;
    QString m_archivePath;
    QStringList m_nestedArchiveMembers;
    ArchiveLocation m_cachedPasswordLocation;
    QString m_cachedArchivePassword;
    bool m_hasCachedArchivePassword = false;
    QString m_archivePrefix;
    QVector<ArchiveEntry> m_archiveEntries;
    bool m_archiveHasUnsafePaths = false;

    void createActions();
    void createLayout();
    void refreshActionState();
    void navigateTo(const QString &path);
    void navigateUp();
    void openFile(const QString &path);
    void openArchive(const QString &path);
    void openArchive(const ArchiveLocation &location);
    void clearCachedPassword();
    ArchiveLocation currentArchiveLocation() const;
    SevenZipBackend::PasswordCallback passwordCallback(const ArchiveLocation &location) const;
    void showArchiveFolder(const QString &prefix);
    void refreshCurrentView();
    QStringList selectedFilePaths() const;
    QStringList selectedArchivePaths() const;
    QString currentFileSystemPath() const;
    void runArchiveOperation(
        const QString &message,
        const std::function<ArchiveOperationResult(
            const std::atomic_bool &, const SevenZipBackend::ProgressCallback &)> &operation,
        const std::function<void(const ArchiveOperationResult &)> &completion);
    void addToArchive();
    void extractArchive();
    void extractArchivesTo(const QStringList &archives, const QString &destination, int index = 0);
    void testArchive();
    void testArchives(const QStringList &archives, int index = 0);
    void deleteSelected();
    void copyOrMoveSelected(bool move);
    void copySelectedTo(const QString &destination, bool move);
    bool copyPath(const QString &source, const QString &destination, QString &error);
    bool removePath(const QString &path, QString &error);
    void showProperties();
    void renameSelected();
    void createFolder();
    void updateStatus();
    void connectSelectionModel();
    void closeEvent(QCloseEvent *event) override;
};
