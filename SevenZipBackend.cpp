#include "SevenZipBackend.h"

#include "7zip/Common/CreateCoder.h"
#include "7zip/IPassword.h"
#include "7zip/PropID.h"
#include "7zip/UI/Common/LoadCodecs.h"
#include "Common/MyCom.h"
#include "Common/StringConvert.h"
#include "Windows/PropVariant.h"

#include <QDateTime>
#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QSaveFile>
#include <QSet>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QUuid>

#include <algorithm>
#include <limits>
#include <memory>
#include <mutex>
#include <vector>

#ifndef _WIN32
namespace NWindows::NDLL {

FString GetModuleDirPrefix()
{
    const QByteArray path = QCoreApplication::applicationDirPath().toLocal8Bit();
    FString prefix(path.constData());
    prefix.Add_PathSepar();
    return prefix;
}

}
#endif

namespace {

using NWindows::NCOM::CPropVariant;

CCodecs *g_CodecsObj = nullptr;
CExternalCodecs g_ExternalCodecs;
const CExternalCodecs *g_ExternalCodecs_Ptr = nullptr;
static CCodecs::CReleaser g_CodecsReleaser;
static std::mutex g_CodecsMutex;

struct CallbackState
{
    const std::atomic_bool &cancel;
    SevenZipBackend::ProgressCallback progress;
    SevenZipBackend::PasswordCallback passwordPrompt;
    std::mutex passwordMutex;
    std::optional<QString> password;
    bool passwordWasRequested = false;

    CallbackState(const std::atomic_bool &cancelFlag,
                  SevenZipBackend::ProgressCallback progressCallback,
                  SevenZipBackend::PasswordCallback passwordCallback)
        : cancel(cancelFlag), progress(std::move(progressCallback)),
          passwordPrompt(std::move(passwordCallback))
    {
    }

    bool isCanceled() const { return cancel.load(std::memory_order_relaxed); }

    void report(UInt64 completed, UInt64 total) const
    {
        if (progress)
            progress(completed, total);
    }

    HRESULT getPassword(BSTR *value)
    {
        if (!value)
            return E_INVALIDARG;
        *value = nullptr;
        std::lock_guard<std::mutex> lock(passwordMutex);
        if (!passwordWasRequested) {
            passwordWasRequested = true;
            if (!passwordPrompt)
                return E_ABORT;
            password = passwordPrompt();
        }
        if (!password)
            return E_ABORT;

        const std::wstring text = password->toStdWString();
        *value = SysAllocStringLen(text.data(), static_cast<UINT>(text.size()));
        return *value ? S_OK : E_OUTOFMEMORY;
    }

    HRESULT getPassword2(Int32 *isDefined, BSTR *value)
    {
        if (!isDefined || !value)
            return E_INVALIDARG;
        *isDefined = 0;
        *value = nullptr;
        if (!passwordPrompt)
            return S_OK;
        const HRESULT result = getPassword(value);
        if (result == S_OK)
            *isDefined = 1;
        return result;
    }
};

QString formatError(HRESULT result)
{
    return QStringLiteral("7-Zip returned error 0x%1.")
        .arg(static_cast<quint32>(result), 8, 16, QLatin1Char('0'));
}

HRESULT loadCodecs()
{
    std::lock_guard<std::mutex> lock(g_CodecsMutex);
    if (g_CodecsObj)
        return S_OK;

    g_CodecsObj = new CCodecs;
    g_ExternalCodecs.GetCodecs = g_CodecsObj;
    g_ExternalCodecs.GetHashers = g_CodecsObj;
    g_CodecsReleaser.Set(g_CodecsObj);

    HRESULT result = g_CodecsObj->Load();
    if (result == S_OK && !g_CodecsObj->Formats.IsEmpty()) {
        result = g_ExternalCodecs.Load();
        if (result == S_OK) {
            g_ExternalCodecs_Ptr = &g_ExternalCodecs;
            return S_OK;
        }
    } else if (result == S_OK) {
        result = E_NOTIMPL;
    }

    g_CodecsObj->CloseLibs();
    g_CodecsReleaser.Set(nullptr);
    g_CodecsObj = nullptr;
    g_ExternalCodecs.ClearAndRelease();
    g_ExternalCodecs_Ptr = nullptr;
    return result;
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

QString cleanMemberPath(QString path)
{
    path.replace(QLatin1Char('\\'), QLatin1Char('/'));
    while (path.startsWith(QStringLiteral("./")))
        path.remove(0, 2);
    while (path.endsWith(QLatin1Char('/')))
        path.chop(1);
    return path;
}

bool isPathWithin(const QString &parent, const QString &path)
{
    const QString relative = QDir(parent).relativeFilePath(path);
    return relative == QStringLiteral(".")
        || (relative != QStringLiteral("..") && !relative.startsWith(QStringLiteral("../")));
}

class QtInputStream final : public IInStream, public IStreamGetSize, public CMyUnknownImp
{
    Z7_COM_UNKNOWN_IMP_3(IInStream, ISequentialInStream, IStreamGetSize)

public:
    explicit QtInputStream(const QString &path)
    {
        m_file.setFileName(path);
        m_opened = m_file.open(QIODevice::ReadOnly);
    }

    HRESULT Read(void *data, UInt32 size, UInt32 *processedSize) throw() override
    {
        if (!processedSize)
            return E_INVALIDARG;
        *processedSize = 0;
        if (!m_opened)
            return E_FAIL;
        const qint64 count = m_file.read(static_cast<char *>(data), size);
        if (count < 0)
            return E_FAIL;
        *processedSize = static_cast<UInt32>(count);
        return S_OK;
    }

    HRESULT Seek(Int64 offset, UInt32 origin, UInt64 *newPosition) throw() override
    {
        if (!m_opened)
            return E_FAIL;
        qint64 base = 0;
        if (origin == STREAM_SEEK_CUR)
            base = m_file.pos();
        else if (origin == STREAM_SEEK_END)
            base = m_file.size();
        else if (origin != STREAM_SEEK_SET)
            return E_INVALIDARG;

        if ((offset < 0 && offset < -base)
            || (offset > 0 && base > std::numeric_limits<qint64>::max() - offset))
            return HRESULT_WIN32_ERROR_NEGATIVE_SEEK;
        const qint64 position = base + offset;
        if (position < 0 || !m_file.seek(position))
            return HRESULT_WIN32_ERROR_NEGATIVE_SEEK;
        if (newPosition)
            *newPosition = static_cast<UInt64>(position);
        return S_OK;
    }

    HRESULT GetSize(UInt64 *size) throw() override
    {
        if (!size || !m_opened)
            return E_INVALIDARG;
        *size = static_cast<UInt64>(m_file.size());
        return S_OK;
    }

    bool isOpen() const { return m_opened; }

private:
    QFile m_file;
    bool m_opened = false;
};

class QtOutputStream final : public IOutStream, public IOutStreamFinish, public CMyUnknownImp
{
    Z7_COM_UNKNOWN_IMP_3(IOutStream, ISequentialOutStream, IOutStreamFinish)

public:
    explicit QtOutputStream(const QString &path)
    {
        m_file.setFileName(path);
        m_opened = m_file.open(QIODevice::WriteOnly | QIODevice::Truncate);
    }

    HRESULT Write(const void *data, UInt32 size, UInt32 *processedSize) throw() override
    {
        if (!processedSize)
            return E_INVALIDARG;
        *processedSize = 0;
        if (!m_opened)
            return E_FAIL;
        const char *bytes = static_cast<const char *>(data);
        UInt32 written = 0;
        while (written < size) {
            const qint64 count = m_file.write(bytes + written, size - written);
            if (count <= 0) {
                *processedSize = written;
                return E_FAIL;
            }
            written += static_cast<UInt32>(count);
        }
        *processedSize = written;
        return S_OK;
    }

    HRESULT Seek(Int64 offset, UInt32 origin, UInt64 *newPosition) throw() override
    {
        if (!m_opened)
            return E_FAIL;
        qint64 base = 0;
        if (origin == STREAM_SEEK_CUR)
            base = m_file.pos();
        else if (origin == STREAM_SEEK_END)
            base = m_file.size();
        else if (origin != STREAM_SEEK_SET)
            return E_INVALIDARG;

        if ((offset < 0 && offset < -base)
            || (offset > 0 && base > std::numeric_limits<qint64>::max() - offset))
            return HRESULT_WIN32_ERROR_NEGATIVE_SEEK;
        const qint64 position = base + offset;
        if (position < 0 || !m_file.seek(position))
            return HRESULT_WIN32_ERROR_NEGATIVE_SEEK;
        if (newPosition)
            *newPosition = static_cast<UInt64>(position);
        return S_OK;
    }

    HRESULT SetSize(UInt64 size) throw() override
    {
        if (!m_opened || size > static_cast<UInt64>(std::numeric_limits<qint64>::max()))
            return E_INVALIDARG;
        return m_file.resize(static_cast<qint64>(size)) ? S_OK : E_FAIL;
    }

    HRESULT OutStreamFinish() throw() override
    {
        return m_opened && m_file.flush() ? S_OK : E_FAIL;
    }

    bool isOpen() const { return m_opened; }

private:
    QFile m_file;
    bool m_opened = false;
};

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

struct ArchiveLayer
{
    CMyComPtr<IInArchive> archive;
    CMyComPtr<IInStream> input;
    CMyComPtr<IArchiveOpenCallback> openCallback;
    CMyComPtr<IInArchiveGetStream> getStream;
    QString inputPath;
    int formatIndex = -1;
    int parentItemIndex = -1;

    ~ArchiveLayer()
    {
        if (archive)
            archive->Close();
    }
};

struct ArchiveSession
{
    std::vector<std::unique_ptr<ArchiveLayer>> layers;
    std::vector<std::unique_ptr<QTemporaryFile>> nestedFiles;
    std::vector<std::unique_ptr<QTemporaryDir>> nestedDirectories;

    ArchiveLayer *current() const
    {
        return layers.empty() ? nullptr : layers.back().get();
    }
};

struct UpdateItem
{
    QString path;
    QString sourcePath;
    int archiveIndex = -1;
    bool isDirectory = false;
    bool newData = false;
    bool newProperties = false;
};

bool makeInputStream(const QString &path, CMyComPtr<IInStream> &input)
{
    auto *stream = new QtInputStream(path);
    if (!stream->isOpen()) {
        delete stream;
        return false;
    }
    input = static_cast<IInStream *>(stream);
    return true;
}

bool makeOutputStream(const QString &path, CMyComPtr<IOutStream> &output)
{
    auto *stream = new QtOutputStream(path);
    if (!stream->isOpen()) {
        delete stream;
        return false;
    }
    output = static_cast<IOutStream *>(stream);
    return true;
}

void setExternalCodecs(IUnknown *handler)
{
    CMyComPtr<ISetCompressCodecsInfo> setCodecs;
    handler->QueryInterface(IID_ISetCompressCodecsInfo, reinterpret_cast<void **>(&setCodecs));
    if (setCodecs)
        setCodecs->SetCompressCodecsInfo(g_CodecsObj);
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
        setExternalCodecs(candidate);
        const HRESULT openResult = candidate->Open(
            layer.input, nullptr, layer.openCallback);
        if (openResult == S_OK) {
            layer.archive = candidate;
            layer.formatIndex = static_cast<int>(index);
            layer.archive.QueryInterface(IID_IInArchiveGetStream, &layer.getStream);
            layer.inputPath = streamPath;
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
    if (!makeInputStream(streamPath, input)) {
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

bool openSession(const ArchiveLocation &location, ArchiveSession &session,
                 QString &error, const std::shared_ptr<CallbackState> &state)
{
    auto topLayer = std::make_unique<ArchiveLayer>();
    if (!openLayer(location.path, location.path, state, *topLayer, error))
        return false;
    session.layers.push_back(std::move(topLayer));

    for (const QString &nestedMember : location.nestedMembers) {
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

        if (parent->getStream) {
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
        auto tempFile = std::make_unique<QTemporaryFile>(
            QDir::temp().filePath(QStringLiteral("7zqt-inner-XXXXXX")));
        bool streamUnavailable = false;
        QString tempPath;
        if (spoolMember(*parent, it->archiveIndex, *tempFile, state,
                        streamUnavailable, error)) {
            tempPath = tempFile->fileName();
            session.nestedFiles.push_back(std::move(tempFile));
        } else if (streamUnavailable) {
            std::unique_ptr<QTemporaryDir> temporaryDirectory;
            if (!extractToTemp(*parent, it->archiveIndex, wanted, state,
                               temporaryDirectory, tempPath, error))
                return false;
            session.nestedDirectories.push_back(std::move(temporaryDirectory));
        } else {
            return false;
        }

        auto nestedLayer = std::make_unique<ArchiveLayer>();
        if (!openLayer(wanted, tempPath, state, *nestedLayer, error))
            return false;
        nestedLayer->parentItemIndex = static_cast<int>(it->archiveIndex);
        session.layers.push_back(std::move(nestedLayer));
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
        setExternalCodecs(outArchive);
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

std::shared_ptr<CallbackState> makeState(
    const std::atomic_bool &cancel,
    const SevenZipBackend::ProgressCallback &progress,
    const SevenZipBackend::PasswordCallback &password)
{
    return std::make_shared<CallbackState>(cancel, progress, password);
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

} // namespace

bool SevenZipBackend::isAvailable()
{
    return loadCodecs() == S_OK && g_CodecsObj && !g_CodecsObj->Formats.IsEmpty();
}

bool SevenZipBackend::isSafeMemberPath(const QString &path)
{
    if (path.isEmpty() || path.contains(QChar::Null))
        return false;
    QString normalized = path;
    normalized.replace(QLatin1Char('\\'), QLatin1Char('/'));
    if (normalized.startsWith(QLatin1Char('/'))
        || (normalized.size() > 1 && normalized.at(1) == QLatin1Char(':')))
        return false;
    const QStringList components = normalized.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    for (const QString &component : components) {
        if (component == QStringLiteral("..") || component.contains(QLatin1Char(':')))
            return false;
    }
    return !components.isEmpty();
}

bool SevenZipBackend::listArchive(const QString &path, QVector<ArchiveEntry> &entries,
                                  QString &error, const std::atomic_bool &cancel,
                                  const ProgressCallback &progress)
{
    return listArchive(ArchiveLocation{path, {}}, entries, error, cancel, progress);
}

bool SevenZipBackend::listArchive(const ArchiveLocation &location,
                                  QVector<ArchiveEntry> &entries, QString &error,
                                  const std::atomic_bool &cancel,
                                  const ProgressCallback &progress,
                                  const PasswordCallback &password)
{
    const auto state = makeState(cancel, progress, password);
    ArchiveSession session;
    if (!openSession(location, session, error, state))
        return false;
    return readEntries(*session.current(), entries, error, state);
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
