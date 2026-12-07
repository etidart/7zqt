#include "SevenZipBackendInternal.h"

#include <QFile>

using namespace SevenZipBackendInternal;

ArchiveOperationResult SevenZipBackend::createArchive(
    const QString &archivePath, const QStringList &sourcePaths,
    const QString &baseDirectory, const QString &format, const std::atomic_bool &cancel,
    const ProgressCallback &progress, const QString &password)
{
    QString error;
    QStringList relativePaths;
    if (!makeRelativeInputList(sourcePaths, baseDirectory, archivePath, relativePaths, error))
        return {false, false, error};
    const int formatIndex = findFormatIndex(format, error);
    if (formatIndex < 0)
        return {false, false, error};

    std::vector<UpdateItem> items;
    if (!collectUpdateItems(relativePaths, baseDirectory, items, error))
        return {false, false, error};

    const PasswordCallback passwordProvider = password.isEmpty()
        ? PasswordCallback{}
        : PasswordCallback([password] { return std::optional<QString>(password); });
    const auto state = makeState(cancel, progress, passwordProvider);
    const QString temporaryPath = temporaryArchivePath(archivePath);
    if (!rewriteArchive(nullptr, formatIndex, items, temporaryPath, state, error)) {
        QFile::remove(temporaryPath);
        return {false, state->isCanceled(), error};
    }
    const bool success = replaceFile(temporaryPath, archivePath, cancel, error);
    QFile::remove(temporaryPath);
    return {success, cancel.load(std::memory_order_relaxed), error};
}
