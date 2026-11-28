#include "FileManagerWindow.h"

#include <QAbstractProxyModel>
#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QCloseEvent>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileIconProvider>
#include <QFileInfo>
#include <QFileSystemModel>
#include <QHeaderView>
#include <QInputDialog>
#include <QItemSelectionModel>
#include <QLabel>
#include <QLineEdit>
#include <QMetaObject>
#include <QMenuBar>
#include <QMessageBox>
#include <QProgressDialog>
#include <QFutureWatcher>
#include <QSettings>
#include <QStatusBar>
#include <QStyle>
#include <QToolBar>
#include <QToolButton>
#include <QTreeView>
#include <QUrl>
#include <QVBoxLayout>
#include <QDesktopServices>
#include <QUuid>
#include <QSet>
#include <QMap>

#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>

class FileSystemViewModel : public QAbstractProxyModel
{
public:
    static constexpr int ParentEntryRole = Qt::UserRole + 20;

    explicit FileSystemViewModel(QFileSystemModel *source, QObject *parent = nullptr)
        : QAbstractProxyModel(parent), m_fileSystemModel(source)
    {
        setSourceModel(source);
    }

    void setRootSourceIndex(const QModelIndex &index)
    {
        beginResetModel();
        m_rootSourceIndex = index;
        endResetModel();
    }

    void refresh()
    {
        beginResetModel();
        endResetModel();
    }

    bool hasParentEntry() const
    {
        if (!m_rootSourceIndex.isValid())
            return false;
        const QString path = QDir::cleanPath(m_fileSystemModel->filePath(m_rootSourceIndex));
        return path != QDir::cleanPath(QDir::rootPath());
    }

    QModelIndex mapToSource(const QModelIndex &proxyIndex) const override
    {
        if (!proxyIndex.isValid())
            return {};
        if (proxyIndex.internalId() == RootItem)
            return m_rootSourceIndex.siblingAtColumn(proxyIndex.column());
        if (proxyIndex.internalId() == ParentItem)
            return {};
        if (proxyIndex.internalId() == EntryItem) {
            const int sourceRow = proxyIndex.row() - parentEntryOffset();
            return sourceRow < 0
                ? QModelIndex()
                : sourceModel()->index(sourceRow, proxyIndex.column(), m_rootSourceIndex);
        }
        return {};
    }

    QModelIndex mapFromSource(const QModelIndex &sourceIndex) const override
    {
        if (!sourceIndex.isValid())
            return {};
        if (sourceIndex == m_rootSourceIndex)
            return createIndex(0, sourceIndex.column(), RootItem);
        if (sourceIndex.parent() != m_rootSourceIndex)
            return {};
        return createIndex(sourceIndex.row() + parentEntryOffset(),
                           sourceIndex.column(), EntryItem);
    }

    QModelIndex index(int row, int column, const QModelIndex &parent = {}) const override
    {
        if (!m_rootSourceIndex.isValid() || parent != rootProxyIndex()
            || column < 0 || column >= columnCount(parent) || row < 0 || row >= rowCount(parent))
            return {};
        if (hasParentEntry() && row == 0)
            return createIndex(row, column, ParentItem);
        return createIndex(row, column, EntryItem);
    }

    QModelIndex parent(const QModelIndex &child) const override
    {
        if (!child.isValid() || child.internalId() == RootItem)
            return {};
        return rootProxyIndex();
    }

    int rowCount(const QModelIndex &parent = {}) const override
    {
        if (!m_rootSourceIndex.isValid())
            return 0;
        if (!parent.isValid())
            return 0;
        if (parent != rootProxyIndex() || parent.column() != 0)
            return 0;
        return sourceModel()->rowCount(m_rootSourceIndex) + parentEntryOffset();
    }

    int columnCount(const QModelIndex &parent = {}) const override
    {
        if (parent.isValid() && parent != rootProxyIndex())
            return 0;
        return sourceModel() ? sourceModel()->columnCount(m_rootSourceIndex) : 0;
    }

    QVariant data(const QModelIndex &proxyIndex, int role = Qt::DisplayRole) const override
    {
        if (!proxyIndex.isValid())
            return {};
        if (proxyIndex.internalId() == ParentItem) {
            if (role == ParentEntryRole)
                return true;
            if (proxyIndex.column() == 0 && role == Qt::DisplayRole)
                return QStringLiteral("..");
            if (proxyIndex.column() == 0 && role == Qt::DecorationRole)
                return QApplication::style()->standardIcon(QStyle::SP_ArrowUp);
            return {};
        }
        return sourceModel()->data(mapToSource(proxyIndex), role);
    }

    bool setData(const QModelIndex &proxyIndex, const QVariant &value,
                 int role = Qt::EditRole) override
    {
        const QModelIndex sourceIndex = mapToSource(proxyIndex);
        return sourceIndex.isValid() && sourceModel()->setData(sourceIndex, value, role);
    }

    Qt::ItemFlags flags(const QModelIndex &proxyIndex) const override
    {
        if (!proxyIndex.isValid())
            return Qt::NoItemFlags;
        if (proxyIndex.internalId() == ParentItem)
            return Qt::ItemIsEnabled | Qt::ItemIsSelectable;
        return sourceModel()->flags(mapToSource(proxyIndex));
    }

    QVariant headerData(int section, Qt::Orientation orientation,
                        int role = Qt::DisplayRole) const override
    {
        return sourceModel()->headerData(section, orientation, role);
    }

    void sort(int column, Qt::SortOrder order = Qt::AscendingOrder) override
    {
        sourceModel()->sort(column, order);
    }

private:
    enum : quintptr {
        RootItem = 1,
        ParentItem,
        EntryItem
    };

    QFileSystemModel *m_fileSystemModel;
    QModelIndex m_rootSourceIndex;

    int parentEntryOffset() const
    {
        return hasParentEntry() ? 1 : 0;
    }

    QModelIndex rootProxyIndex() const
    {
        return m_rootSourceIndex.isValid() ? createIndex(0, 0, RootItem) : QModelIndex();
    }
};

namespace {

class StandardFileIconProvider : public QFileIconProvider
{
public:
    QIcon icon(IconType type) const override
    {
        if (type == QFileIconProvider::Folder)
            return QApplication::style()->standardIcon(QStyle::SP_DirIcon);
        if (type == QFileIconProvider::File)
            return QApplication::style()->standardIcon(QStyle::SP_FileIcon);
        return QFileIconProvider::icon(type);
    }

    QIcon icon(const QFileInfo &info) const override
    {
        return QApplication::style()->standardIcon(
            info.isDir() ? QStyle::SP_DirIcon : QStyle::SP_FileIcon);
    }
};

QAction *makeAction(QObject *parent, const QString &text, const QKeySequence &shortcut = {})
{
    auto *action = new QAction(text, parent);
    if (!shortcut.isEmpty())
        action->setShortcut(shortcut);
    return action;
}

QString formatSize(quint64 size)
{
    static const QStringList units = {
        QStringLiteral("B"), QStringLiteral("KiB"), QStringLiteral("MiB"),
        QStringLiteral("GiB"), QStringLiteral("TiB")
    };
    double value = static_cast<double>(size);
    qsizetype unit = 0;
    while (value >= 1024.0 && unit < units.size() - 1) {
        value /= 1024.0;
        ++unit;
    }
    return unit == 0 ? QStringLiteral("%1 B").arg(size)
                     : QStringLiteral("%1 %2").arg(value, 0, 'f', 1).arg(units.at(unit));
}

QString cleanMemberPath(QString path)
{
    path.replace(QLatin1Char('\\'), QLatin1Char('/'));
    while (path.startsWith(QStringLiteral("./")))
        path.remove(0, 2);
    while (path.endsWith(QLatin1Char('/')))
        path.chop(1);
    return path;
}

bool isSameOrChildPath(const QString &parent, const QString &path)
{
    const QString relative = QDir(parent).relativeFilePath(path);
    return relative == QStringLiteral(".")
        || (relative != QStringLiteral("..") && !relative.startsWith(QStringLiteral("../")));
}

bool confirmNoDefault(QWidget *parent, const QString &title, const QString &text)
{
    QMessageBox box(QMessageBox::Warning, title, text,
                    QMessageBox::Yes | QMessageBox::No, parent);
    box.setDefaultButton(QMessageBox::No);
    return box.exec() == QMessageBox::Yes;
}

bool isArchiveFile(const QString &path)
{
    const QString fileName = QFileInfo(path).fileName().toLower();
    if (fileName.endsWith(QStringLiteral(".7z.001"))
        || fileName.endsWith(QStringLiteral(".zip.001"))
        || fileName.endsWith(QStringLiteral(".tar.001")))
        return true;
    static const QSet<QString> extensions = {
        QStringLiteral("7z"), QStringLiteral("zip"), QStringLiteral("rar"),
        QStringLiteral("tar"), QStringLiteral("gz"), QStringLiteral("bz2"),
        QStringLiteral("xz"), QStringLiteral("zst"), QStringLiteral("cab"),
        QStringLiteral("iso"), QStringLiteral("wim"), QStringLiteral("arj"),
        QStringLiteral("lzh"), QStringLiteral("lzma"), QStringLiteral("cpio"),
        QStringLiteral("deb"), QStringLiteral("rpm"), QStringLiteral("vhd"),
        QStringLiteral("vhdx"), QStringLiteral("dmg"), QStringLiteral("tgz"),
        QStringLiteral("tbz2"), QStringLiteral("txz")
    };
    return extensions.contains(QFileInfo(fileName).suffix().toLower());
}

bool copyIntoEmptyPath(const QString &source, const QString &destination, QString &error)
{
    const QFileInfo sourceInfo(source);
    if (!sourceInfo.exists() && !sourceInfo.isSymLink()) {
        error = QStringLiteral("Source does not exist: %1").arg(source);
        return false;
    }

    if (sourceInfo.isSymLink()) {
        if (QFile::link(sourceInfo.symLinkTarget(), destination))
            return true;
        error = QStringLiteral("Could not copy symbolic link: %1").arg(source);
        return false;
    }

    if (!sourceInfo.isDir()) {
        if (!QFile::copy(source, destination)) {
            error = QStringLiteral("Could not copy %1 to %2").arg(source, destination);
            return false;
        }
        QFile::setPermissions(destination, sourceInfo.permissions());
        return true;
    }

    if (!QDir().mkdir(destination)) {
        error = QStringLiteral("Could not create directory: %1").arg(destination);
        return false;
    }
    const QFileInfoList children = QDir(source).entryInfoList(
        QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System);
    for (const QFileInfo &child : children) {
        if (!copyIntoEmptyPath(child.filePath(),
                               QDir(destination).filePath(child.fileName()), error))
            return false;
    }
    QFile::setPermissions(destination, sourceInfo.permissions());
    return true;
}

bool renameFilesystemPath(const QString &source, const QString &destination)
{
    const QFileInfo info(source);
    if (info.isDir() && !info.isSymLink())
        return QDir().rename(source, destination);
    return QFile::rename(source, destination);
}

QString archiveTypeForPath(const QString &path)
{
    const QString fileName = QFileInfo(path).fileName().toLower();
    const QString suffix = QFileInfo(fileName).suffix();
    if (suffix == QStringLiteral("7z"))
        return QStringLiteral("7z");
    if (suffix == QStringLiteral("zip"))
        return QStringLiteral("zip");
    if (suffix == QStringLiteral("tar"))
        return QStringLiteral("tar");
    if (suffix == QStringLiteral("gz") && !fileName.endsWith(QStringLiteral(".tar.gz")))
        return QStringLiteral("gzip");
    if (suffix == QStringLiteral("bz2") && !fileName.endsWith(QStringLiteral(".tar.bz2")))
        return QStringLiteral("bzip2");
    if (suffix == QStringLiteral("xz") && !fileName.endsWith(QStringLiteral(".tar.xz")))
        return QStringLiteral("xz");
    return suffix.isEmpty() ? QStringLiteral("7z") : QString();
}

} // namespace

FileManagerWindow::FileManagerWindow(QWidget *parent)
    : QMainWindow(parent)
{
    setWindowTitle(QStringLiteral("7zqt"));
    resize(1050, 700);
    createActions();
    createLayout();

    QSettings settings;
    restoreGeometry(settings.value(QStringLiteral("windowGeometry")).toByteArray());
    const QString initialPath = settings.value(QStringLiteral("lastDirectory"),
                                                QDir::homePath()).toString();
    navigateTo(QFileInfo(initialPath).isDir() ? initialPath : QDir::homePath());
    refreshActionState();
    if (!SevenZipBackend::isAvailable())
        statusBar()->showMessage(QStringLiteral("The linked 7-Zip archive core is unavailable."),
                                 10000);
}

void FileManagerWindow::createActions()
{
    auto *fileMenu = menuBar()->addMenu(QStringLiteral("&File"));
    auto *editMenu = menuBar()->addMenu(QStringLiteral("&Edit"));
    auto *viewMenu = menuBar()->addMenu(QStringLiteral("&View"));
    auto *toolsMenu = menuBar()->addMenu(QStringLiteral("&Tools"));
    auto *helpMenu = menuBar()->addMenu(QStringLiteral("&Help"));

    m_addAction = makeAction(this, QStringLiteral("&Add to archive..."));
    m_addAction->setIcon(style()->standardIcon(QStyle::SP_FileDialogNewFolder));
    m_extractAction = makeAction(this, QStringLiteral("&Extract..."));
    m_extractAction->setIcon(style()->standardIcon(QStyle::SP_DialogOpenButton));
    m_testAction = makeAction(this, QStringLiteral("&Test archive"));
    m_testAction->setIcon(style()->standardIcon(QStyle::SP_BrowserReload));
    fileMenu->addAction(m_addAction);
    fileMenu->addAction(m_extractAction);
    fileMenu->addAction(m_testAction);
    fileMenu->addSeparator();
    m_infoAction = makeAction(this, QStringLiteral("Properties"), QKeySequence(Qt::ALT | Qt::Key_Return));
    m_renameAction = makeAction(this, QStringLiteral("&Rename"), QKeySequence(Qt::Key_F2));
    m_newFolderAction = makeAction(this, QStringLiteral("New &folder"),
                                   QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_N));
    fileMenu->addAction(m_infoAction);
    fileMenu->addAction(m_renameAction);
    fileMenu->addAction(m_newFolderAction);
    auto *quitAction = makeAction(this, QStringLiteral("E&xit"), QKeySequence::Quit);
    fileMenu->addAction(quitAction);

    m_copyAction = makeAction(this, QStringLiteral("&Copy to..."), QKeySequence(Qt::Key_F5));
    m_moveAction = makeAction(this, QStringLiteral("&Move to..."), QKeySequence(Qt::Key_F6));
    m_deleteAction = makeAction(this, QStringLiteral("&Delete"), QKeySequence(Qt::Key_Delete));
    editMenu->addAction(m_copyAction);
    editMenu->addAction(m_moveAction);
    editMenu->addAction(m_deleteAction);
    editMenu->addAction(m_renameAction);
    editMenu->addAction(m_newFolderAction);
    editMenu->addSeparator();
    auto *selectAllAction = makeAction(this, QStringLiteral("Select &All"), QKeySequence::SelectAll);
    editMenu->addAction(selectAllAction);

    m_upAction = makeAction(this, QStringLiteral("Up one level"), QKeySequence(Qt::ALT | Qt::Key_Up));
    m_upAction->setIcon(style()->standardIcon(QStyle::SP_ArrowUp));
    m_refreshAction = makeAction(this, QStringLiteral("&Refresh"), QKeySequence::Refresh);
    viewMenu->addAction(m_upAction);
    viewMenu->addAction(m_refreshAction);
    viewMenu->addSeparator();
    auto *hiddenAction = viewMenu->addAction(QStringLiteral("Show &hidden files"));
    hiddenAction->setCheckable(true);
    QSettings settings;
    hiddenAction->setChecked(settings.value(QStringLiteral("showHiddenFiles"), true).toBool());
    auto *detailsAction = viewMenu->addAction(QStringLiteral("&Details"));
    detailsAction->setCheckable(true);
    detailsAction->setChecked(true);

    auto *copyPathAction = makeAction(this, QStringLiteral("Copy path"));
    toolsMenu->addAction(copyPathAction);
    auto *aboutAction = makeAction(this, QStringLiteral("&About 7zqt"));
    helpMenu->addAction(aboutAction);

    connect(m_addAction, &QAction::triggered, this, [this] { addToArchive(); });
    connect(m_extractAction, &QAction::triggered, this, [this] { extractArchive(); });
    connect(m_testAction, &QAction::triggered, this, [this] { testArchive(); });
    connect(m_copyAction, &QAction::triggered, this, [this] { copyOrMoveSelected(false); });
    connect(m_moveAction, &QAction::triggered, this, [this] { copyOrMoveSelected(true); });
    connect(m_deleteAction, &QAction::triggered, this, [this] { deleteSelected(); });
    connect(m_infoAction, &QAction::triggered, this, [this] { showProperties(); });
    connect(m_renameAction, &QAction::triggered, this, [this] { renameSelected(); });
    connect(m_newFolderAction, &QAction::triggered, this, [this] { createFolder(); });
    connect(quitAction, &QAction::triggered, this, &QWidget::close);
    connect(m_upAction, &QAction::triggered, this, [this] { navigateUp(); });
    connect(m_refreshAction, &QAction::triggered, this, [this] { refreshCurrentView(); });
    connect(selectAllAction, &QAction::triggered, this, [this] {
        m_view->selectAll();
    });
    connect(hiddenAction, &QAction::toggled, this, [this](bool showHidden) {
        QSettings settings;
        settings.setValue(QStringLiteral("showHiddenFiles"), showHidden);
        QDir::Filters filters = QDir::AllEntries | QDir::NoDotAndDotDot | QDir::System;
        if (showHidden)
            filters |= QDir::Hidden;
        m_fileSystemModel->setFilter(filters);
    });
    connect(detailsAction, &QAction::toggled, this, [this](bool details) {
        m_view->header()->setVisible(details);
        m_view->setRootIsDecorated(!details);
    });
    connect(copyPathAction, &QAction::triggered, this, [this] {
        QString path = m_archivePath.isEmpty() ? currentFileSystemPath() : m_archivePath;
        for (const QString &member : m_nestedArchiveMembers)
            path += QStringLiteral("!/%1").arg(member);
        if (!m_archivePrefix.isEmpty())
            path += QStringLiteral(" / %1").arg(m_archivePrefix);
        QApplication::clipboard()->setText(QDir::toNativeSeparators(path));
    });
    connect(aboutAction, &QAction::triggered, this, [this] {
        QMessageBox::about(this, QStringLiteral("About 7zqt"),
                           QStringLiteral("A Qt file manager linked directly to the 7-Zip "
                                          "archive core."));
    });
}

void FileManagerWindow::createLayout()
{
    auto *toolbar = addToolBar(QStringLiteral("Main toolbar"));
    toolbar->setMovable(false);
    toolbar->setToolButtonStyle(Qt::ToolButtonTextUnderIcon);
    toolbar->setIconSize(QSize(24, 24));
    toolbar->addAction(m_addAction);
    toolbar->addAction(m_extractAction);
    toolbar->addAction(m_testAction);
    toolbar->addSeparator();
    toolbar->addAction(m_copyAction);
    toolbar->addAction(m_moveAction);
    toolbar->addAction(m_deleteAction);
    toolbar->addAction(m_infoAction);
    toolbar->addSeparator();
    toolbar->addAction(m_renameAction);
    toolbar->addAction(m_newFolderAction);

    auto *central = new QWidget(this);
    auto *layout = new QVBoxLayout(central);
    layout->setContentsMargins(6, 6, 6, 4);
    layout->setSpacing(5);

    auto *locationBar = new QWidget(central);
    auto *locationLayout = new QHBoxLayout(locationBar);
    locationLayout->setContentsMargins(0, 0, 0, 0);
    locationLayout->setSpacing(5);
    auto *upButton = new QToolButton(locationBar);
    upButton->setDefaultAction(m_upAction);
    locationLayout->addWidget(upButton);
    locationLayout->addWidget(new QLabel(QStringLiteral("Address:"), locationBar));
    m_location = new QLineEdit(locationBar);
    m_location->setClearButtonEnabled(true);
    m_location->setPlaceholderText(QStringLiteral("Enter a folder path or archive"));
    locationLayout->addWidget(m_location, 1);
    layout->addWidget(locationBar);

    m_fileSystemModel = new QFileSystemModel(this);
    m_fileSystemModel->setReadOnly(false);
    m_fileSystemModel->setFilter(QDir::AllEntries | QDir::NoDotAndDotDot
                                 | QDir::Hidden | QDir::System);
    m_fileSystemModel->setIconProvider(new StandardFileIconProvider);
    m_fileSystemModel->setRootPath(QDir::rootPath());
    m_fileSystemViewModel = new FileSystemViewModel(m_fileSystemModel, this);

    m_archiveModel = new QStandardItemModel(this);
    m_archiveModel->setColumnCount(5);
    m_archiveModel->setHorizontalHeaderLabels({
        QStringLiteral("Name"), QStringLiteral("Size"), QStringLiteral("Modified"),
        QStringLiteral("Attributes"), QStringLiteral("CRC")
    });

    m_view = new QTreeView(central);
    m_view->setModel(m_fileSystemViewModel);
    m_view->setRootIsDecorated(false);
    m_view->setItemsExpandable(false);
    m_view->setUniformRowHeights(true);
    m_view->setSortingEnabled(true);
    m_view->sortByColumn(0, Qt::AscendingOrder);
    m_view->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_view->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_view->setAlternatingRowColors(true);
    m_view->header()->setStretchLastSection(false);
    m_view->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_view->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_view->header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    m_view->header()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    m_view->header()->setSectionResizeMode(4, QHeaderView::ResizeToContents);
    layout->addWidget(m_view, 1);
    setCentralWidget(central);

    m_selectionStatus = new QLabel(this);
    m_selectionStatus->setMinimumWidth(180);
    statusBar()->addPermanentWidget(m_selectionStatus);
    statusBar()->showMessage(QStringLiteral("Ready"));

    connect(m_location, &QLineEdit::returnPressed, this,
            [this] { navigateTo(m_location->text()); });
    connect(m_fileSystemModel, &QFileSystemModel::directoryLoaded, this,
            [this](const QString &path) {
        if (m_archivePath.isEmpty()
            && QDir::cleanPath(path) == QDir::cleanPath(currentFileSystemPath())) {
            m_fileSystemViewModel->refresh();
            const QModelIndex sourceRoot = m_fileSystemModel->index(path);
            m_view->setRootIndex(m_fileSystemViewModel->mapFromSource(sourceRoot));
            updateStatus();
        }
    });
    connect(m_view, &QTreeView::doubleClicked, this, [this](const QModelIndex &index) {
        if (m_archivePath.isEmpty()) {
            if (index.data(FileSystemViewModel::ParentEntryRole).toBool()) {
                navigateUp();
                return;
            }
            const QModelIndex sourceIndex = m_fileSystemViewModel->mapToSource(index);
            const QString path = m_fileSystemModel->filePath(sourceIndex);
            if (m_fileSystemModel->isDir(sourceIndex))
                navigateTo(path);
            else
                openFile(path);
            return;
        }

        if (index.data(IsDirectoryRole).toBool()) {
            const QString itemPath = index.data(MemberPathRole).toString();
            if (itemPath == QStringLiteral(".."))
                navigateUp();
            else
                showArchiveFolder(itemPath);
        } else {
            const QString itemPath = index.data(MemberPathRole).toString();
            if (isArchiveFile(itemPath)) {
                ArchiveLocation nested = currentArchiveLocation();
                nested.nestedMembers.append(itemPath);
                openArchive(nested);
            }
        }
    });
    connectSelectionModel();
}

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
    m_renameAction->setEnabled(!running && selected == 1);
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

SevenZipBackend::PasswordCallback FileManagerWindow::passwordCallback() const
{
    QPointer<FileManagerWindow> guard(const_cast<FileManagerWindow *>(this));
    return [guard]() -> std::optional<QString> {
        if (!guard)
            return std::nullopt;
        std::optional<QString> password;
        const bool invoked = QMetaObject::invokeMethod(
            guard,
            [&password, guard] {
                if (!guard)
                    return;
                QPointer<QProgressDialog> progress = guard->m_progress;
                const bool resumeProgress = progress && progress->isVisible();
                if (resumeProgress)
                    progress->hide();
                bool accepted = false;
                const QString value = QInputDialog::getText(
                    guard, QStringLiteral("Archive password"),
                    QStringLiteral("Enter the password for this archive:"),
                    QLineEdit::Password, QString(), &accepted);
                if (accepted)
                    password = value;
                if (resumeProgress && guard && progress && guard->m_operationRunning)
                    progress->show();
            },
            Qt::BlockingQueuedConnection);
        return invoked ? password : std::nullopt;
    };
}

void FileManagerWindow::openArchive(const ArchiveLocation &location)
{
    if (m_operationRunning)
        return;
    const SevenZipBackend::PasswordCallback password = passwordCallback();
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
        [this, location](const ArchiveOperationResult &result) {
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
        m_archivePrefix.clear();
        m_view->setModel(m_archiveModel);
        connectSelectionModel();
        showArchiveFolder({});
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

    if (!m_archivePrefix.isEmpty()) {
        auto *parentName = new QStandardItem(QStringLiteral(".."));
        parentName->setIcon(style()->standardIcon(QStyle::SP_ArrowUp));
        parentName->setData(QStringLiteral(".."), MemberPathRole);
        parentName->setData(true, IsDirectoryRole);
        parentName->setData(true, IsSafeRole);
        QList<QStandardItem *> row{parentName, new QStandardItem, new QStandardItem,
                                   new QStandardItem, new QStandardItem};
        m_archiveModel->appendRow(row);
    }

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
        auto *name = new QStandardItem(entry.path == QStringLiteral("..")
                                           ? entry.path
                                           : it.key());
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

    m_archiveModel->sort(0, Qt::AscendingOrder);
    m_view->setRootIndex({});
    QString displayPath = m_archivePath;
    for (const QString &member : m_nestedArchiveMembers)
        displayPath += QStringLiteral("!/%1").arg(member);
    if (!m_archivePrefix.isEmpty())
        displayPath += QStringLiteral(" / %1").arg(m_archivePrefix);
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
        if (index.data(FileSystemViewModel::ParentEntryRole).toBool())
            continue;
        paths.append(m_fileSystemModel->filePath(m_fileSystemViewModel->mapToSource(index)));
    }
    return paths;
}

QStringList FileManagerWindow::selectedArchivePaths() const
{
    QStringList paths;
    for (const QModelIndex &index : m_view->selectionModel()->selectedRows(0)) {
        if (!index.data(IsDirectoryRole).toBool()
            && index.data(MemberPathRole).toString() == QStringLiteral(".."))
            continue;
        const QString path = index.data(MemberPathRole).toString();
        if (!path.isEmpty() && path != QStringLiteral(".."))
            paths.append(path);
    }
    return paths;
}

QString FileManagerWindow::currentFileSystemPath() const
{
    return m_fileSystemModel->filePath(
        m_fileSystemViewModel->mapToSource(m_view->rootIndex()));
}

void FileManagerWindow::runArchiveOperation(
    const QString &message,
    const std::function<ArchiveOperationResult(
        const std::atomic_bool &, const SevenZipBackend::ProgressCallback &)> &operation,
    const std::function<void(const ArchiveOperationResult &)> &completion)
{
    auto canceled = std::make_shared<std::atomic_bool>(false);
    auto *progress = new QProgressDialog(message, QStringLiteral("Cancel"), 0, 0, this);
    progress->setWindowModality(Qt::WindowModal);
    progress->setMinimumDuration(350);
    progress->setAutoClose(false);
    progress->setAutoReset(false);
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

    watcher->setFuture(QtConcurrent::run([operation, canceled, guard, progressGuard] {
        const SevenZipBackend::ProgressCallback report =
            [guard, progressGuard](quint64 completed, quint64 total) {
            if (!guard)
                return;
            QMetaObject::invokeMethod(
                guard, [progressGuard, completed, total] {
                    if (!progressGuard)
                        return;
                    if (!total) {
                        progressGuard->setRange(0, 0);
                        return;
                    }
                    progressGuard->setRange(0, 1000);
                    const long double ratio = static_cast<long double>(completed) * 1000.0L
                        / static_cast<long double>(total);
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
    const QString destination = QFileDialog::getExistingDirectory(
        this, QStringLiteral("Extract to"), QDir::homePath(),
        QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);
    if (destination.isEmpty())
        return;

    QStringList members = selectedArchivePaths();
    if (members.isEmpty() && !m_archivePrefix.isEmpty())
        members.append(m_archivePrefix);
    for (const QString &member : members) {
        if (!SevenZipBackend::isSafeMemberPath(member)) {
            QMessageBox::critical(this, QStringLiteral("Unsafe archive path"),
                                  QStringLiteral("The selected entry cannot be extracted safely."));
            return;
        }
    }
    const SevenZipBackend::PasswordCallback password = passwordCallback();
    runArchiveOperation(
        QStringLiteral("Extracting archive..."),
        [location = currentArchiveLocation(), destination, members, password](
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
    const SevenZipBackend::PasswordCallback password = passwordCallback();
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
    const SevenZipBackend::PasswordCallback password = passwordCallback();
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
    const SevenZipBackend::PasswordCallback password = passwordCallback();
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
        const SevenZipBackend::PasswordCallback password = passwordCallback();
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

void FileManagerWindow::updateStatus()
{
    const int selected = m_archivePath.isEmpty() ? selectedFilePaths().size()
                                                 : selectedArchivePaths().size();
    m_selectionStatus->setText(selected == 0
                                   ? QString()
                                   : QStringLiteral("%1 selected").arg(selected));
    if (!m_archivePath.isEmpty()) {
        const int count = m_archiveModel->rowCount() - (m_archivePrefix.isEmpty() ? 0 : 1);
        statusBar()->showMessage(QStringLiteral("%1 — %2 object(s)")
                                     .arg(QFileInfo(m_archivePath).fileName()).arg(count));
        return;
    }

    const int count = m_fileSystemViewModel->rowCount(m_view->rootIndex())
        - (m_fileSystemViewModel->hasParentEntry() ? 1 : 0);
    statusBar()->showMessage(QStringLiteral("%1 object(s)").arg(count));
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

void FileManagerWindow::closeEvent(QCloseEvent *event)
{
    if (m_operationCancellation)
        m_operationCancellation->store(true, std::memory_order_relaxed);
    QSettings settings;
    settings.setValue(QStringLiteral("windowGeometry"), saveGeometry());
    if (m_archivePath.isEmpty())
        settings.setValue(QStringLiteral("lastDirectory"), currentFileSystemPath());
    QMainWindow::closeEvent(event);
}

void FileManagerWindow::connectSelectionModel()
{
    QItemSelectionModel *selection = m_view->selectionModel();
    if (m_connectedSelectionModel == selection)
        return;
    m_connectedSelectionModel = selection;
    connect(selection, &QItemSelectionModel::selectionChanged, this, [this] {
        updateStatus();
        refreshActionState();
    });
}
