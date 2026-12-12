#pragma once

#include <QByteArray>
#include <QString>
#include <QStringList>
#include <QVector>

#include <atomic>
#include <functional>
#include <optional>
#include <utility>

struct ArchiveEntry
{
    QString path;
    QString modified;
    QString attributes;
    QString crc;
    quint64 size = 0;
    quint32 archiveIndex = 0;
    bool isDirectory = false;
    bool safePath = true;
};

struct ArchiveOperationResult
{
    ArchiveOperationResult() = default;
    ArchiveOperationResult(bool isSuccessful, bool wasCanceled, QString message)
        : success(isSuccessful), canceled(wasCanceled), error(std::move(message))
    {
    }

    bool success = false;
    bool canceled = false;
    QString error;
    QVector<ArchiveEntry> entries;
};

struct ArchiveLocation
{
    QString path;
    QStringList nestedMembers;
};

class SevenZipBackend
{
public:
    using ProgressCallback = std::function<void(quint64, quint64)>;
    using PasswordCallback = std::function<std::optional<QString>()>;

    static bool isAvailable();
    static bool isSafeMemberPath(const QString &path);
    static void clearTemporaryArchiveCache();
    static bool listArchive(const QString &path, QVector<ArchiveEntry> &entries,
                            QString &error, const std::atomic_bool &cancel,
                            const ProgressCallback &progress);
    static bool listArchive(const ArchiveLocation &location, QVector<ArchiveEntry> &entries,
                            QString &error, const std::atomic_bool &cancel,
                            const ProgressCallback &progress,
                            const PasswordCallback &password = {});
    static ArchiveOperationResult extractArchive(
        const QString &path, const QString &destination, const QStringList &members,
        const std::atomic_bool &cancel, const ProgressCallback &progress,
        const PasswordCallback &password = {});
    static ArchiveOperationResult extractArchive(
        const ArchiveLocation &location, const QString &destination, const QStringList &members,
        const std::atomic_bool &cancel, const ProgressCallback &progress,
        const PasswordCallback &password = {});
    static ArchiveOperationResult extractArchiveMemberToFile(
        const ArchiveLocation &location, const QString &member, const QString &destinationFile,
        const std::atomic_bool &cancel, const ProgressCallback &progress,
        const PasswordCallback &password = {});
    static ArchiveOperationResult testArchive(
        const QString &path, const QStringList &members,
        const std::atomic_bool &cancel, const ProgressCallback &progress,
        const PasswordCallback &password = {});
    static ArchiveOperationResult testArchive(
        const ArchiveLocation &location, const QStringList &members,
        const std::atomic_bool &cancel, const ProgressCallback &progress,
        const PasswordCallback &password = {});
    static ArchiveOperationResult createArchive(
        const QString &archivePath, const QStringList &sourcePaths,
        const QString &baseDirectory, const QString &format,
        const std::atomic_bool &cancel, const ProgressCallback &progress,
        const QString &password = {});
    static ArchiveOperationResult removeEntries(
        const QString &archivePath, const QStringList &members,
        const std::atomic_bool &cancel, const ProgressCallback &progress,
        const PasswordCallback &password = {});
    static ArchiveOperationResult removeEntries(
        const ArchiveLocation &location, const QStringList &members,
        const std::atomic_bool &cancel, const ProgressCallback &progress,
        const PasswordCallback &password = {});
};
