#include "SevenZipBackendInternal.h"

#include <QDir>
#include <QFileInfo>
#include <QTemporaryDir>

#include <algorithm>

namespace SevenZipBackendInternal {

class ExtractCallback final : public IArchiveExtractCallback,
                              public ICryptoGetTextPassword,
                              public CMyUnknownImp
{
    Z7_COM_QI_BEGIN2(IArchiveExtractCallback)
    Z7_COM_QI_ENTRY(ICryptoGetTextPassword)
    Z7_COM_QI_END
    Z7_COM_ADDREF_RELEASE

public:
    ExtractCallback(std::shared_ptr<CallbackState> state, QString destination,
                    const QVector<ArchiveEntry> &entries, bool testOnly,
                    QString fileTarget = {},
                    QHash<UInt32, QString> outputPaths = {})
        : m_state(std::move(state)), m_destination(std::move(destination)),
          m_fileTarget(std::move(fileTarget)), m_outputPaths(std::move(outputPaths)),
          m_testOnly(testOnly)
    {
        for (const ArchiveEntry &entry : entries)
            m_entries.insert(entry.archiveIndex, entry);
    }

    HRESULT SetTotal(UInt64 total) throw() override
    {
        m_total = total;
        m_state->report(0, total);
        return m_state->isCanceled() ? E_ABORT : S_OK;
    }

    HRESULT SetCompleted(const UInt64 *completed) throw() override
    {
        if (completed)
            m_state->report(*completed, m_total);
        return m_state->isCanceled() ? E_ABORT : S_OK;
    }

    HRESULT GetStream(UInt32 index, ISequentialOutStream **stream,
                      Int32 askMode) throw() override
    {
        if (!stream)
            return E_INVALIDARG;
        *stream = nullptr;
        if (m_state->isCanceled())
            return E_ABORT;
        if (m_testOnly || askMode != NArchive::NExtract::NAskMode::kExtract)
            return S_OK;

        const auto it = m_entries.constFind(index);
        if (it == m_entries.cend()) {
            m_error = QStringLiteral("7-Zip requested an unknown archive item.");
            return E_FAIL;
        }
        const QString outputPath = m_outputPaths.value(index, it->path);
        const QString target = m_fileTarget.isEmpty()
            ? QDir::cleanPath(QDir(m_destination).filePath(outputPath)) : m_fileTarget;
        if (it->isDirectory) {
            if (!QDir().mkpath(target)) {
                m_error = QStringLiteral("Could not create extraction directory: %1").arg(target);
                return E_FAIL;
            }
            return S_OK;
        }
        if (m_fileTarget.isEmpty() && QFileInfo::exists(target))
            return S_OK;
        if (!QDir().mkpath(QFileInfo(target).absolutePath())) {
            m_error = QStringLiteral("Could not create extraction directory for: %1")
                          .arg(target);
            return E_FAIL;
        }

        auto *output = new QtOutputStream(target, &m_state->cancel);
        if (!output->isOpen()) {
            delete output;
            m_error = QStringLiteral("Could not create extracted file: %1").arg(target);
            return E_FAIL;
        }
        CMyComPtr<ISequentialOutStream> outputRef =
            static_cast<ISequentialOutStream *>(output);
        *stream = outputRef.Detach();
        return S_OK;
    }

    HRESULT PrepareOperation(Int32 askMode) throw() override
    {
        Q_UNUSED(askMode)
        return m_state->isCanceled() ? E_ABORT : S_OK;
    }

    HRESULT SetOperationResult(Int32 result) throw() override
    {
        if (result != NArchive::NExtract::NOperationResult::kOK && m_error.isEmpty())
            m_error = QStringLiteral("7-Zip could not process an item (result %1).").arg(result);
        return m_state->isCanceled() ? E_ABORT : S_OK;
    }

    HRESULT CryptoGetTextPassword(BSTR *password) throw() override
    {
        return m_state->getPassword(password);
    }

    QString error() const { return m_error; }

private:
    std::shared_ptr<CallbackState> m_state;
    QString m_destination;
    QString m_fileTarget;
    QHash<UInt32, QString> m_outputPaths;
    QHash<UInt32, ArchiveEntry> m_entries;
    UInt64 m_total = 0;
    bool m_testOnly = false;
    QString m_error;
};

bool extractToTemp(ArchiveLayer &layer, UInt32 itemIndex, const QString &memberPath,
                   const std::shared_ptr<CallbackState> &state,
                   std::shared_ptr<QTemporaryDir> &temporaryDirectory,
                   QString &outputPath, QString &error)
{
    if (!temporaryDirectory) {
#if defined(Q_OS_UNIX)
        temporaryDirectory = std::make_shared<QTemporaryDir>(
            QStringLiteral("/var/tmp/7zqt-archive-XXXXXX"));
#else
        temporaryDirectory = std::make_shared<QTemporaryDir>(
            QDir::temp().filePath(QStringLiteral("7zqt-archive-XXXXXX")));
#endif
    }
    if (!temporaryDirectory->isValid()) {
#if defined(Q_OS_UNIX)
        error = QStringLiteral("Could not create temporary storage in /var/tmp.");
#else
        error = QStringLiteral("Could not create temporary storage for a nested archive.");
#endif
        return false;
    }

    ArchiveEntry entry;
    entry.archiveIndex = itemIndex;
    entry.path = memberPath;
    QVector<ArchiveEntry> entries{entry};
    auto *callback = new ExtractCallback(state, temporaryDirectory->path(), entries, false);
    CMyComPtr<IArchiveExtractCallback> callbackRef =
        static_cast<IArchiveExtractCallback *>(callback);
    const HRESULT result = layer.archive->Extract(&itemIndex, 1, 0, callbackRef);
    if (state->isCanceled()) {
        error = QStringLiteral("Operation canceled.");
        return false;
    }
    if (result != S_OK || !callback->error().isEmpty()) {
        error = callback->error().isEmpty() ? formatError(result) : callback->error();
        return false;
    }

    outputPath = QDir(temporaryDirectory->path()).filePath(memberPath);
    if (!QFileInfo(outputPath).isFile()) {
        error = QStringLiteral("7-Zip did not extract the selected nested archive member.");
        return false;
    }
    return true;
}

bool selectEntries(const QVector<ArchiveEntry> &entries, const QStringList &members,
                   QVector<UInt32> &indices, QString &error, bool forExtraction)
{
    QStringList normalized;
    for (const QString &member : members) {
        const QString path = cleanMemberPath(member);
        if (!SevenZipBackend::isSafeMemberPath(path)) {
            error = QStringLiteral("Unsafe archive path selected.");
            return false;
        }
        normalized.push_back(path);
    }

    for (const ArchiveEntry &entry : entries) {
        const QString path = cleanMemberPath(entry.path);
        const bool selected = normalized.isEmpty() || std::any_of(
            normalized.cbegin(), normalized.cend(), [&path](const QString &member) {
                return path == member || path.startsWith(member + QLatin1Char('/'));
            });
        if (!selected)
            continue;
        if (forExtraction && !entry.safePath) {
            error = QStringLiteral("Unsafe archive entry blocked: %1").arg(entry.path);
            return false;
        }
        indices.append(entry.archiveIndex);
    }
    if (indices.isEmpty()) {
        error = QStringLiteral("No matching archive entries were selected.");
        return false;
    }
    return true;
}

bool makeExtractionPaths(const QVector<ArchiveEntry> &entries, const QVector<UInt32> &indices,
                        const QStringList &members, QHash<UInt32, QString> &outputPaths,
                        QString &error)
{
    if (members.isEmpty()) {
        for (UInt32 index : indices) {
            const auto entryIt = std::find_if(entries.cbegin(), entries.cend(),
                                              [index](const ArchiveEntry &entry) {
                return entry.archiveIndex == index;
            });
            if (entryIt == entries.cend()) {
                error = QStringLiteral("Selected archive entry is no longer available.");
                return false;
            }
            outputPaths.insert(index, cleanMemberPath(entryIt->path));
        }
        return true;
    }

    QStringList directoryRoots;
    QStringList fileRoots;
    for (const QString &member : members) {
        const QString path = cleanMemberPath(member);
        const auto exactEntry = std::find_if(entries.cbegin(), entries.cend(),
                                             [&path](const ArchiveEntry &entry) {
            return cleanMemberPath(entry.path) == path;
        });
        const bool hasChildren = std::any_of(
            entries.cbegin(), entries.cend(), [&path](const ArchiveEntry &entry) {
                return cleanMemberPath(entry.path).startsWith(path + QLatin1Char('/'));
            });
        if ((exactEntry != entries.cend() && exactEntry->isDirectory) || hasChildren)
            directoryRoots.append(path);
        else
            fileRoots.append(path);
    }

    for (UInt32 index : indices) {
        const auto entryIt = std::find_if(entries.cbegin(), entries.cend(),
                                          [index](const ArchiveEntry &entry) {
            return entry.archiveIndex == index;
        });
        if (entryIt == entries.cend()) {
            error = QStringLiteral("Selected archive entry is no longer available.");
            return false;
        }

        const QString path = cleanMemberPath(entryIt->path);
        QString outputPath;
        for (const QString &root : directoryRoots) {
            if (path == root || path.startsWith(root + QLatin1Char('/'))) {
                const QString relativePath = path == root ? QString() : path.mid(root.size() + 1);
                outputPath = root.section(QLatin1Char('/'), -1);
                if (!relativePath.isEmpty()) {
                    outputPath += QLatin1Char('/');
                    outputPath += relativePath;
                }
                break;
            }
        }
        if (outputPath.isEmpty() && fileRoots.contains(path))
            outputPath = path.section(QLatin1Char('/'), -1);
        if (outputPath.isEmpty())
            outputPath = path;
        if (!SevenZipBackend::isSafeMemberPath(outputPath)) {
            error = QStringLiteral("Invalid extraction path for archive entry: %1")
                        .arg(entryIt->path);
            return false;
        }

        for (auto existing = outputPaths.cbegin(); existing != outputPaths.cend(); ++existing) {
            const auto existingEntry = std::find_if(
                entries.cbegin(), entries.cend(), [existing](const ArchiveEntry &entry) {
                    return entry.archiveIndex == existing.key();
                });
            if (existingEntry == entries.cend()) {
                error = QStringLiteral("Selected archive entry is no longer available.");
                return false;
            }
            if (existing.value() == outputPath
                || (!existingEntry->isDirectory
                    && outputPath.startsWith(existing.value() + QLatin1Char('/')))
                || (!entryIt->isDirectory
                    && existing.value().startsWith(outputPath + QLatin1Char('/')))) {
                error = QStringLiteral("Selected entries have conflicting output paths: %1")
                            .arg(outputPath);
                return false;
            }
        }
        outputPaths.insert(index, outputPath);
    }
    return true;
}

bool validateExtractTargets(const QVector<ArchiveEntry> &entries, const QVector<UInt32> &indices,
                            const QString &destination,
                            const QHash<UInt32, QString> &outputPaths, QString &error)
{
    const QString canonicalDestination = QFileInfo(destination).canonicalFilePath();
    if (canonicalDestination.isEmpty() || !QFileInfo(canonicalDestination).isDir()) {
        error = QStringLiteral("Extraction directory does not exist.");
        return false;
    }

    for (UInt32 index : indices) {
        const auto entryIt = std::find_if(entries.cbegin(), entries.cend(),
                                          [index](const ArchiveEntry &entry) {
            return entry.archiveIndex == index;
        });
        if (entryIt == entries.cend()) {
            error = QStringLiteral("Selected archive entry is no longer available.");
            return false;
        }
        const ArchiveEntry &entry = *entryIt;
        const QString outputPath = outputPaths.value(index, entry.path);
        const QString target = QDir::cleanPath(QDir(canonicalDestination).filePath(outputPath));
        if (!isPathWithin(canonicalDestination, target)) {
            error = QStringLiteral("Archive entry escapes the extraction directory: %1")
                        .arg(outputPath);
            return false;
        }
        const QString relative = QDir(canonicalDestination).relativeFilePath(target);
        QString current = canonicalDestination;
        const QStringList components = relative.split(QLatin1Char('/'), Qt::SkipEmptyParts);
        for (qsizetype i = 0; i < components.size(); ++i) {
            current = QDir(current).filePath(components.at(i));
            const QFileInfo component(current);
            if (component.isSymLink()) {
                error = QStringLiteral("Extraction through an existing symbolic link is blocked: %1")
                            .arg(current);
                return false;
            }
        }
    }
    return true;
}

ArchiveOperationResult runExtract(
    const ArchiveLocation &location, const QString &destination,
    const QStringList &members, bool testOnly, const std::atomic_bool &cancel,
    const SevenZipBackend::ProgressCallback &progress,
    const SevenZipBackend::PasswordCallback &password,
    const QString &fileTarget)
{
    const auto state = makeState(cancel, progress, password);
    ArchiveSession session;
    QString error;
    if (!openSession(location, session, error, state))
        return {false, state->isCanceled(), error};

    ArchiveLayer *layer = session.current();
    QVector<ArchiveEntry> entries;
    if (!readEntries(*layer, entries, error, state))
        return {false, state->isCanceled(), error};

    QVector<UInt32> indices;
    if (!selectEntries(entries, members, indices, error, !testOnly))
        return {false, false, error};
    QHash<UInt32, QString> outputPaths;
    if (!testOnly && !makeExtractionPaths(entries, indices, members, outputPaths, error))
        return {false, false, error};
    QString validatedFileTarget;
    if (!testOnly && !fileTarget.isEmpty()) {
        if (indices.size() != 1) {
            return {false, false,
                    QStringLiteral("Extracting to a file requires exactly one archive entry.")};
        }
        const auto entryIt = std::find_if(entries.cbegin(), entries.cend(),
                                          [index = indices.constFirst()](const ArchiveEntry &entry) {
            return entry.archiveIndex == index;
        });
        if (entryIt == entries.cend() || entryIt->isDirectory) {
            return {false, false,
                    QStringLiteral("Only a single file can be extracted to a file path.")};
        }
        const QFileInfo targetInfo(fileTarget);
        const QString canonicalParent = QFileInfo(targetInfo.absolutePath()).canonicalFilePath();
        if (canonicalParent.isEmpty() || !QFileInfo(canonicalParent).isDir()) {
            return {false, false, QStringLiteral("The output directory does not exist.")};
        }
        validatedFileTarget = QDir(canonicalParent).filePath(targetInfo.fileName());
        const QFileInfo validatedTargetInfo(validatedFileTarget);
        if (targetInfo.fileName().isEmpty() || validatedTargetInfo.isSymLink()
            || validatedTargetInfo.isDir()) {
            return {false, false, QStringLiteral("The output file path is invalid.")};
        }
    } else if (!testOnly
               && !validateExtractTargets(entries, indices, destination, outputPaths, error)) {
        return {false, false, error};
    }

    auto *callback = new ExtractCallback(state, destination, entries, testOnly,
                                         validatedFileTarget, std::move(outputPaths));
    CMyComPtr<IArchiveExtractCallback> callbackRef =
        static_cast<IArchiveExtractCallback *>(callback);
    const HRESULT result = layer->archive->Extract(
        indices.constData(), static_cast<UInt32>(indices.size()), testOnly ? 1 : 0, callbackRef);
    if (state->isCanceled())
        return {false, true, callback->error().isEmpty()
                                ? QStringLiteral("Operation canceled.")
                                : callback->error()};
    if (result != S_OK || !callback->error().isEmpty())
        return {false, false, callback->error().isEmpty()
                                  ? formatError(result) : callback->error()};
    return {true, false, {}};
}

} // namespace SevenZipBackendInternal

using namespace SevenZipBackendInternal;

void SevenZipBackend::clearTemporaryArchiveCache()
{
    clearNestedArchiveCache();
}

ArchiveOperationResult SevenZipBackend::extractArchive(
    const QString &path, const QString &destination, const QStringList &members,
    const std::atomic_bool &cancel, const ProgressCallback &progress,
    const PasswordCallback &password)
{
    return extractArchive(ArchiveLocation{path, {}}, destination, members,
                          cancel, progress, password);
}

ArchiveOperationResult SevenZipBackend::extractArchive(
    const ArchiveLocation &location, const QString &destination,
    const QStringList &members, const std::atomic_bool &cancel,
    const ProgressCallback &progress, const PasswordCallback &password)
{
    return runExtract(location, destination, members, false, cancel, progress, password);
}

ArchiveOperationResult SevenZipBackend::extractArchiveMemberToFile(
    const ArchiveLocation &location, const QString &member, const QString &destinationFile,
    const std::atomic_bool &cancel, const ProgressCallback &progress,
    const PasswordCallback &password)
{
    return runExtract(location, {}, {member}, false, cancel, progress, password, destinationFile);
}

ArchiveOperationResult SevenZipBackend::testArchive(
    const QString &path, const QStringList &members, const std::atomic_bool &cancel,
    const ProgressCallback &progress, const PasswordCallback &password)
{
    return testArchive(ArchiveLocation{path, {}}, members, cancel, progress, password);
}

ArchiveOperationResult SevenZipBackend::testArchive(
    const ArchiveLocation &location, const QStringList &members,
    const std::atomic_bool &cancel, const ProgressCallback &progress,
    const PasswordCallback &password)
{
    return runExtract(location, {}, members, true, cancel, progress, password);
}
