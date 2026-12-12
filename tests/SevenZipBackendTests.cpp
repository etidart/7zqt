#include "SevenZipBackend.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>

#include <atomic>
#include <iostream>

namespace {

bool writeFile(const QString &path, const QByteArray &contents)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
}

bool check(bool condition, const QString &message)
{
    if (!condition)
        std::cerr << message.toLocal8Bit().constData() << '\n';
    return condition;
}

} // namespace

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    QTemporaryDir temporaryDirectory;
    if (!check(temporaryDirectory.isValid(), QStringLiteral("Could not create test directory.")))
        return 1;

    const QString root = temporaryDirectory.path();
    const QString input = QDir(root).filePath(QStringLiteral("input.txt"));
    const QString folder = QDir(root).filePath(QStringLiteral("parent/folder"));
    const QString nested = QDir(folder).filePath(QStringLiteral("nested.txt"));
    if (!QDir().mkpath(folder) || !writeFile(input, "core integration test")
        || !writeFile(nested, "nested archive member")) {
        std::cerr << "Could not create test inputs.\n";
        return 1;
    }

    if (!check(SevenZipBackend::isSafeMemberPath(QStringLiteral("folder/nested.txt"))
                   && !SevenZipBackend::isSafeMemberPath(QStringLiteral("../outside"))
                   && !SevenZipBackend::isSafeMemberPath(QStringLiteral("/absolute/path"))
                   && !SevenZipBackend::isSafeMemberPath(QStringLiteral("C:/absolute/path")),
               QStringLiteral("Archive member path validation failed.")))
        return 1;

    const QString archive = QDir(root).filePath(QStringLiteral("test.7z"));
    std::atomic_bool canceled{false};
    const auto created = SevenZipBackend::createArchive(
        archive, {input, folder}, root, QStringLiteral("7z"), canceled, {});
    if (!check(created.success, QStringLiteral("Archive creation failed: %1").arg(created.error)))
        return 1;

    QVector<ArchiveEntry> entries;
    QString error;
    if (!check(SevenZipBackend::listArchive(archive, entries, error, canceled, {}),
               QStringLiteral("Archive listing failed: %1").arg(error)))
        return 1;
    QStringList listedPaths;
    for (const ArchiveEntry &entry : entries)
        listedPaths.append(entry.path);
    const QString listedPathText = listedPaths.join(QStringLiteral(", "));
    if (!check(entries.size() == 3,
               QStringLiteral("Archive listing returned an unexpected item count: %1")
                   .arg(listedPathText)))
        return 1;

    const auto tested = SevenZipBackend::testArchive(archive, {}, canceled, {});
    if (!check(tested.success, QStringLiteral("Archive test failed: %1").arg(tested.error)))
        return 1;

    const QString extracted = QDir(root).filePath(QStringLiteral("extracted"));
    if (!QDir().mkpath(extracted)) {
        std::cerr << "Could not create extraction directory.\n";
        return 1;
    }
    const auto unpacked = SevenZipBackend::extractArchive(
        archive, extracted, {QStringLiteral("parent/folder")}, canceled, {});
    if (!check(unpacked.success,
               QStringLiteral("Archive extraction failed: %1").arg(unpacked.error)))
        return 1;
    QFile extractedNested(QDir(extracted).filePath(QStringLiteral("folder/nested.txt")));
    const QByteArray extractedContents = extractedNested.open(QIODevice::ReadOnly)
        ? extractedNested.readAll() : QByteArray();
    const QString extractedNames = QDir(extracted)
        .entryList(QDir::AllEntries | QDir::NoDotAndDotDot).join(QStringLiteral(", "));
    if (!check(extractedContents == QByteArray("nested archive member"),
               QStringLiteral("Extracted content did not match the source: %1; files: %2")
                   .arg(QString::fromUtf8(extractedContents), extractedNames)))
        return 1;

    const QString multiExtracted = QDir(root).filePath(QStringLiteral("multi-extracted"));
    if (!QDir().mkpath(multiExtracted)) {
        std::cerr << "Could not create multiple-file extraction directory.\n";
        return 1;
    }
    const auto multipleUnpacked = SevenZipBackend::extractArchive(
        archive, multiExtracted,
        {QStringLiteral("parent/folder/nested.txt"), QStringLiteral("input.txt")},
        canceled, {});
    QFile flattenedNested(QDir(multiExtracted).filePath(QStringLiteral("nested.txt")));
    QFile flattenedInput(QDir(multiExtracted).filePath(QStringLiteral("input.txt")));
    if (!check(multipleUnpacked.success
                   && flattenedNested.open(QIODevice::ReadOnly)
                   && flattenedNested.readAll() == QByteArray("nested archive member")
                   && flattenedInput.open(QIODevice::ReadOnly)
                   && flattenedInput.readAll() == QByteArray("core integration test"),
               QStringLiteral("Selected files were not extracted directly to the destination: %1")
                   .arg(multipleUnpacked.error)))
        return 1;

    const QString extractedFile = QDir(root).filePath(QStringLiteral("renamed-output.txt"));
    if (!writeFile(extractedFile, "existing output")) {
        std::cerr << "Could not create existing output file.\n";
        return 1;
    }
    const auto extractedToFile = SevenZipBackend::extractArchiveMemberToFile(
        ArchiveLocation{archive, {}}, QStringLiteral("parent/folder/nested.txt"), extractedFile,
        canceled, {});
    QFile extractedToFileContents(extractedFile);
    if (!check(extractedToFile.success
                   && extractedToFileContents.open(QIODevice::ReadOnly)
                   && extractedToFileContents.readAll() == QByteArray("nested archive member"),
               QStringLiteral("Extracting an archive member to a chosen file path failed: %1")
                   .arg(extractedToFile.error)))
        return 1;

    const QString innerArchive = QDir(root).filePath(QStringLiteral("inner.7z"));
    const auto innerCreated = SevenZipBackend::createArchive(
        innerArchive, {input}, root, QStringLiteral("7z"), canceled, {});
    if (!check(innerCreated.success,
               QStringLiteral("Nested archive creation failed: %1").arg(innerCreated.error)))
        return 1;
    const QString outerArchive = QDir(root).filePath(QStringLiteral("outer.7z"));
    const auto outerCreated = SevenZipBackend::createArchive(
        outerArchive, {innerArchive}, root, QStringLiteral("7z"), canceled, {});
    if (!check(outerCreated.success,
               QStringLiteral("Outer archive creation failed: %1").arg(outerCreated.error)))
        return 1;
    QVector<ArchiveEntry> nestedEntries;
    error.clear();
    if (!check(SevenZipBackend::listArchive(
                   ArchiveLocation{outerArchive, {QStringLiteral("inner.7z")}},
                   nestedEntries, error, canceled, {}),
               QStringLiteral("Nested archive listing failed: %1").arg(error)))
        return 1;
    if (!check(nestedEntries.size() == 1
                   && nestedEntries.constFirst().path == QStringLiteral("input.txt"),
               QStringLiteral("Nested archive listing returned unexpected entries.")))
        return 1;
    const QString nestedExtracted = QDir(root).filePath(QStringLiteral("nested-extracted"));
    if (!QDir().mkpath(nestedExtracted)) {
        std::cerr << "Could not create nested extraction directory.\n";
        return 1;
    }
    const auto nestedUnpacked = SevenZipBackend::extractArchive(
        ArchiveLocation{outerArchive, {QStringLiteral("inner.7z")}},
        nestedExtracted, {}, canceled, {});
    if (!check(nestedUnpacked.success,
               QStringLiteral("Nested archive extraction failed: %1").arg(nestedUnpacked.error)))
        return 1;
    QFile nestedExtractedFile(QDir(nestedExtracted).filePath(QStringLiteral("input.txt")));
    if (!check(nestedExtractedFile.open(QIODevice::ReadOnly)
                   && nestedExtractedFile.readAll() == QByteArray("core integration test"),
               QStringLiteral("Nested archive extraction returned incorrect content.")))
        return 1;
    const auto nestedRemoved = SevenZipBackend::removeEntries(
        ArchiveLocation{outerArchive, {QStringLiteral("inner.7z")}},
        {QStringLiteral("input.txt")}, canceled, {});
    if (!check(nestedRemoved.success,
               QStringLiteral("Nested archive update failed: %1").arg(nestedRemoved.error)))
        return 1;
    nestedEntries.clear();
    error.clear();
    if (!check(SevenZipBackend::listArchive(
                   ArchiveLocation{outerArchive, {QStringLiteral("inner.7z")}},
                   nestedEntries, error, canceled, {}),
               QStringLiteral("Updated nested archive listing failed: %1").arg(error)))
        return 1;
    if (!check(nestedEntries.isEmpty(),
               QStringLiteral("Nested archive update did not remove the selected item.")))
        return 1;

    const QString innerTar = QDir(root).filePath(QStringLiteral("inner.tar"));
    const auto innerTarCreated = SevenZipBackend::createArchive(
        innerTar, {input}, root, QStringLiteral("tar"), canceled, {});
    if (!check(innerTarCreated.success,
               QStringLiteral("Nested TAR creation failed: %1").arg(innerTarCreated.error)))
        return 1;
    const QString outerTar = QDir(root).filePath(QStringLiteral("outer.tar"));
    const auto outerTarCreated = SevenZipBackend::createArchive(
        outerTar, {innerTar}, root, QStringLiteral("tar"), canceled, {});
    if (!check(outerTarCreated.success,
               QStringLiteral("Outer TAR creation failed: %1").arg(outerTarCreated.error)))
        return 1;
    QVector<ArchiveEntry> nestedTarEntries;
    error.clear();
    if (!check(SevenZipBackend::listArchive(
                   ArchiveLocation{outerTar, {QStringLiteral("inner.tar")}},
                   nestedTarEntries, error, canceled, {}),
               QStringLiteral("Nested TAR listing failed: %1").arg(error)))
        return 1;
    if (!check(nestedTarEntries.size() == 1
                   && nestedTarEntries.constFirst().path == QStringLiteral("input.txt"),
               QStringLiteral("Nested TAR listing returned unexpected entries.")))
        return 1;

    const QString xzTar = QDir(root).filePath(QStringLiteral("inner.tar.xz"));
    const auto xzTarCreated = SevenZipBackend::createArchive(
        xzTar, {innerTar}, root, QStringLiteral("xz"), canceled, {});
    if (!check(xzTarCreated.success,
               QStringLiteral("Compressed TAR creation failed: %1").arg(xzTarCreated.error)))
        return 1;
    SevenZipBackend::clearTemporaryArchiveCache();
    const QStringList cachedDirectoryFilter{QStringLiteral("7zqt-archive-*")};
    const int cachedDirectoriesBefore = QDir(QStringLiteral("/var/tmp"))
        .entryList(cachedDirectoryFilter, QDir::Dirs | QDir::NoDotAndDotDot).size();
    const ArchiveLocation xzTarLocation{xzTar, {QStringLiteral("inner.tar")}};
    QVector<ArchiveEntry> xzTarEntries;
    error.clear();
    if (!check(SevenZipBackend::listArchive(
                   xzTarLocation, xzTarEntries, error, canceled, {}),
               QStringLiteral("Compressed TAR listing failed: %1").arg(error)))
        return 1;
    if (!check(QDir(QStringLiteral("/var/tmp"))
                       .entryList(cachedDirectoryFilter, QDir::Dirs | QDir::NoDotAndDotDot)
                       .size() == cachedDirectoriesBefore + 1,
               QStringLiteral("The nested XZ archive was not cached under /var/tmp.")))
        return 1;
    const QStringList cachedDirectoriesAfterListing = QDir(QStringLiteral("/var/tmp"))
        .entryList(cachedDirectoryFilter, QDir::Dirs | QDir::NoDotAndDotDot);
    const QString xzExtracted = QDir(root).filePath(QStringLiteral("xz-extracted"));
    if (!QDir().mkpath(xzExtracted)) {
        std::cerr << "Could not create compressed TAR extraction directory.\n";
        return 1;
    }
    const auto xzUnpacked = SevenZipBackend::extractArchive(
        xzTarLocation, xzExtracted, {QStringLiteral("input.txt")}, canceled, {});
    QFile xzExtractedFile(QDir(xzExtracted).filePath(QStringLiteral("input.txt")));
    if (!check(xzUnpacked.success && xzExtractedFile.open(QIODevice::ReadOnly)
                   && xzExtractedFile.readAll() == QByteArray("core integration test"),
               QStringLiteral("Compressed TAR extraction failed: %1").arg(xzUnpacked.error)))
        return 1;
    if (!check(QDir(QStringLiteral("/var/tmp"))
                       .entryList(cachedDirectoryFilter, QDir::Dirs | QDir::NoDotAndDotDot)
                       == cachedDirectoriesAfterListing,
               QStringLiteral("The nested XZ archive cache was not reused.")))
        return 1;

    std::atomic_bool cancelXzExtraction{false};
    const auto canceledXzUnpack = SevenZipBackend::extractArchive(
        xzTarLocation, xzExtracted, {QStringLiteral("input.txt")}, cancelXzExtraction,
        [&cancelXzExtraction](quint64 completed, quint64 total) {
            if (completed > 0 && total > 1)
                cancelXzExtraction.store(true, std::memory_order_relaxed);
        });
    if (!check(canceledXzUnpack.canceled && !canceledXzUnpack.success,
               QStringLiteral("Compressed TAR extraction did not respond to cancellation.")))
        return 1;
    SevenZipBackend::clearTemporaryArchiveCache();
    if (!check(QDir(QStringLiteral("/var/tmp"))
                       .entryList(cachedDirectoryFilter, QDir::Dirs | QDir::NoDotAndDotDot)
                       .size() == cachedDirectoriesBefore,
               QStringLiteral("The nested XZ archive cache was not cleaned up.")))
        return 1;

    const QString encryptedArchive = QDir(root).filePath(QStringLiteral("encrypted.7z"));
    const QString expectedPassword = QStringLiteral("integration-password");
    const auto encryptedCreated = SevenZipBackend::createArchive(
        encryptedArchive, {input}, root, QStringLiteral("7z"), canceled, {}, expectedPassword);
    if (!check(encryptedCreated.success,
               QStringLiteral("Encrypted archive creation failed: %1").arg(encryptedCreated.error)))
        return 1;
    const SevenZipBackend::PasswordCallback correctPassword =
        [expectedPassword] { return std::optional<QString>(expectedPassword); };
    QVector<ArchiveEntry> encryptedEntries;
    error.clear();
    if (!check(SevenZipBackend::listArchive(
                   ArchiveLocation{encryptedArchive, {}}, encryptedEntries, error,
                   canceled, {}, correctPassword),
               QStringLiteral("Encrypted archive listing failed: %1").arg(error)))
        return 1;
    int wrongPasswordPrompts = 0;
    const SevenZipBackend::PasswordCallback retryPassword =
        [&wrongPasswordPrompts, expectedPassword] {
            ++wrongPasswordPrompts;
            return std::optional<QString>(
                wrongPasswordPrompts == 1 ? QStringLiteral("incorrect-password")
                                          : expectedPassword);
        };
    const auto rejectedPassword = SevenZipBackend::testArchive(
        encryptedArchive, {}, canceled, {}, retryPassword);
    if (!check(!rejectedPassword.success && !rejectedPassword.canceled
                   && wrongPasswordPrompts == 1,
               QStringLiteral("A rejected password was not reported for retry.")))
        return 1;
    const auto encryptedTest = SevenZipBackend::testArchive(
        encryptedArchive, {}, canceled, {}, retryPassword);
    if (!check(encryptedTest.success && wrongPasswordPrompts == 2,
               QStringLiteral("Encrypted archive test failed: %1").arg(encryptedTest.error)))
        return 1;
    const QString encryptedExtracted = QDir(root).filePath(QStringLiteral("encrypted-extracted"));
    if (!QDir().mkpath(encryptedExtracted)) {
        std::cerr << "Could not create encrypted extraction directory.\n";
        return 1;
    }
    const auto encryptedUnpacked = SevenZipBackend::extractArchive(
        encryptedArchive, encryptedExtracted, {}, canceled, {}, correctPassword);
    if (!check(encryptedUnpacked.success,
               QStringLiteral("Encrypted archive extraction failed: %1")
                   .arg(encryptedUnpacked.error)))
        return 1;
    QFile encryptedExtractedFile(QDir(encryptedExtracted).filePath(QStringLiteral("input.txt")));
    if (!check(encryptedExtractedFile.open(QIODevice::ReadOnly)
                   && encryptedExtractedFile.readAll() == QByteArray("core integration test"),
               QStringLiteral("Encrypted archive extraction returned incorrect content.")))
        return 1;

    const auto removed = SevenZipBackend::removeEntries(
        archive, {QStringLiteral("parent/folder")}, canceled, {});
    if (!check(removed.success, QStringLiteral("Archive update failed: %1").arg(removed.error)))
        return 1;
    entries.clear();
    error.clear();
    if (!check(SevenZipBackend::listArchive(archive, entries, error, canceled, {}),
               QStringLiteral("Updated archive listing failed: %1").arg(error)))
        return 1;
    if (!check(entries.size() == 1 && entries.constFirst().path == QStringLiteral("input.txt"),
               QStringLiteral("Archive entry removal did not preserve the expected item.")))
        return 1;

    const QString tarInputs = QDir(root).filePath(QStringLiteral("tar-inputs"));
    if (!QDir().mkpath(tarInputs)) {
        std::cerr << "Could not create TAR test inputs.\n";
        return 1;
    }
    for (int i = 0; i < 300; ++i) {
        const QString path = QDir(tarInputs).filePath(
            QStringLiteral("file-%1.txt").arg(i, 3, 10, QLatin1Char('0')));
        if (!writeFile(path, "tar entry")) {
            std::cerr << "Could not create TAR test input.\n";
            return 1;
        }
    }

    const QString tarArchive = QDir(root).filePath(QStringLiteral("test.tar"));
    const auto tarCreated = SevenZipBackend::createArchive(
        tarArchive, {tarInputs}, root, QStringLiteral("tar"), canceled, {});
    if (!check(tarCreated.success,
               QStringLiteral("TAR creation failed: %1").arg(tarCreated.error)))
        return 1;

    std::atomic_bool cancelTarListing{false};
    bool sawPartialProgress = false;
    quint64 observedTotal = 0;
    QVector<ArchiveEntry> tarEntries;
    QString tarError;
    const bool tarListed = SevenZipBackend::listArchive(
        tarArchive, tarEntries, tarError, cancelTarListing,
        [&cancelTarListing, &sawPartialProgress, &observedTotal](quint64 completed,
                                                                quint64 total) {
            if (total)
                observedTotal = total;
            if (completed && total && completed < total) {
                sawPartialProgress = true;
                cancelTarListing.store(true, std::memory_order_relaxed);
            }
        });
    if (!check(!tarListed && cancelTarListing.load(std::memory_order_relaxed)
                   && sawPartialProgress && observedTotal > 0
                   && tarError.contains(QStringLiteral("canceled"), Qt::CaseInsensitive),
               QStringLiteral("TAR cancellation failed: listed=%1 canceled=%2 partial=%3 "
                              "total=%4 entries=%5 error=%6")
                   .arg(tarListed).arg(cancelTarListing.load()).arg(sawPartialProgress)
                   .arg(observedTotal).arg(tarEntries.size()).arg(tarError)))
        return 1;

    return 0;
}
