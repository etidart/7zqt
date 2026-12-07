#include "SevenZipBackend.h"

#include "Common/MyInitGuid.h"
#include "SevenZipBackendInternal.h"

#include <QCoreApplication>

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

using namespace SevenZipBackendInternal;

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
