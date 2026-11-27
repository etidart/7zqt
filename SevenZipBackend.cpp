#include "SevenZipBackend.h"

#include "7zip/UI/Agent/Agent.h"
#include "7zip/UI/Agent/IFolderArchive.h"
#include "7zip/PropID.h"
#include "Common/MyCom.h"
#include "Common/StringConvert.h"
#include "Windows/PropVariant.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QUuid>

#include <algorithm>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

namespace {

using NWindows::NCOM::CPropVariant;

struct CallbackState
{
    const std::atomic_bool &cancel;
    const SevenZipBackend::ProgressCallback &progress;
    const SevenZipBackend::PasswordCallback &passwordPrompt;
    std::optional<QString> password;
    bool passwordWasRequested = false;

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

QString fromBstr(BSTR value)
{
    return value ? QString::fromWCharArray(value, static_cast<qsizetype>(SysStringLen(value)))
                 : QString();
}

QString getStringProperty(IFolderFolder *folder, UInt32 index, PROPID propertyId)
{
    CPropVariant value;
    if (folder->GetProperty(index, propertyId, &value) != S_OK || value.vt != VT_BSTR)
        return {};
    return fromBstr(value.bstrVal);
}

quint64 getUnsignedProperty(IFolderFolder *folder, UInt32 index, PROPID propertyId)
{
    CPropVariant value;
    if (folder->GetProperty(index, propertyId, &value) != S_OK)
        return 0;
    if (value.vt == VT_UI8)
        return value.uhVal.QuadPart;
    if (value.vt == VT_UI4)
        return value.ulVal;
    if (value.vt == VT_UI2)
        return value.uiVal;
    return 0;
}

bool getBoolProperty(IFolderFolder *folder, UInt32 index, PROPID propertyId)
{
    CPropVariant value;
    if (folder->GetProperty(index, propertyId, &value) != S_OK)
        return false;
    if (value.vt == VT_BOOL)
        return value.boolVal != VARIANT_FALSE;
    if (value.vt == VT_UI4)
        return value.ulVal != 0;
    return false;
}

QString getDateProperty(IFolderFolder *folder, UInt32 index)
{
    CPropVariant value;
    if (folder->GetProperty(index, kpidMTime, &value) != S_OK || value.vt != VT_FILETIME)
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
        const UInt64 total = bytes ? *bytes : (files ? *files : 0);
        m_total = total;
        m_state->report(0, total);
        return m_state->isCanceled() ? E_ABORT : S_OK;
    }

    HRESULT SetCompleted(const UInt64 *files, const UInt64 *bytes) throw() override
    {
        const UInt64 completed = bytes ? *bytes : (files ? *files : 0);
        m_state->report(completed, m_total);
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

class ExtractCallback final : public IFolderArchiveExtractCallback,
                              public ICryptoGetTextPassword,
                              public CMyUnknownImp
{
    Z7_COM_QI_BEGIN2(IFolderArchiveExtractCallback)
    Z7_COM_QI_ENTRY(ICryptoGetTextPassword)
    Z7_COM_QI_END
    Z7_COM_ADDREF_RELEASE

public:
    explicit ExtractCallback(std::shared_ptr<CallbackState> state)
        : m_state(std::move(state))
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

    HRESULT AskOverwrite(const wchar_t *, const FILETIME *, const UInt64 *,
                         const wchar_t *, const FILETIME *, const UInt64 *,
                         Int32 *answer) throw() override
    {
        if (!answer)
            return E_INVALIDARG;
        *answer = NOverwriteAnswer::kNo;
        return m_state->isCanceled() ? E_ABORT : S_OK;
    }

    HRESULT PrepareOperation(const wchar_t *, Int32, Int32, const UInt64 *) throw() override
    {
        return m_state->isCanceled() ? E_ABORT : S_OK;
    }

    HRESULT MessageError(const wchar_t *message) throw() override
    {
        if (message && m_error.isEmpty())
            m_error = QString::fromWCharArray(message);
        return m_state->isCanceled() ? E_ABORT : S_OK;
    }

    HRESULT SetOperationResult(Int32 result, Int32) throw() override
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
    UInt64 m_total = 0;
    QString m_error;
};

class UpdateCallback final : public IFolderArchiveUpdateCallback,
                             public ICryptoGetTextPassword,
                             public ICryptoGetTextPassword2,
                             public CMyUnknownImp
{
    Z7_COM_QI_BEGIN2(IFolderArchiveUpdateCallback)
    Z7_COM_QI_ENTRY(ICryptoGetTextPassword)
    Z7_COM_QI_ENTRY(ICryptoGetTextPassword2)
    Z7_COM_QI_END
    Z7_COM_ADDREF_RELEASE

public:
    explicit UpdateCallback(std::shared_ptr<CallbackState> state)
        : m_state(std::move(state))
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

    HRESULT CompressOperation(const wchar_t *) throw() override
    {
        return m_state->isCanceled() ? E_ABORT : S_OK;
    }

    HRESULT DeleteOperation(const wchar_t *) throw() override
    {
        return m_state->isCanceled() ? E_ABORT : S_OK;
    }

    HRESULT OperationResult(Int32 result) throw() override
    {
        if (result != NArchive::NExtract::NOperationResult::kOK && m_error.isEmpty())
            m_error = QStringLiteral("7-Zip could not update an item (result %1).").arg(result);
        return m_state->isCanceled() ? E_ABORT : S_OK;
    }

    HRESULT UpdateErrorMessage(const wchar_t *message) throw() override
    {
        if (message && m_error.isEmpty())
            m_error = QString::fromWCharArray(message);
        return m_state->isCanceled() ? E_ABORT : S_OK;
    }

    HRESULT SetNumFiles(UInt64 files) throw() override
    {
        m_state->report(0, files);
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
    UInt64 m_total = 0;
    QString m_error;
};

struct ArchiveLayer
{
    CMyComPtr<IInFolderArchive> agent;
    CMyComPtr<IOutFolderArchive> updater;
    CAgent *agentSpec = nullptr;
    CMyComPtr<IInStream> input;
    CMyComPtr<IArchiveOpenCallback> openCallback;
    CMyComPtr<IFolderFolder> folder;
    CMyComPtr<IFolderGetItemName> itemNames;
    CMyComPtr<IArchiveFolderInternal> internalFolder;
    QString inputPath;
    int parentItemIndex = -1;

    ~ArchiveLayer()
    {
        if (agent)
            agent->Close();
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

bool openLayer(const QString &path, const QString &streamPath,
               const std::shared_ptr<CallbackState> &state,
               ArchiveLayer &layer, QString &error)
{
    if (LoadGlobalCodecs() != S_OK || !g_CodecsObj || g_CodecsObj->Formats.IsEmpty()) {
        error = QStringLiteral("The upstream 7-Zip Agent could not load its archive codecs.");
        return false;
    }
    if (!makeInputStream(streamPath, layer.input)) {
        error = QStringLiteral("Could not open archive stream: %1").arg(streamPath);
        return false;
    }

    auto *callback = new ArchiveOpenCallback(state);
    layer.openCallback = static_cast<IArchiveOpenCallback *>(callback);

    auto *agent = new CAgent;
    layer.agent = static_cast<IInFolderArchive *>(agent);
    layer.agent.QueryInterface(IID_IOutFolderArchive, &layer.updater);
    layer.agentSpec = agent;

    const std::wstring archiveName = path.toStdWString();
    const HRESULT openResult = layer.agent->Open(
        layer.input, archiveName.c_str(), L"", nullptr, layer.openCallback);
    if (openResult != S_OK) {
        error = state->isCanceled() ? QStringLiteral("Operation canceled.")
            : openResult == S_FALSE
            ? QStringLiteral("The file is not a supported archive or its format is unavailable.")
            : formatError(openResult);
        return false;
    }

    agent->_progress_ArchiveOpenCallback_for_Open = layer.openCallback;
    agent->_progress_for_Open = static_cast<IProgress *>(callback);
    const HRESULT bindResult = layer.agent->BindToRootFolder(&layer.folder);
    agent->_progress_ArchiveOpenCallback_for_Open = nullptr;
    agent->_progress_for_Open = nullptr;
    if (bindResult != S_OK || !layer.folder) {
        error = state->isCanceled() ? QStringLiteral("Operation canceled.")
            : bindResult == S_OK
            ? QStringLiteral("The 7-Zip Agent did not provide an archive folder.")
            : formatError(bindResult);
        return false;
    }

    layer.folder.QueryInterface(IID_IFolderGetItemName, &layer.itemNames);
    layer.folder.QueryInterface(IID_IArchiveFolderInternal, &layer.internalFolder);

    CMyComPtr<IFolderSetFlatMode> flatMode;
    layer.folder.QueryInterface(IID_IFolderSetFlatMode, &flatMode);
    if (flatMode) {
        const HRESULT flatResult = flatMode->SetFlatMode(1);
        if (flatResult != S_OK) {
            error = formatError(flatResult);
            return false;
        }
    }
    const HRESULT loadResult = layer.folder->LoadItems();
    if (loadResult != S_OK) {
        error = formatError(loadResult);
        return false;
    }
    layer.inputPath = streamPath;
    return true;
}

bool readEntries(ArchiveLayer &layer, QVector<ArchiveEntry> &entries,
                 QString &error, const std::shared_ptr<CallbackState> &state)
{
    UInt32 count = 0;
    const HRESULT countResult = layer.folder->GetNumberOfItems(&count);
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
        entry.path = getStringProperty(layer.folder, index, kpidPath);
        if (entry.path.isEmpty() && layer.itemNames) {
            const wchar_t *name = nullptr;
            const wchar_t *prefix = nullptr;
            unsigned nameLength = 0;
            unsigned prefixLength = 0;
            const HRESULT nameResult =
                layer.itemNames->GetItemName(index, &name, &nameLength);
            const HRESULT prefixResult =
                layer.itemNames->GetItemPrefix(index, &prefix, &prefixLength);
            if (nameResult != S_OK || prefixResult != S_OK) {
                error = formatError(nameResult != S_OK ? nameResult : prefixResult);
                return false;
            }
            entry.path = QString::fromWCharArray(prefix, static_cast<qsizetype>(prefixLength))
                + QString::fromWCharArray(name, static_cast<qsizetype>(nameLength));
        } else if (entry.path.isEmpty()) {
            entry.path = getStringProperty(layer.folder, index, kpidName);
        }
        entry.path = cleanMemberPath(entry.path);
        if (entry.path.isEmpty())
            continue;
        entry.size = getUnsignedProperty(layer.folder, index, kpidSize);
        entry.isDirectory = getBoolProperty(layer.folder, index, kpidIsDir);
        entry.modified = getDateProperty(layer.folder, index);
        const quint64 attributes = getUnsignedProperty(layer.folder, index, kpidPosixAttrib);
        entry.attributes = attributes
            ? QString::number(attributes, 8)
            : QString::number(getUnsignedProperty(layer.folder, index, kpidAttrib), 8);
        const quint64 crc = getUnsignedProperty(layer.folder, index, kpidCRC);
        if (crc)
            entry.crc = QStringLiteral("%1").arg(crc, 8, 16, QLatin1Char('0')).toUpper();
        const QString symLink = getStringProperty(layer.folder, index, kpidSymLink);
        const QString hardLink = getStringProperty(layer.folder, index, kpidHardLink);
        entry.safePath = SevenZipBackend::isSafeMemberPath(entry.path)
            && symLink.isEmpty() && hardLink.isEmpty()
            && getUnsignedProperty(layer.folder, index, kpidNtReparse) == 0;
        entries.push_back(std::move(entry));
    }
    return true;
}

bool spoolMember(ArchiveLayer &layer, UInt32 itemIndex, QTemporaryFile &destination,
                 const std::shared_ptr<CallbackState> &state, bool &streamUnavailable,
                 QString &error)
{
    streamUnavailable = false;
    CMyComPtr<IInArchiveGetStream> getStream;
    layer.folder.QueryInterface(IID_IInArchiveGetStream, &getStream);
    if (!getStream) {
        error = QStringLiteral("This archive format cannot stream nested archive members.");
        return false;
    }

    CMyComPtr<ISequentialInStream> input;
    const HRESULT streamResult = getStream->GetStream(itemIndex, &input);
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
    const quint64 total = getUnsignedProperty(layer.folder, itemIndex, kpidSize);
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

bool extractMemberToTemp(ArchiveLayer &layer, UInt32 itemIndex, const QString &memberPath,
                        const std::shared_ptr<CallbackState> &state,
                        std::unique_ptr<QTemporaryDir> &temporaryDirectory,
                        QString &outputPath, QString &error)
{
    temporaryDirectory = std::make_unique<QTemporaryDir>();
    if (!temporaryDirectory->isValid()) {
        error = QStringLiteral("Could not create temporary storage for a nested archive.");
        return false;
    }

    CMyComPtr<IArchiveFolder> archiveFolder;
    layer.folder.QueryInterface(IID_IArchiveFolder, &archiveFolder);
    if (!archiveFolder) {
        error = QStringLiteral("This archive cannot extract nested archive members.");
        return false;
    }

    auto *callback = new ExtractCallback(state);
    CMyComPtr<IFolderArchiveExtractCallback> callbackRef =
        static_cast<IFolderArchiveExtractCallback *>(callback);
    const std::wstring destination = temporaryDirectory->path().toStdWString();
    const HRESULT result = archiveFolder->Extract(
        &itemIndex, 1, 0, 0, NExtract::NPathMode::kFullPaths,
        NExtract::NOverwriteMode::kOverwrite, destination.c_str(), 0, callbackRef);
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
            if (!extractMemberToTemp(*parent, it->archiveIndex, wanted, state,
                                     temporaryDirectory, tempPath, error))
                return false;
            session.nestedDirectories.push_back(std::move(temporaryDirectory));
        } else {
            return false;
        }
        const int parentIndex = static_cast<int>(it->archiveIndex);

        auto nestedLayer = std::make_unique<ArchiveLayer>();
        if (!openLayer(wanted, tempPath, state, *nestedLayer, error))
            return false;
        nestedLayer->parentItemIndex = parentIndex;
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
            if (component.isSymLink()
                && (i + 1 < components.size() || entry.isDirectory)) {
                error = QStringLiteral("Extraction through an existing symbolic link is blocked: %1")
                            .arg(current);
                return false;
            }
            if (component.isSymLink() && i + 1 == components.size()) {
                error = QStringLiteral("Extraction to an existing symbolic link is blocked: %1")
                            .arg(current);
                return false;
            }
        }
    }
    return true;
}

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

int findFormatIndex(const QString &format, QString &error)
{
    if (LoadGlobalCodecs() != S_OK || !g_CodecsObj) {
        error = QStringLiteral("The upstream 7-Zip Agent could not load its archive codecs.");
        return -1;
    }
    for (UInt32 index = 0; index < g_CodecsObj->Formats.Size(); ++index) {
        const CArcInfoEx &info = g_CodecsObj->Formats[index];
        if (info.Name.IsEqualTo_NoCase(format.toStdWString().c_str())
            && info.UpdateEnabled)
            return static_cast<int>(index);
    }
    error = QStringLiteral("The linked 7-Zip build cannot create %1 archives.").arg(format);
    return -1;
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

std::shared_ptr<CallbackState> makeState(
    const std::atomic_bool &cancel,
    const SevenZipBackend::ProgressCallback &progress,
    const SevenZipBackend::PasswordCallback &password)
{
    return std::make_shared<CallbackState>(CallbackState{cancel, progress, password});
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

    CMyComPtr<IArchiveFolder> archiveFolder;
    layer->folder.QueryInterface(IID_IArchiveFolder, &archiveFolder);
    if (!archiveFolder)
        return {false, false, QStringLiteral("The 7-Zip Agent folder cannot extract items.")};

    auto *callback = new ExtractCallback(state);
    CMyComPtr<IFolderArchiveExtractCallback> callbackRef =
        static_cast<IFolderArchiveExtractCallback *>(callback);

    const std::wstring outputPath = testOnly ? std::wstring() : destination.toStdWString();
    const HRESULT result = archiveFolder->Extract(
        indices.constData(), static_cast<UInt32>(indices.size()), 0, 0,
        NExtract::NPathMode::kFullPaths, NExtract::NOverwriteMode::kSkip,
        outputPath.c_str(), testOnly ? 1 : 0, callbackRef);
    if (state->isCanceled())
        return {false, true, callback->error().isEmpty()
                                ? QStringLiteral("Operation canceled.")
                                : callback->error()};
    if (result != S_OK || !callback->error().isEmpty())
        return {false, false, callback->error().isEmpty()
                                  ? formatError(result) : callback->error()};
    return {true, false, {}};
}

bool propagateNestedUpdate(ArchiveSession &session,
                           const std::shared_ptr<CallbackState> &state,
                           QString &error)
{
    for (qsizetype layerIndex = static_cast<qsizetype>(session.layers.size()) - 1;
         layerIndex > 0; --layerIndex) {
        ArchiveLayer &parent = *session.layers.at(static_cast<size_t>(layerIndex - 1));
        ArchiveLayer &child = *session.layers.at(static_cast<size_t>(layerIndex));
        if (child.parentItemIndex < 0 || child.inputPath.isEmpty()) {
            error = QStringLiteral("Could not locate the nested archive parent item.");
            return false;
        }

        CMyComPtr<IFolderOperations> operations;
        parent.folder.QueryInterface(IID_IFolderOperations, &operations);
        if (!operations) {
            error = QStringLiteral("The parent archive does not support item updates.");
            return false;
        }
        auto *callback = new UpdateCallback(state);
        CMyComPtr<IFolderArchiveUpdateCallback> callbackRef =
            static_cast<IFolderArchiveUpdateCallback *>(callback);
        const std::wstring childPath = child.inputPath.toStdWString();
        const HRESULT result = operations->CopyFromFile(
            static_cast<UInt32>(child.parentItemIndex), childPath.c_str(), callbackRef);
        if (state->isCanceled()) {
            error = QStringLiteral("Operation canceled.");
            return false;
        }
        if (result != S_OK || !callback->error().isEmpty()) {
            error = callback->error().isEmpty() ? formatError(result) : callback->error();
            return false;
        }
    }
    return true;
}

} // namespace

bool SevenZipBackend::isAvailable()
{
    return LoadGlobalCodecs() == S_OK && g_CodecsObj && !g_CodecsObj->Formats.IsEmpty();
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

    const PasswordCallback passwordProvider = password.isEmpty()
        ? PasswordCallback{}
        : PasswordCallback([password] { return std::optional<QString>(password); });
    const auto state = makeState(cancel, progress, passwordProvider);
    auto *agentSpec = new CAgent;
    CMyComPtr<IOutFolderArchive> agent;
    agent = static_cast<IOutFolderArchive *>(agentSpec);

    const QString temporaryPath = temporaryArchivePath(archivePath);
    CMyComPtr<IOutStream> output;
    if (!makeOutputStream(temporaryPath, output))
        return {false, false, QStringLiteral("Could not create temporary archive data.")};

    std::vector<std::wstring> names;
    std::vector<const wchar_t *> namePointers;
    names.reserve(static_cast<size_t>(relativePaths.size()));
    namePointers.reserve(static_cast<size_t>(relativePaths.size()));
    for (const QString &relative : relativePaths)
        names.push_back(relative.toStdWString());
    for (const std::wstring &name : names)
        namePointers.push_back(name.c_str());

    const std::wstring base = QDir(baseDirectory).absolutePath().toStdWString();
    HRESULT result = agentSpec->SetFiles(
        base.c_str(), namePointers.data(), static_cast<UInt32>(namePointers.size()));
    if (result != S_OK) {
        QFile::remove(temporaryPath);
        return {false, false, formatError(result)};
    }

    auto *callback = new UpdateCallback(state);
    CMyComPtr<IFolderArchiveUpdateCallback> callbackRef =
        static_cast<IFolderArchiveUpdateCallback *>(callback);

    Byte stateActions[NUpdateArchive::NPairState::kNumValues];
    for (unsigned i = 0; i < NUpdateArchive::NPairState::kNumValues; ++i)
        stateActions[i] = static_cast<Byte>(NUpdateArchive::k_ActionSet_Add.StateActions[i]);
    result = agentSpec->DoOperation(
        nullptr, nullptr, g_CodecsObj, formatIndex, output, stateActions, nullptr, callbackRef);
    if (result == S_OK && callback->error().isEmpty() && !state->isCanceled()) {
        CMyComPtr<IOutStreamFinish> finish;
        output.QueryInterface(IID_IOutStreamFinish, &finish);
        if (finish)
            result = finish->OutStreamFinish();
    }
    output.Release();

    if (state->isCanceled() || result != S_OK || !callback->error().isEmpty()) {
        QFile::remove(temporaryPath);
        if (state->isCanceled())
            return {false, true, QStringLiteral("Operation canceled.")};
        return {false, false, callback->error().isEmpty()
                                  ? formatError(result) : callback->error()};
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
    if (!layer->updater)
        return {false, false, QStringLiteral("This archive format does not support updates.")};
    const HRESULT setFolderResult = layer->updater->SetFolder(layer->folder);
    if (setFolderResult != S_OK)
        return {false, false, formatError(setFolderResult)};
    QVector<ArchiveEntry> entries;
    if (!readEntries(*layer, entries, error, state))
        return {false, state->isCanceled(), error};

    QVector<UInt32> selected;
    if (!selectEntries(entries, members, selected, error, false))
        return {false, false, error};
    CUIntVector archiveIndices;
    for (UInt32 index : selected)
        archiveIndices.Add(index);
    if (archiveIndices.IsEmpty())
        return {false, false, QStringLiteral("No archive entries matched the selection.")};

    const QString temporaryPath = temporaryArchivePath(layer->inputPath);
    CMyComPtr<IOutStream> output;
    if (!makeOutputStream(temporaryPath, output))
        return {false, false, QStringLiteral("Could not create temporary archive data.")};

    auto *callback = new UpdateCallback(state);
    CMyComPtr<IFolderArchiveUpdateCallback> callbackRef =
        static_cast<IFolderArchiveUpdateCallback *>(callback);
    HRESULT result = layer->updater->DeleteItems(
        output, archiveIndices.ConstData(), archiveIndices.Size(), callbackRef);
    if (result == S_OK && callback->error().isEmpty() && !state->isCanceled()) {
        CMyComPtr<IOutStreamFinish> finish;
        output.QueryInterface(IID_IOutStreamFinish, &finish);
        if (finish)
            result = finish->OutStreamFinish();
    }
    output.Release();

    if (state->isCanceled() || result != S_OK || !callback->error().isEmpty()) {
        QFile::remove(temporaryPath);
        if (state->isCanceled())
            return {false, true, QStringLiteral("Operation canceled.")};
        return {false, false, callback->error().isEmpty()
                                  ? formatError(result) : callback->error()};
    }

    if (!replaceFile(temporaryPath, layer->inputPath, cancel, error)) {
        QFile::remove(temporaryPath);
        return {false, cancel.load(std::memory_order_relaxed), error};
    }
    QFile::remove(temporaryPath);
    if (!propagateNestedUpdate(session, state, error))
        return {false, state->isCanceled(), error};
    return {true, false, {}};
}
