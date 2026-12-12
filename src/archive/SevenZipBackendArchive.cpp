#include "SevenZipBackendInternal.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDataStream>
#include <QDir>
#include <QFileInfo>
#include <QTemporaryFile>
#include <QUuid>

#include <algorithm>

namespace SevenZipBackendInternal {
namespace {

std::mutex g_nestedArchiveCacheMutex;
QHash<QString, std::shared_ptr<QTemporaryDir>> g_nestedArchiveCache;

QString nestedArchiveCacheKey(const ArchiveLocation &location, qsizetype nestedIndex)
{
    const QFileInfo archiveInfo(location.path);
    QByteArray identity;
    QDataStream stream(&identity, QIODevice::WriteOnly);
    const QString canonicalPath = archiveInfo.canonicalFilePath();
    stream << (canonicalPath.isEmpty() ? archiveInfo.absoluteFilePath() : canonicalPath)
           << archiveInfo.size() << archiveInfo.lastModified().toMSecsSinceEpoch();
    for (qsizetype index = 0; index <= nestedIndex; ++index)
        stream << cleanMemberPath(location.nestedMembers.at(index));
    return QString::fromLatin1(
        QCryptographicHash::hash(identity, QCryptographicHash::Sha256).toHex());
}

bool extractNestedArchiveToCache(const ArchiveLocation &location, qsizetype nestedIndex,
                                 ArchiveLayer &parent, UInt32 itemIndex,
                                 const QString &memberPath,
                                 const std::shared_ptr<CallbackState> &state,
                                 ArchiveSession &session, QString &outputPath,
                                 QString &error)
{
    const QString key = nestedArchiveCacheKey(location, nestedIndex);
    std::shared_ptr<QTemporaryDir> directory;
    {
        std::lock_guard<std::mutex> lock(g_nestedArchiveCacheMutex);
        directory = g_nestedArchiveCache.value(key);
    }

    if (directory) {
        outputPath = QDir(directory->path()).filePath(memberPath);
        if (QFileInfo(outputPath).isFile()) {
            session.nestedDirectories.push_back(std::move(directory));
            return true;
        }
        std::lock_guard<std::mutex> lock(g_nestedArchiveCacheMutex);
        if (g_nestedArchiveCache.value(key) == directory)
            g_nestedArchiveCache.remove(key);
        directory.reset();
    }

    if (!extractToTemp(parent, itemIndex, memberPath, state, directory, outputPath, error))
        return false;
    if (state->isCanceled()) {
        error = QStringLiteral("Operation canceled.");
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(g_nestedArchiveCacheMutex);
        if (state->isCanceled()) {
            error = QStringLiteral("Operation canceled.");
            return false;
        }
        const auto existing = g_nestedArchiveCache.constFind(key);
        if (existing != g_nestedArchiveCache.cend()
            && QFileInfo(QDir(existing.value()->path()).filePath(memberPath)).isFile()) {
            directory = existing.value();
            outputPath = QDir(directory->path()).filePath(memberPath);
        } else {
            g_nestedArchiveCache.insert(key, directory);
        }
    }
    session.nestedDirectories.push_back(std::move(directory));
    return true;
}

} // namespace

void clearNestedArchiveCache()
{
    std::lock_guard<std::mutex> lock(g_nestedArchiveCacheMutex);
    g_nestedArchiveCache.clear();
}

QString fromBstr(BSTR value)
{
    return value ? QString::fromWCharArray(value, static_cast<qsizetype>(SysStringLen(value)))
                 : QString();
}

QString getStringProperty(IInArchive *archive, UInt32 index, PROPID propertyId)
{
    CPropVariant value;
    if (archive->GetProperty(index, propertyId, &value) != S_OK || value.vt != VT_BSTR)
        return {};
    return fromBstr(value.bstrVal);
}

quint64 getUnsignedProperty(IInArchive *archive, UInt32 index, PROPID propertyId)
{
    CPropVariant value;
    if (archive->GetProperty(index, propertyId, &value) != S_OK)
        return 0;
    if (value.vt == VT_UI8)
        return value.uhVal.QuadPart;
    if (value.vt == VT_UI4)
        return value.ulVal;
    if (value.vt == VT_UI2)
        return value.uiVal;
    return 0;
}

bool getBoolProperty(IInArchive *archive, UInt32 index, PROPID propertyId)
{
    CPropVariant value;
    if (archive->GetProperty(index, propertyId, &value) != S_OK)
        return false;
    if (value.vt == VT_BOOL)
        return value.boolVal != VARIANT_FALSE;
    if (value.vt == VT_UI4)
        return value.ulVal != 0;
    return false;
}

QString inferredCompressedStreamName(const QString &archiveName)
{
    QString name = QFileInfo(archiveName).fileName();
    const QString lowerName = name.toLower();
    static const QStringList tarSuffixes = {
        QStringLiteral(".tgz"), QStringLiteral(".tpz"), QStringLiteral(".tbz"),
        QStringLiteral(".tbz2"), QStringLiteral(".txz"), QStringLiteral(".tzst")
    };
    for (const QString &suffix : tarSuffixes) {
        if (lowerName.endsWith(suffix))
            return name.left(name.size() - suffix.size()) + QStringLiteral(".tar");
    }

    static const QStringList streamSuffixes = {
        QStringLiteral("gz"), QStringLiteral("gzip"), QStringLiteral("bz2"),
        QStringLiteral("bzip2"), QStringLiteral("xz"), QStringLiteral("zst"),
        QStringLiteral("lzma"), QStringLiteral("z")
    };
    const QString suffix = QFileInfo(name).suffix().toLower();
    if (!streamSuffixes.contains(suffix))
        return {};
    name.chop(suffix.size() + 1);
    return name.isEmpty() ? QStringLiteral("data") : name;
}

QString getDateProperty(IInArchive *archive, UInt32 index)
{
    CPropVariant value;
    if (archive->GetProperty(index, kpidMTime, &value) != S_OK || value.vt != VT_FILETIME)
        return {};
    const quint64 ticks = (static_cast<quint64>(value.filetime.dwHighDateTime) << 32)
        | value.filetime.dwLowDateTime;
    constexpr quint64 windowsEpochOffset = 116444736000000000ULL;
    if (ticks < windowsEpochOffset)
        return {};
    return QDateTime::fromMSecsSinceEpoch(
               static_cast<qint64>((ticks - windowsEpochOffset) / 10000))
        .toLocalTime().toString(Qt::ISODate);
}

class ArchiveOpenCallback final : public IArchiveOpenCallback,
                                  public IProgress,
                                  public ICryptoGetTextPassword,
                                  public CMyUnknownImp
{
    Z7_COM_QI_BEGIN2(IArchiveOpenCallback)
    Z7_COM_QI_ENTRY(IProgress)
    Z7_COM_QI_ENTRY(ICryptoGetTextPassword)
    Z7_COM_QI_END
    Z7_COM_ADDREF_RELEASE

public:
    explicit ArchiveOpenCallback(std::shared_ptr<CallbackState> state)
        : m_state(std::move(state))
    {
    }

    HRESULT SetTotal(const UInt64 *files, const UInt64 *bytes) throw() override
    {
        m_total = bytes ? *bytes : (files ? *files : 0);
        m_state->report(0, m_total);
        return m_state->isCanceled() ? E_ABORT : S_OK;
    }

    HRESULT SetCompleted(const UInt64 *files, const UInt64 *bytes) throw() override
    {
        m_state->report(bytes ? *bytes : (files ? *files : 0), m_total);
        return m_state->isCanceled() ? E_ABORT : S_OK;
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

    HRESULT CryptoGetTextPassword(BSTR *password) throw() override
    {
        return m_state->getPassword(password);
    }

private:
    std::shared_ptr<CallbackState> m_state;
    UInt64 m_total = 0;
};

ArchiveLayer::~ArchiveLayer()
{
    if (archive)
        archive->Close();
}

ArchiveLayer *ArchiveSession::current() const
{
    return layers.empty() ? nullptr : layers.back().get();
}

bool openLayerFromStream(const QString &path, IInStream *input, const QString &streamPath,
                         const std::shared_ptr<CallbackState> &state,
                         ArchiveLayer &layer, QString &error)
{
    if (loadCodecs() != S_OK || !g_CodecsObj || g_CodecsObj->Formats.IsEmpty()) {
        error = QStringLiteral("The 7-Zip archive codecs could not be loaded.");
        return false;
    }
    if (!input) {
        error = QStringLiteral("Could not open archive stream: %1").arg(streamPath);
        return false;
    }
    layer.input = input;

    auto *callback = new ArchiveOpenCallback(state);
    layer.openCallback = static_cast<IArchiveOpenCallback *>(callback);

    const std::wstring archiveName = path.toStdWString();
    const int preferred = g_CodecsObj->FindFormatForArchiveName(archiveName.c_str());
    std::vector<unsigned> candidates;
    if (preferred >= 0)
        candidates.push_back(static_cast<unsigned>(preferred));
    for (unsigned index = 0; index < g_CodecsObj->Formats.Size(); ++index) {
        if (static_cast<int>(index) != preferred)
            candidates.push_back(index);
    }

    HRESULT lastResult = S_FALSE;
    for (unsigned index : candidates) {
        UInt64 position = 0;
        if (layer.input->Seek(0, STREAM_SEEK_SET, &position) != S_OK) {
            error = QStringLiteral("Could not rewind archive stream.");
            return false;
        }

        CMyComPtr<IInArchive> candidate;
        const HRESULT createResult = g_CodecsObj->CreateInArchive(index, candidate);
        if (createResult != S_OK) {
            lastResult = createResult;
            continue;
        }
        const HRESULT openResult = candidate->Open(
            layer.input, nullptr, layer.openCallback);
        if (openResult == S_OK) {
            layer.archive = candidate;
            layer.formatIndex = static_cast<int>(index);
            layer.archive.QueryInterface(IID_IInArchiveGetStream, &layer.getStream);
            layer.inputPath = streamPath;
            layer.archiveName = path;
            return true;
        }
        candidate->Close();
        lastResult = openResult;
        if (state->isCanceled()) {
            error = QStringLiteral("Operation canceled.");
            return false;
        }
        if (openResult != S_FALSE && static_cast<int>(index) == preferred) {
            error = formatError(openResult);
            return false;
        }
    }
    error = lastResult == S_FALSE
        ? QStringLiteral("The file is not a supported archive or its format is unavailable.")
        : formatError(lastResult);
    return false;
}

bool openLayer(const QString &path, const QString &streamPath,
               const std::shared_ptr<CallbackState> &state,
               ArchiveLayer &layer, QString &error)
{
    CMyComPtr<IInStream> input;
    if (!makeInputStream(streamPath, input, &state->cancel)) {
        error = QStringLiteral("Could not open archive stream: %1").arg(streamPath);
        return false;
    }
    return openLayerFromStream(path, input, streamPath, state, layer, error);
}

bool readEntries(ArchiveLayer &layer, QVector<ArchiveEntry> &entries,
                 QString &error, const std::shared_ptr<CallbackState> &state)
{
    UInt32 count = 0;
    const HRESULT countResult = layer.archive->GetNumberOfItems(&count);
    if (countResult != S_OK) {
        error = formatError(countResult);
        return false;
    }
    entries.clear();
    entries.reserve(static_cast<qsizetype>(count));
    const QString inferredName = count == 1
        ? inferredCompressedStreamName(layer.archiveName) : QString();

    for (UInt32 index = 0; index < count; ++index) {
        if (state->isCanceled()) {
            error = QStringLiteral("Operation canceled.");
            return false;
        }
        if (index % 256 == 0 || index + 1 == count)
            state->report(index + 1, count);
        if (state->isCanceled()) {
            error = QStringLiteral("Operation canceled.");
            return false;
        }

        ArchiveEntry entry;
        entry.archiveIndex = index;
        entry.path = cleanMemberPath(getStringProperty(layer.archive, index, kpidPath));
        if (entry.path.isEmpty())
            entry.path = cleanMemberPath(getStringProperty(layer.archive, index, kpidName));
        if (entry.path.isEmpty())
            entry.path = inferredName;
        if (entry.path.isEmpty())
            continue;
        entry.size = getUnsignedProperty(layer.archive, index, kpidSize);
        entry.isDirectory = getBoolProperty(layer.archive, index, kpidIsDir);
        entry.modified = getDateProperty(layer.archive, index);
        const quint64 attributes = getUnsignedProperty(layer.archive, index, kpidPosixAttrib);
        entry.attributes = attributes
            ? QString::number(attributes, 8)
            : QString::number(getUnsignedProperty(layer.archive, index, kpidAttrib), 8);
        const quint64 crc = getUnsignedProperty(layer.archive, index, kpidCRC);
        if (crc)
            entry.crc = QStringLiteral("%1").arg(crc, 8, 16, QLatin1Char('0')).toUpper();
        const QString symLink = getStringProperty(layer.archive, index, kpidSymLink);
        const QString hardLink = getStringProperty(layer.archive, index, kpidHardLink);
        entry.safePath = SevenZipBackend::isSafeMemberPath(entry.path)
            && symLink.isEmpty() && hardLink.isEmpty()
            && getUnsignedProperty(layer.archive, index, kpidNtReparse) == 0;
        entries.push_back(std::move(entry));
    }
    return true;
}

bool spoolMember(ArchiveLayer &layer, UInt32 itemIndex, QTemporaryFile &destination,
                 const std::shared_ptr<CallbackState> &state, bool &streamUnavailable,
                 QString &error)
{
    streamUnavailable = false;
    if (!layer.getStream) {
        streamUnavailable = true;
        error = QStringLiteral("This archive format cannot stream nested archive members.");
        return false;
    }

    CMyComPtr<ISequentialInStream> input;
    const HRESULT streamResult = layer.getStream->GetStream(itemIndex, &input);
    if (streamResult != S_OK || !input) {
        streamUnavailable = streamResult == S_OK && !input;
        error = streamResult == S_OK
            ? QStringLiteral("The selected archive member has no readable stream.")
            : formatError(streamResult);
        return false;
    }
    if (!destination.open()) {
        error = QStringLiteral("Could not create temporary storage for a nested archive.");
        return false;
    }

    QByteArray buffer(1024 * 1024, Qt::Uninitialized);
    UInt64 completed = 0;
    const quint64 total = getUnsignedProperty(layer.archive, itemIndex, kpidSize);
    for (;;) {
        if (state->isCanceled()) {
            error = QStringLiteral("Operation canceled.");
            return false;
        }
        UInt32 processed = 0;
        const HRESULT readResult = input->Read(buffer.data(),
                                               static_cast<UInt32>(buffer.size()), &processed);
        if (readResult != S_OK) {
            error = formatError(readResult);
            return false;
        }
        if (processed == 0)
            break;
        if (destination.write(buffer.constData(), processed) != processed) {
            error = QStringLiteral("Could not write temporary nested archive data.");
            return false;
        }
        completed += processed;
        state->report(completed, total);
    }
    if (!destination.flush()) {
        error = QStringLiteral("Could not flush temporary nested archive data.");
        return false;
    }
    return true;
}

bool openSession(const ArchiveLocation &location, ArchiveSession &session,
                 QString &error, const std::shared_ptr<CallbackState> &state)
{
    auto topLayer = std::make_unique<ArchiveLayer>();
    if (!openLayer(location.path, location.path, state, *topLayer, error))
        return false;
    session.layers.push_back(std::move(topLayer));

    for (qsizetype nestedIndex = 0; nestedIndex < location.nestedMembers.size();
         ++nestedIndex) {
        const QString &nestedMember = location.nestedMembers.at(nestedIndex);
        ArchiveLayer *parent = session.current();
        QVector<ArchiveEntry> entries;
        if (!readEntries(*parent, entries, error, state))
            return false;
        const QString wanted = cleanMemberPath(nestedMember);
        auto it = std::find_if(entries.cbegin(), entries.cend(),
                               [&wanted](const ArchiveEntry &entry) {
            return cleanMemberPath(entry.path) == wanted;
        });
        if (it == entries.cend()) {
            error = QStringLiteral("Nested archive member was not found: %1").arg(wanted);
            return false;
        }
        if (it->isDirectory || !it->safePath) {
            error = QStringLiteral("The selected nested archive member is not a safe file: %1")
                        .arg(wanted);
            return false;
        }

        const bool isXzLayer = parent->formatIndex >= 0 && g_CodecsObj
            && static_cast<unsigned>(parent->formatIndex) < g_CodecsObj->Formats.Size()
            && g_CodecsObj->Formats[static_cast<unsigned>(parent->formatIndex)].Is_Xz();
        if (!isXzLayer && parent->getStream) {
            CMyComPtr<ISequentialInStream> memberStream;
            const HRESULT streamResult =
                parent->getStream->GetStream(it->archiveIndex, &memberStream);
            if (streamResult == S_OK && memberStream) {
                CMyComPtr<IInStream> nestedInput;
                memberStream.QueryInterface(IID_IInStream, &nestedInput);
                if (nestedInput) {
                    auto nestedLayer = std::make_unique<ArchiveLayer>();
                    const QString syntheticPath = QDir::temp().filePath(
                        QStringLiteral("7zqt-inner-%1")
                            .arg(QUuid::createUuid().toString(QUuid::Id128)));
                    if (openLayerFromStream(wanted, nestedInput, syntheticPath, state,
                                            *nestedLayer, error)) {
                        nestedLayer->parentItemIndex = static_cast<int>(it->archiveIndex);
                        session.layers.push_back(std::move(nestedLayer));
                        continue;
                    }
                }
            }
        }

        error.clear();
        QString tempPath;
        if (isXzLayer) {
            if (!extractNestedArchiveToCache(location, nestedIndex, *parent,
                                             it->archiveIndex, wanted, state, session,
                                             tempPath, error))
                return false;
        } else {
            auto tempFile = std::make_unique<QTemporaryFile>(
                QDir::temp().filePath(QStringLiteral("7zqt-inner-XXXXXX")));
            bool streamUnavailable = false;
            if (spoolMember(*parent, it->archiveIndex, *tempFile, state,
                            streamUnavailable, error)) {
                tempPath = tempFile->fileName();
                session.nestedFiles.push_back(std::move(tempFile));
            } else if (streamUnavailable) {
                if (!extractNestedArchiveToCache(location, nestedIndex, *parent,
                                                 it->archiveIndex, wanted, state, session,
                                                 tempPath, error))
                    return false;
            } else {
                return false;
            }
        }

        auto nestedLayer = std::make_unique<ArchiveLayer>();
        if (!openLayer(wanted, tempPath, state, *nestedLayer, error))
            return false;
        nestedLayer->parentItemIndex = static_cast<int>(it->archiveIndex);
        session.layers.push_back(std::move(nestedLayer));
    }
    return true;
}

} // namespace SevenZipBackendInternal
