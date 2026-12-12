#pragma once

#include "SevenZipBackend.h"

#include "7zip/ICoder.h"
#include "7zip/IPassword.h"
#include "7zip/Archive/IArchive.h"
#include "7zip/UI/Common/LoadCodecs.h"
#include "Common/MyCom.h"
#include "Windows/PropVariant.h"

#include <QFile>
#include <QTemporaryDir>
#include <QTemporaryFile>

#include <memory>
#include <mutex>
#include <vector>

namespace SevenZipBackendInternal {

using NWindows::NCOM::CPropVariant;

extern CCodecs *g_CodecsObj;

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
                  SevenZipBackend::PasswordCallback passwordCallback);

    bool isCanceled() const;
    void report(UInt64 completed, UInt64 total) const;
    HRESULT getPassword(BSTR *value);
    HRESULT getPassword2(Int32 *isDefined, BSTR *value);
};

class QtInputStream final : public IInStream,
                            public IStreamGetSize,
                            public CMyUnknownImp
{
    Z7_COM_UNKNOWN_IMP_3(IInStream, ISequentialInStream, IStreamGetSize)

public:
    explicit QtInputStream(const QString &path, const std::atomic_bool *cancel = nullptr);
    HRESULT Read(void *data, UInt32 size, UInt32 *processedSize) throw() override;
    HRESULT Seek(Int64 offset, UInt32 origin, UInt64 *newPosition) throw() override;
    HRESULT GetSize(UInt64 *size) throw() override;
    bool isOpen() const;

private:
    QFile m_file;
    const std::atomic_bool *m_cancel = nullptr;
    bool m_opened = false;
};

class QtOutputStream final : public IOutStream,
                             public IOutStreamFinish,
                             public CMyUnknownImp
{
    Z7_COM_UNKNOWN_IMP_3(IOutStream, ISequentialOutStream, IOutStreamFinish)

public:
    explicit QtOutputStream(const QString &path, const std::atomic_bool *cancel = nullptr);
    HRESULT Write(const void *data, UInt32 size, UInt32 *processedSize) throw() override;
    HRESULT Seek(Int64 offset, UInt32 origin, UInt64 *newPosition) throw() override;
    HRESULT SetSize(UInt64 size) throw() override;
    HRESULT OutStreamFinish() throw() override;
    bool isOpen() const;

private:
    QFile m_file;
    const std::atomic_bool *m_cancel = nullptr;
    bool m_opened = false;
};

struct ArchiveLayer
{
    CMyComPtr<IInArchive> archive;
    CMyComPtr<IInStream> input;
    CMyComPtr<IArchiveOpenCallback> openCallback;
    CMyComPtr<IInArchiveGetStream> getStream;
    QString inputPath;
    QString archiveName;
    int formatIndex = -1;
    int parentItemIndex = -1;

    ~ArchiveLayer();
};

struct ArchiveSession
{
    std::vector<std::unique_ptr<ArchiveLayer>> layers;
    std::vector<std::unique_ptr<QTemporaryFile>> nestedFiles;
    std::vector<std::shared_ptr<QTemporaryDir>> nestedDirectories;

    ArchiveLayer *current() const;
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

QString formatError(HRESULT result);
HRESULT loadCodecs();
QString cleanMemberPath(QString path);
bool isPathWithin(const QString &parent, const QString &path);
void clearNestedArchiveCache();
bool makeInputStream(const QString &path, CMyComPtr<IInStream> &input,
                     const std::atomic_bool *cancel = nullptr);
bool makeOutputStream(const QString &path, CMyComPtr<IOutStream> &output);
bool openLayerFromStream(const QString &path, IInStream *input, const QString &streamPath,
                         const std::shared_ptr<CallbackState> &state,
                         ArchiveLayer &layer, QString &error);
bool openLayer(const QString &path, const QString &streamPath,
               const std::shared_ptr<CallbackState> &state,
               ArchiveLayer &layer, QString &error);
bool readEntries(ArchiveLayer &layer, QVector<ArchiveEntry> &entries,
                 QString &error, const std::shared_ptr<CallbackState> &state);
bool openSession(const ArchiveLocation &location, ArchiveSession &session,
                 QString &error, const std::shared_ptr<CallbackState> &state);
bool extractToTemp(ArchiveLayer &layer, UInt32 itemIndex, const QString &memberPath,
                   const std::shared_ptr<CallbackState> &state,
                   std::shared_ptr<QTemporaryDir> &temporaryDirectory,
                   QString &outputPath, QString &error);
bool selectEntries(const QVector<ArchiveEntry> &entries, const QStringList &members,
                   QVector<UInt32> &indices, QString &error, bool forExtraction);
std::shared_ptr<CallbackState> makeState(
    const std::atomic_bool &cancel,
    const SevenZipBackend::ProgressCallback &progress,
    const SevenZipBackend::PasswordCallback &password);
ArchiveOperationResult runExtract(
    const ArchiveLocation &location, const QString &destination,
    const QStringList &members, bool testOnly, const std::atomic_bool &cancel,
    const SevenZipBackend::ProgressCallback &progress,
    const SevenZipBackend::PasswordCallback &password,
    const QString &fileTarget = {});
QString temporaryArchivePath(const QString &archivePath);
bool replaceFile(const QString &temporaryPath, const QString &destination,
                 const std::atomic_bool &cancel, QString &error);
bool rewriteArchive(ArchiveLayer *layer, int formatIndex,
                    const std::vector<UpdateItem> &items, const QString &temporaryPath,
                    const std::shared_ptr<CallbackState> &state, QString &error);
bool makeRelativeInputList(const QStringList &sourcePaths, const QString &baseDirectory,
                           const QString &archivePath, QStringList &relativePaths,
                           QString &error);
bool collectUpdateItems(const QStringList &relativePaths, const QString &baseDirectory,
                        std::vector<UpdateItem> &items, QString &error);
int findFormatIndex(const QString &format, QString &error);
bool propagateNestedUpdate(ArchiveSession &session, QString &currentPath,
                           const std::shared_ptr<CallbackState> &state, QString &error);

} // namespace SevenZipBackendInternal
