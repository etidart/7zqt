#include <QAction>
#include <QApplication>
#include <QDir>
#include <QFileInfo>
#include <QFileSystemModel>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QItemSelectionModel>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QMainWindow>
#include <QMenu>
#include <QMenuBar>
#include <QStatusBar>
#include <QStyle>
#include <QToolBar>
#include <QToolButton>
#include <QTreeView>
#include <QVBoxLayout>
#include <QWidget>

namespace {

QAction *addAction(QMainWindow &window, QMenu *menu, QToolBar *toolbar,
                   const QString &text, QStyle::StandardPixmap icon,
                   const QString &statusTip, bool enabled = true)
{
    auto *action = new QAction(window.style()->standardIcon(icon), text, &window);
    action->setStatusTip(statusTip);
    action->setEnabled(enabled);
    menu->addAction(action);
    if (toolbar)
        toolbar->addAction(action);
    return action;
}

} // namespace

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("7zqt"));

    QMainWindow window;
    window.setWindowTitle(QStringLiteral("7zqt"));
    window.resize(1000, 680);

    auto *fileMenu = window.menuBar()->addMenu(QStringLiteral("&File"));
    auto *editMenu = window.menuBar()->addMenu(QStringLiteral("&Edit"));
    auto *viewMenu = window.menuBar()->addMenu(QStringLiteral("&View"));
    window.menuBar()->addMenu(QStringLiteral("&Favorites"));
    auto *toolsMenu = window.menuBar()->addMenu(QStringLiteral("&Tools"));
    window.menuBar()->addMenu(QStringLiteral("&Help"));

    auto *toolbar = new QToolBar(QStringLiteral("Main toolbar"), &window);
    toolbar->setObjectName(QStringLiteral("mainToolbar"));
    toolbar->setMovable(false);
    toolbar->setToolButtonStyle(Qt::ToolButtonTextUnderIcon);
    toolbar->setIconSize(QSize(24, 24));
    window.addToolBar(toolbar);

    auto *add = addAction(window, fileMenu, toolbar, QStringLiteral("Add"),
                          QStyle::SP_FileDialogNewFolder,
                          QStringLiteral("Add files to an archive"), false);
    auto *extract = addAction(window, fileMenu, toolbar, QStringLiteral("Extract"),
                              QStyle::SP_DialogOpenButton,
                              QStringLiteral("Extract files from an archive"), false);
    auto *test = addAction(window, fileMenu, toolbar, QStringLiteral("Test"),
                           QStyle::SP_BrowserReload,
                           QStringLiteral("Test archive integrity"), false);
    toolbar->addSeparator();
    auto *copy = addAction(window, editMenu, toolbar, QStringLiteral("Copy"),
                           QStyle::SP_FileDialogContentsView,
                           QStringLiteral("Copy selected files"), false);
    auto *move = addAction(window, editMenu, toolbar, QStringLiteral("Move"),
                           QStyle::SP_ArrowForward,
                           QStringLiteral("Move selected files"), false);
    auto *remove = addAction(window, editMenu, toolbar, QStringLiteral("Delete"),
                             QStyle::SP_TrashIcon,
                             QStringLiteral("Delete selected files"), false);
    auto *info = addAction(window, toolsMenu, toolbar, QStringLiteral("Info"),
                           QStyle::SP_MessageBoxInformation,
                           QStringLiteral("Show information about the selection"), false);
    Q_UNUSED(add);
    Q_UNUSED(extract);
    Q_UNUSED(test);
    Q_UNUSED(copy);
    Q_UNUSED(move);
    Q_UNUSED(remove);
    Q_UNUSED(info);

    auto *detailsAction = viewMenu->addAction(QStringLiteral("Details"));
    detailsAction->setCheckable(true);
    detailsAction->setChecked(true);
    detailsAction->setEnabled(false);

    auto *central = new QWidget(&window);
    auto *layout = new QVBoxLayout(central);
    layout->setContentsMargins(6, 6, 6, 4);
    layout->setSpacing(5);

    auto *locationBar = new QWidget(central);
    auto *locationLayout = new QHBoxLayout(locationBar);
    locationLayout->setContentsMargins(0, 0, 0, 0);
    locationLayout->setSpacing(5);

    auto *upButton = new QToolButton(locationBar);
    upButton->setIcon(window.style()->standardIcon(QStyle::SP_ArrowUp));
    upButton->setToolTip(QStringLiteral("Go to parent folder"));
    upButton->setAccessibleName(QStringLiteral("Up"));
    locationLayout->addWidget(upButton);
    locationLayout->addWidget(new QLabel(QStringLiteral("Address:"), locationBar));
    auto *location = new QLineEdit(locationBar);
    location->setClearButtonEnabled(true);
    locationLayout->addWidget(location, 1);
    layout->addWidget(locationBar);

    auto *model = new QFileSystemModel(&window);
    model->setFilter(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System);
    model->setRootPath(QDir::currentPath());

    auto *files = new QTreeView(central);
    files->setModel(model);
    files->setRootIndex(model->index(QDir::currentPath()));
    files->setRootIsDecorated(false);
    files->setItemsExpandable(false);
    files->setUniformRowHeights(true);
    files->setSortingEnabled(true);
    files->sortByColumn(0, Qt::AscendingOrder);
    files->setSelectionMode(QAbstractItemView::ExtendedSelection);
    files->setSelectionBehavior(QAbstractItemView::SelectRows);
    files->setAlternatingRowColors(true);
    files->header()->setStretchLastSection(false);
    files->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    files->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    files->header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    files->header()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    files->setColumnWidth(0, 450);
    layout->addWidget(files, 1);

    window.setCentralWidget(central);

    auto *status = new QLabel(&window);
    window.statusBar()->addPermanentWidget(status);
    window.statusBar()->showMessage(QStringLiteral("Ready"));

    auto navigateTo = [model, files, location, status, &window](const QString &path) {
        const QFileInfo info(path);
        if (!info.exists() || !info.isDir()) {
            window.statusBar()->showMessage(QStringLiteral("Folder does not exist: %1").arg(path), 4000);
            location->setText(model->filePath(files->rootIndex()));
            return;
        }

        const QString absolutePath = info.absoluteFilePath();
        files->setRootIndex(model->index(absolutePath));
        location->setText(QDir::toNativeSeparators(absolutePath));
        const int count = model->rowCount(model->index(absolutePath));
        status->setText(QStringLiteral("%1 object(s)").arg(count));
        window.statusBar()->showMessage(QDir::toNativeSeparators(absolutePath));
    };

    location->setText(QDir::toNativeSeparators(QDir::currentPath()));
    const QModelIndex initialIndex = model->index(QDir::currentPath());
    status->setText(QStringLiteral("%1 object(s)").arg(model->rowCount(initialIndex)));

    QObject::connect(location, &QLineEdit::returnPressed, &window,
                     [navigateTo, location] { navigateTo(location->text()); });
    QObject::connect(upButton, &QToolButton::clicked, &window, [navigateTo, files, model] {
        const QString currentPath = model->filePath(files->rootIndex());
        navigateTo(QDir(currentPath).absoluteFilePath(QStringLiteral("..")));
    });
    QObject::connect(files, &QTreeView::doubleClicked, &window,
                     [navigateTo, model, files](const QModelIndex &index) {
        if (model->isDir(index))
            navigateTo(model->filePath(index));
    });
    QObject::connect(files->selectionModel(), &QItemSelectionModel::selectionChanged,
                     &window, [files, status, model] {
        const int selected = files->selectionModel()->selectedRows().size();
        const int total = model->rowCount(files->rootIndex());
        status->setText(selected == 0
                            ? QStringLiteral("%1 object(s)").arg(total)
                            : QStringLiteral("%1 selected of %2 object(s)").arg(selected).arg(total));
    });
    QObject::connect(model, &QFileSystemModel::directoryLoaded, &window,
                     [files, status, model](const QString &path) {
        if (QDir::cleanPath(path) == QDir::cleanPath(model->filePath(files->rootIndex())))
            status->setText(QStringLiteral("%1 object(s)").arg(model->rowCount(files->rootIndex())));
    });

    window.show();
    return app.exec();
}
