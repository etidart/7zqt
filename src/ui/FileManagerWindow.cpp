#include "FileManagerWindow.h"
#include "FileManagerWindowUtils.h"
#include "FileSystemViewModel.h"

#include <QAbstractItemView>
#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QCloseEvent>
#include <QDir>
#include <QFileDialog>
#include <QFileIconProvider>
#include <QFileInfo>
#include <QFileSystemModel>
#include <QHeaderView>
#include <QInputDialog>
#include <QItemSelectionModel>
#include <QLabel>
#include <QLineEdit>
#include <QMenuBar>
#include <QMessageBox>
#include <QMenu>
#include <QSettings>
#include <QStatusBar>
#include <QStyle>
#include <QToolBar>
#include <QToolButton>
#include <QTreeView>
#include <QVBoxLayout>

using namespace FileManagerWindowUtils;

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

class ArchiveItemModel final : public QStandardItemModel
{
public:
    using QStandardItemModel::QStandardItemModel;

    void sort(int column, Qt::SortOrder order = Qt::AscendingOrder) override
    {
        QStandardItemModel::sort(column, order);
        for (int row = 1; row < rowCount(); ++row) {
            if (item(row, 0)->text() != QStringLiteral(".."))
                continue;
            insertRow(0, takeRow(row));
            break;
        }
    }
};

QAction *makeAction(QObject *parent, const QString &text, const QKeySequence &shortcut = {})
{
    auto *action = new QAction(text, parent);
    if (!shortcut.isEmpty())
        action->setShortcut(shortcut);
    return action;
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
    auto *quitAction = makeAction(this, QStringLiteral("E&xit"), QKeySequence::Quit);
    fileMenu->addAction(quitAction);

    m_copyAction = makeAction(this, QStringLiteral("&Copy to..."), QKeySequence(Qt::Key_F5));
    m_moveAction = makeAction(this, QStringLiteral("&Move to..."), QKeySequence(Qt::Key_F6));
    m_deleteAction = makeAction(this, QStringLiteral("&Delete"), QKeySequence(Qt::Key_Delete));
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

    m_archiveModel = new ArchiveItemModel(this);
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
    m_view->setEditTriggers(QAbstractItemView::NoEditTriggers);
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
    m_view->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_view, &QTreeView::customContextMenuRequested, this,
            [this](const QPoint &position) {
        const QModelIndex index = m_view->indexAt(position);
        QItemSelectionModel *selection = m_view->selectionModel();
        if (index.isValid()) {
            if (!selection->isSelected(index)) {
                selection->select(index, QItemSelectionModel::ClearAndSelect
                                             | QItemSelectionModel::Rows);
                m_view->setCurrentIndex(index);
            }
        } else {
            selection->clearSelection();
            m_view->setCurrentIndex({});
        }

        refreshActionState();
        QMenu menu(this);
        if (index.isValid()) {
            if (m_archivePath.isEmpty()) {
                menu.addAction(m_copyAction);
                menu.addAction(m_moveAction);
                menu.addSeparator();
                menu.addAction(m_addAction);
                menu.addAction(m_extractAction);
                menu.addAction(m_testAction);
                menu.addSeparator();
                menu.addAction(m_renameAction);
                menu.addAction(m_newFolderAction);
            } else {
                menu.addAction(m_extractAction);
                menu.addAction(m_testAction);
                menu.addSeparator();
                menu.addAction(m_deleteAction);
                menu.addAction(m_infoAction);
            }
            if (m_archivePath.isEmpty()) {
                menu.addAction(m_deleteAction);
                menu.addAction(m_infoAction);
            }
        } else if (m_archivePath.isEmpty()) {
            menu.addAction(m_newFolderAction);
            menu.addAction(m_addAction);
        }
        if (!menu.actions().isEmpty())
            menu.addSeparator();
        menu.addAction(m_refreshAction);
        menu.exec(m_view->viewport()->mapToGlobal(position));
    });
    connectSelectionModel();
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
