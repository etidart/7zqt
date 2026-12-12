#include "SevenZipBackendInternal.h"

#include <QDir>

#include <limits>

namespace SevenZipBackendInternal {

CCodecs *g_CodecsObj = nullptr;
namespace {
std::mutex g_CodecsMutex;
}

QtInputStream::QtInputStream(const QString &path, const std::atomic_bool *cancel)
    : m_cancel(cancel)
{
    m_file.setFileName(path);
    m_opened = m_file.open(QIODevice::ReadOnly);
}

HRESULT QtInputStream::Read(void *data, UInt32 size, UInt32 *processedSize) throw()
{
    if (!processedSize)
        return E_INVALIDARG;
    *processedSize = 0;
    if (!m_opened)
        return E_FAIL;
    if (m_cancel && m_cancel->load(std::memory_order_relaxed))
        return E_ABORT;
    const qint64 count = m_file.read(static_cast<char *>(data), size);
    if (count < 0)
        return E_FAIL;
    *processedSize = static_cast<UInt32>(count);
    return S_OK;
}

HRESULT QtInputStream::Seek(Int64 offset, UInt32 origin, UInt64 *newPosition) throw()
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

HRESULT QtInputStream::GetSize(UInt64 *size) throw()
{
    if (!size || !m_opened)
        return E_INVALIDARG;
    *size = static_cast<UInt64>(m_file.size());
    return S_OK;
}

bool QtInputStream::isOpen() const
{
    return m_opened;
}

QtOutputStream::QtOutputStream(const QString &path, const std::atomic_bool *cancel)
    : m_cancel(cancel)
{
    m_file.setFileName(path);
    m_opened = m_file.open(QIODevice::WriteOnly | QIODevice::Truncate);
}

HRESULT QtOutputStream::Write(const void *data, UInt32 size, UInt32 *processedSize) throw()
{
    if (!processedSize)
        return E_INVALIDARG;
    *processedSize = 0;
    if (!m_opened)
        return E_FAIL;
    if (m_cancel && m_cancel->load(std::memory_order_relaxed))
        return E_ABORT;
    const char *bytes = static_cast<const char *>(data);
    UInt32 written = 0;
    while (written < size) {
        if (m_cancel && m_cancel->load(std::memory_order_relaxed)) {
            *processedSize = written;
            return E_ABORT;
        }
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

HRESULT QtOutputStream::Seek(Int64 offset, UInt32 origin, UInt64 *newPosition) throw()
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

HRESULT QtOutputStream::SetSize(UInt64 size) throw()
{
    if (!m_opened || size > static_cast<UInt64>(std::numeric_limits<qint64>::max()))
        return E_INVALIDARG;
    return m_file.resize(static_cast<qint64>(size)) ? S_OK : E_FAIL;
}

HRESULT QtOutputStream::OutStreamFinish() throw()
{
    return m_opened && m_file.flush() ? S_OK : E_FAIL;
}

bool QtOutputStream::isOpen() const
{
    return m_opened;
}

CallbackState::CallbackState(const std::atomic_bool &cancelFlag,
                             SevenZipBackend::ProgressCallback progressCallback,
                             SevenZipBackend::PasswordCallback passwordCallback)
    : cancel(cancelFlag), progress(std::move(progressCallback)),
      passwordPrompt(std::move(passwordCallback))
{
}

bool CallbackState::isCanceled() const
{
    return cancel.load(std::memory_order_relaxed);
}

void CallbackState::report(UInt64 completed, UInt64 total) const
{
    if (progress)
        progress(completed, total);
}

HRESULT CallbackState::getPassword(BSTR *value)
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

HRESULT CallbackState::getPassword2(Int32 *isDefined, BSTR *value)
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

QString formatError(HRESULT result)
{
    return QStringLiteral("7-Zip returned error 0x%1.")
        .arg(static_cast<quint32>(result), 8, 16, QLatin1Char('0'));
}

HRESULT loadCodecs()
{
    std::lock_guard<std::mutex> lock(g_CodecsMutex);
    if (g_CodecsObj && !g_CodecsObj->Formats.IsEmpty())
        return S_OK;

    if (!g_CodecsObj)
        g_CodecsObj = new CCodecs;

    HRESULT result = g_CodecsObj->Load();
    if (result == S_OK && !g_CodecsObj->Formats.IsEmpty())
        return S_OK;
    if (result == S_OK)
        result = E_NOTIMPL;
    return result;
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

bool makeInputStream(const QString &path, CMyComPtr<IInStream> &input,
                     const std::atomic_bool *cancel)
{
    auto *stream = new QtInputStream(path, cancel);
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

std::shared_ptr<CallbackState> makeState(
    const std::atomic_bool &cancel,
    const SevenZipBackend::ProgressCallback &progress,
    const SevenZipBackend::PasswordCallback &password)
{
    return std::make_shared<CallbackState>(cancel, progress, password);
}

} // namespace SevenZipBackendInternal
