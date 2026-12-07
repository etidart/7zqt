#include "SevenZipBackendInternal.h"

#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QSet>
#include <QUuid>

#include <algorithm>

namespace SevenZipBackendInternal {

class UpdateCallback final : public IArchiveUpdateCallback,
                             public ICryptoGetTextPassword,
                             public ICryptoGetTextPassword2,
                             public CMyUnknownImp
{
    Z7_COM_QI_BEGIN2(IArchiveUpdateCallback)
    Z7_COM_QI_ENTRY(ICryptoGetTextPassword)
    Z7_COM_QI_ENTRY(ICryptoGetTextPassword2)
    Z7_COM_QI_END
    Z7_COM_ADDREF_RELEASE

public:
    UpdateCallback(std::shared_ptr<CallbackState> state, const std::vector<UpdateItem> &items)
        : m_state(std::move(state)), m_items(items)
    {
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

    HRESULT GetUpdateItemInfo(UInt32 index, Int32 *newData, Int32 *newProps,
                              UInt32 *indexInArchive) throw() override
    {
        if (!newData || !newProps || !indexInArchive || index >= m_items.size())
            return E_INVALIDARG;
        const UpdateItem &item = m_items[index];
        *newData = item.newData ? 1 : 0;
        *newProps = item.newProperties ? 1 : 0;
        *indexInArchive = item.archiveIndex >= 0
            ? static_cast<UInt32>(item.archiveIndex) : static_cast<UInt32>(-1);
        return S_OK;
    }

    HRESULT GetProperty(UInt32 index, PROPID propertyId, PROPVARIANT *value) throw() override
    {
        if (!value || index >= m_items.size())
            return E_INVALIDARG;
        const UpdateItem &item = m_items[index];
        CPropVariant property;
        const QFileInfo info(item.sourcePath);
        switch (propertyId) {
        case kpidPath:
            property = item.path.toStdWString().c_str();
            break;
        case kpidIsDir:
            property = item.isDirectory;
            break;
        case kpidSize:
            property = static_cast<UInt64>(item.isDirectory ? 0 : info.size());
            break;
        case kpidMTime: {
            const QDateTime modified = info.lastModified().toUTC();
            if (modified.isValid()) {
                constexpr quint64 windowsEpochOffset = 116444736000000000ULL;
                const quint64 ticks = static_cast<quint64>(modified.toMSecsSinceEpoch())
                    * 10000ULL + windowsEpochOffset;
                FILETIME time;
                time.dwLowDateTime = static_cast<DWORD>(ticks);
                time.dwHighDateTime = static_cast<DWORD>(ticks >> 32);
                property = time;
            }
            break;
        }
        case kpidPosixAttrib: {
            UInt32 mode = item.isDirectory ? 0040000 : 0100000;
            const QFile::Permissions permissions = info.permissions();
            if (permissions.testFlag(QFile::ReadOwner)) mode |= 0400;
            if (permissions.testFlag(QFile::WriteOwner)) mode |= 0200;
            if (permissions.testFlag(QFile::ExeOwner)) mode |= 0100;
            if (permissions.testFlag(QFile::ReadGroup)) mode |= 0040;
            if (permissions.testFlag(QFile::WriteGroup)) mode |= 0020;
            if (permissions.testFlag(QFile::ExeGroup)) mode |= 0010;
            if (permissions.testFlag(QFile::ReadOther)) mode |= 0004;
            if (permissions.testFlag(QFile::WriteOther)) mode |= 0002;
            if (permissions.testFlag(QFile::ExeOther)) mode |= 0001;
            property = mode;
            break;
        }
        case kpidAttrib:
            property = static_cast<UInt32>(
                item.isDirectory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL);
            break;
        default:
            break;
        }
        return property.Detach(value);
    }

    HRESULT GetStream(UInt32 index, ISequentialInStream **stream) throw() override
    {
        if (!stream || index >= m_items.size())
            return E_INVALIDARG;
        *stream = nullptr;
        if (m_state->isCanceled())
            return E_ABORT;
        const UpdateItem &item = m_items[index];
        if (!item.newData || item.isDirectory)
            return S_OK;
        auto *input = new QtInputStream(item.sourcePath);
        if (!input->isOpen()) {
            delete input;
            m_error = QStringLiteral("Could not open input file: %1").arg(item.sourcePath);
            return E_FAIL;
        }
        CMyComPtr<ISequentialInStream> inputRef = static_cast<ISequentialInStream *>(input);
        *stream = inputRef.Detach();
        return S_OK;
    }

    HRESULT SetOperationResult(Int32 result) throw() override
    {
        if (result != NArchive::NExtract::NOperationResult::kOK && m_error.isEmpty())
            m_error = QStringLiteral("7-Zip could not update an item (result %1).").arg(result);
        return m_state->isCanceled() ? E_ABORT : S_OK;
    }

    HRESULT CryptoGetTextPassword(BSTR *password) throw() override
    {
        return m_state->getPassword(password);
    }

    HRESULT CryptoGetTextPassword2(Int32 *isDefined, BSTR *password) throw() override
    {
        return m_state->getPassword2(isDefined, password);
    }

    QString error() const { return m_error; }

private:
    std::shared_ptr<CallbackState> m_state;
    const std::vector<UpdateItem> &m_items;
    UInt64 m_total = 0;
    QString m_error;
};

QString temporaryArchivePath(const QString &archivePath)
{
    return archivePath + QStringLiteral(".7zqt-")
        + QUuid::createUuid().toString(QUuid::Id128) + QStringLiteral(".tmp");
}

bool replaceFile(const QString &temporaryPath, const QString &destination,
                 const std::atomic_bool &cancel, QString &error)
{
    QFile input(temporaryPath);
    QSaveFile output(destination);
    if (!input.open(QIODevice::ReadOnly) || !output.open(QIODevice::WriteOnly)) {
        error = QStringLiteral("Could not replace archive: %1").arg(destination);
        return false;
    }
    QByteArray buffer(1024 * 1024, Qt::Uninitialized);
    while (!input.atEnd()) {
        if (cancel.load(std::memory_order_relaxed)) {
            output.cancelWriting();
            error = QStringLiteral("Operation canceled.");
            return false;
        }
        const qint64 count = input.read(buffer.data(), buffer.size());
        if (count <= 0 || output.write(buffer.constData(), count) != count) {
            output.cancelWriting();
            error = QStringLiteral("Could not write updated archive: %1").arg(destination);
            return false;
        }
    }
    if (!output.commit()) {
        error = QStringLiteral("Could not commit archive: %1").arg(destination);
        return false;
    }
    return true;
}

bool rewriteArchive(ArchiveLayer *layer, int formatIndex,
                    const std::vector<UpdateItem> &items, const QString &temporaryPath,
                    const std::shared_ptr<CallbackState> &state, QString &error)
{
    CMyComPtr<IOutArchive> outArchive;
    if (layer) {
        layer->archive.QueryInterface(IID_IOutArchive, &outArchive);
        if (!outArchive) {
            error = QStringLiteral("This archive format does not support updates.");
            return false;
        }
    } else {
        const HRESULT createResult = g_CodecsObj->CreateOutArchive(
            static_cast<unsigned>(formatIndex), outArchive);
        if (createResult != S_OK) {
            error = formatError(createResult);
            return false;
        }
    }

    CMyComPtr<ISetProperties> setProperties;
    outArchive.QueryInterface(IID_ISetProperties, &setProperties);
    if (setProperties) {
        const HRESULT propertyResult = setProperties->SetProperties(nullptr, nullptr, 0);
        if (propertyResult != S_OK) {
            error = formatError(propertyResult);
            return false;
        }
    }

    CMyComPtr<IOutStream> output;
    if (!makeOutputStream(temporaryPath, output)) {
        error = QStringLiteral("Could not create temporary archive data.");
        return false;
    }
    auto *callback = new UpdateCallback(state, items);
    CMyComPtr<IArchiveUpdateCallback> callbackRef =
        static_cast<IArchiveUpdateCallback *>(callback);
    const HRESULT result = outArchive->UpdateItems(
        output, static_cast<UInt32>(items.size()), callbackRef);
    if (state->isCanceled()) {
        error = QStringLiteral("Operation canceled.");
        output.Release();
        QFile::remove(temporaryPath);
        return false;
    }
    if (result != S_OK || !callback->error().isEmpty()) {
        error = callback->error().isEmpty() ? formatError(result) : callback->error();
        output.Release();
        QFile::remove(temporaryPath);
        return false;
    }
    CMyComPtr<IOutStreamFinish> finish;
    output.QueryInterface(IID_IOutStreamFinish, &finish);
    if (finish && finish->OutStreamFinish() != S_OK) {
        error = QStringLiteral("Could not flush temporary archive data.");
        output.Release();
        QFile::remove(temporaryPath);
        return false;
    }
    output.Release();
    return true;
}

bool makeRelativeInputList(const QStringList &sourcePaths, const QString &baseDirectory,
                           const QString &archivePath, QStringList &relativePaths,
                           QString &error)
{
    const QDir base(baseDirectory);
    const QString absoluteArchivePath = QFileInfo(archivePath).absoluteFilePath();
    for (const QString &source : sourcePaths) {
        const QFileInfo info(source);
        const QString absoluteSource = info.absoluteFilePath();
        if (!info.exists()) {
            error = QStringLiteral("Input does not exist: %1").arg(source);
            return false;
        }
        if (info.isSymLink()) {
            error = QStringLiteral("Symbolic links are not currently added to archives: %1")
                        .arg(source);
            return false;
        }
        if (absoluteSource == absoluteArchivePath)
            continue;
        if (info.isDir() && isPathWithin(absoluteSource, absoluteArchivePath)) {
            error = QStringLiteral("The output archive cannot be inside a selected source folder.");
            return false;
        }
        const QString relative = cleanMemberPath(base.relativeFilePath(absoluteSource));
        if (!SevenZipBackend::isSafeMemberPath(relative)) {
            error = QStringLiteral("Input is outside the selected base directory: %1").arg(source);
            return false;
        }
        relativePaths.push_back(relative);
    }
    if (relativePaths.isEmpty()) {
        error = QStringLiteral("No input files were selected.");
        return false;
    }
    return true;
}

bool collectUpdateItems(const QStringList &relativePaths, const QString &baseDirectory,
                        std::vector<UpdateItem> &items, QString &error)
{
    QSet<QString> seen;
    auto append = [&](const QString &source, const QString &relative) {
        const QString normalized = cleanMemberPath(relative);
        if (seen.contains(normalized))
            return true;
        const QFileInfo info(source);
        if (!info.exists() || info.isSymLink()) {
            error = QStringLiteral("Input is missing or is a symbolic link: %1").arg(source);
            return false;
        }
        UpdateItem item;
        item.path = normalized;
        item.sourcePath = info.absoluteFilePath();
        item.isDirectory = info.isDir();
        item.newData = true;
        item.newProperties = true;
        seen.insert(normalized);
        items.push_back(std::move(item));
        return true;
    };

    for (const QString &relative : relativePaths) {
        const QString source = QDir(baseDirectory).absoluteFilePath(relative);
        if (!append(source, relative))
            return false;
        if (!QFileInfo(source).isDir())
            continue;
        QDirIterator iterator(source, QDir::AllEntries | QDir::NoDotAndDotDot
                                       | QDir::Hidden | QDir::System,
                              QDirIterator::Subdirectories);
        while (iterator.hasNext()) {
            const QString child = iterator.next();
            const QString childRelative = QDir(baseDirectory).relativeFilePath(child);
            if (!append(child, childRelative))
                return false;
        }
    }
    return true;
}

int findFormatIndex(const QString &format, QString &error)
{
    if (loadCodecs() != S_OK || !g_CodecsObj) {
        error = QStringLiteral("The 7-Zip archive codecs could not be loaded.");
        return -1;
    }
    const int index = g_CodecsObj->FindOutFormatFromName(format.toStdWString().c_str());
    if (index < 0) {
        error = QStringLiteral("The linked 7-Zip build cannot create %1 archives.").arg(format);
        return -1;
    }
    return index;
}

bool propagateNestedUpdate(ArchiveSession &session, QString &currentPath,
                           const std::shared_ptr<CallbackState> &state, QString &error)
{
    for (qsizetype layerIndex = static_cast<qsizetype>(session.layers.size()) - 1;
         layerIndex > 0; --layerIndex) {
        ArchiveLayer &parent = *session.layers.at(static_cast<size_t>(layerIndex - 1));
        ArchiveLayer &child = *session.layers.at(static_cast<size_t>(layerIndex));
        if (child.parentItemIndex < 0 || currentPath.isEmpty()) {
            error = QStringLiteral("Could not locate the nested archive parent item.");
            return false;
        }

        QVector<ArchiveEntry> entries;
        if (!readEntries(parent, entries, error, state))
            return false;
        std::vector<UpdateItem> items;
        items.reserve(static_cast<size_t>(entries.size()));
        for (const ArchiveEntry &entry : entries) {
            UpdateItem item;
            item.path = entry.path;
            item.archiveIndex = static_cast<int>(entry.archiveIndex);
            if (item.archiveIndex == child.parentItemIndex) {
                item.sourcePath = currentPath;
                item.isDirectory = false;
                item.newData = true;
                item.newProperties = true;
            }
            items.push_back(std::move(item));
        }

        const QString updatedPath = temporaryArchivePath(parent.inputPath);
        if (!rewriteArchive(&parent, parent.formatIndex, items, updatedPath, state, error))
            return false;
        if (currentPath != session.layers.back()->inputPath)
            QFile::remove(currentPath);
        currentPath = updatedPath;
    }
    return true;
}

} // namespace SevenZipBackendInternal
