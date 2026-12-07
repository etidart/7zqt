#pragma once

#include <QAbstractProxyModel>
#include <QApplication>
#include <QDir>
#include <QFileSystemModel>
#include <QStyle>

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
        const QModelIndexList oldIndexes = persistentIndexList();
        QVector<QString> paths;
        paths.reserve(oldIndexes.size());
        for (const QModelIndex &index : oldIndexes) {
            paths.append(index.internalId() == EntryItem
                             ? m_fileSystemModel->filePath(mapToSource(index))
                             : QString());
        }

        emit layoutAboutToBeChanged({}, QAbstractItemModel::VerticalSortHint);
        sourceModel()->sort(column, order);

        QModelIndexList newIndexes;
        newIndexes.reserve(oldIndexes.size());
        for (qsizetype i = 0; i < oldIndexes.size(); ++i) {
            const QModelIndex &oldIndex = oldIndexes.at(i);
            if (oldIndex.internalId() == EntryItem) {
                const QModelIndex sourceIndex = m_fileSystemModel->index(paths.at(i));
                newIndexes.append(sourceIndex.isValid()
                                      ? createIndex(sourceIndex.row() + parentEntryOffset(),
                                                    oldIndex.column(), EntryItem)
                                      : QModelIndex());
            } else {
                newIndexes.append(createIndex(0, oldIndex.column(), oldIndex.internalId()));
            }
        }
        changePersistentIndexList(oldIndexes, newIndexes);
        emit layoutChanged({}, QAbstractItemModel::VerticalSortHint);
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
