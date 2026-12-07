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
                    const QVector<ArchiveEntry> &entries, bool testOnly)
        : m_state(std::move(state)), m_destination(std::move(destination)),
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
        const QString target = QDir::cleanPath(QDir(m_destination).filePath(it->path));
        if (it->isDirectory) {
            if (!QDir().mkpath(target)) {
                m_error = QStringLiteral("Could not create extraction directory: %1").arg(target);
                return E_FAIL;
            }
            return S_OK;
        }
        if (QFileInfo::exists(target))
            return S_OK;
        if (!QDir().mkpath(QFileInfo(target).absolutePath())) {
            m_error = QStringLiteral("Could not create extraction directory for: %1")
                          .arg(target);
            return E_FAIL;
        }

        auto *output = new QtOutputStream(target);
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
    QHash<UInt32, ArchiveEntry> m_entries;
    UInt64 m_total = 0;
    bool m_testOnly = false;
    QString m_error;
};

bool extractToTemp(ArchiveLayer &layer, UInt32 itemIndex, const QString &memberPath,
                   const std::shared_ptr<CallbackState> &state,
                   std::unique_ptr<QTemporaryDir> &temporaryDirectory,
                   QString &outputPath, QString &error)
{
    temporaryDirectory = std::make_unique<QTemporaryDir>();
    if (!temporaryDirectory->isValid()) {
        error = QStringLiteral("Could not create temporary storage for a nested archive.");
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

bool validateExtractTargets(const QVector<ArchiveEntry> &entries, const QVector<UInt32> &indices,
                            const QString &destination, QString &error)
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
        const QString target = QDir::cleanPath(QDir(canonicalDestination).filePath(entry.path));
        if (!isPathWithin(canonicalDestination, target)) {
            error = QStringLiteral("Archive entry escapes the extraction directory: %1")
                        .arg(entry.path);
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
    const SevenZipBackend::PasswordCallback &password)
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
    if (!testOnly && !validateExtractTargets(entries, indices, destination, error))
        return {false, false, error};

    auto *callback = new ExtractCallback(state, destination, entries, testOnly);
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
