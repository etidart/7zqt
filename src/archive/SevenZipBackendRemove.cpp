#include "SevenZipBackendInternal.h"

#include <QFile>
#include <QSet>

using namespace SevenZipBackendInternal;

ArchiveOperationResult SevenZipBackend::removeEntries(
    const QString &archivePath, const QStringList &members,
    const std::atomic_bool &cancel, const ProgressCallback &progress,
    const PasswordCallback &password)
{
    return removeEntries(ArchiveLocation{archivePath, {}}, members,
                         cancel, progress, password);
}

ArchiveOperationResult SevenZipBackend::removeEntries(
    const ArchiveLocation &location, const QStringList &members,
    const std::atomic_bool &cancel, const ProgressCallback &progress,
    const PasswordCallback &password)
{
    const auto state = makeState(cancel, progress, password);
    ArchiveSession session;
    QString error;
    if (!openSession(location, session, error, state))
        return {false, state->isCanceled(), error};

    ArchiveLayer *layer = session.current();
    CMyComPtr<IOutArchive> updater;
    layer->archive.QueryInterface(IID_IOutArchive, &updater);
    if (!updater)
        return {false, false, QStringLiteral("This archive format does not support updates.")};

    QVector<ArchiveEntry> entries;
    if (!readEntries(*layer, entries, error, state))
        return {false, state->isCanceled(), error};
    QVector<UInt32> selected;
    if (!selectEntries(entries, members, selected, error, false))
        return {false, false, error};
    QSet<UInt32> removed;
    for (UInt32 index : selected)
        removed.insert(index);

    std::vector<UpdateItem> items;
    items.reserve(static_cast<size_t>(entries.size() - selected.size()));
    for (const ArchiveEntry &entry : entries) {
        if (removed.contains(entry.archiveIndex))
            continue;
        UpdateItem item;
        item.path = entry.path;
        item.archiveIndex = static_cast<int>(entry.archiveIndex);
        items.push_back(std::move(item));
    }
    QString temporaryPath = temporaryArchivePath(layer->inputPath);
    if (!rewriteArchive(layer, layer->formatIndex, items, temporaryPath, state, error)) {
        QFile::remove(temporaryPath);
        return {false, state->isCanceled(), error};
    }
    if (session.layers.size() > 1
        && !propagateNestedUpdate(session, temporaryPath, state, error)) {
        QFile::remove(temporaryPath);
        return {false, state->isCanceled(), error};
    }
    const bool success = replaceFile(temporaryPath, location.path, cancel, error);
    QFile::remove(temporaryPath);
    return {success, cancel.load(std::memory_order_relaxed), error};
}
