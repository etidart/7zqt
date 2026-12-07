#include "FileManagerWindowUtils.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMessageBox>
#include <QSet>

namespace FileManagerWindowUtils {

QString formatSize(quint64 size)
{
    static const QStringList units = {
        QStringLiteral("B"), QStringLiteral("KiB"), QStringLiteral("MiB"),
        QStringLiteral("GiB"), QStringLiteral("TiB")
    };
    double value = static_cast<double>(size);
    qsizetype unit = 0;
    while (value >= 1024.0 && unit < units.size() - 1) {
        value /= 1024.0;
        ++unit;
    }
    return unit == 0 ? QStringLiteral("%1 B").arg(size)
                     : QStringLiteral("%1 %2").arg(value, 0, 'f', 1).arg(units.at(unit));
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

bool isSameOrChildPath(const QString &parent, const QString &path)
{
    const QString relative = QDir(parent).relativeFilePath(path);
    return relative == QStringLiteral(".")
        || (relative != QStringLiteral("..") && !relative.startsWith(QStringLiteral("../")));
}

bool confirmNoDefault(QWidget *parent, const QString &title, const QString &text)
{
    QMessageBox box(QMessageBox::Warning, title, text,
                    QMessageBox::Yes | QMessageBox::No, parent);
    box.setDefaultButton(QMessageBox::No);
    return box.exec() == QMessageBox::Yes;
}

bool isArchiveFile(const QString &path)
{
    const QString fileName = QFileInfo(path).fileName().toLower();
    if (fileName.endsWith(QStringLiteral(".7z.001"))
        || fileName.endsWith(QStringLiteral(".zip.001"))
        || fileName.endsWith(QStringLiteral(".tar.001")))
        return true;
    static const QSet<QString> extensions = {
        QStringLiteral("7z"), QStringLiteral("zip"), QStringLiteral("rar"),
        QStringLiteral("tar"), QStringLiteral("gz"), QStringLiteral("bz2"),
        QStringLiteral("xz"), QStringLiteral("zst"), QStringLiteral("cab"),
        QStringLiteral("iso"), QStringLiteral("wim"), QStringLiteral("arj"),
        QStringLiteral("lzh"), QStringLiteral("lzma"), QStringLiteral("cpio"),
        QStringLiteral("deb"), QStringLiteral("rpm"), QStringLiteral("vhd"),
        QStringLiteral("vhdx"), QStringLiteral("dmg"), QStringLiteral("tgz"),
        QStringLiteral("tbz2"), QStringLiteral("txz"), QStringLiteral("gzip"),
        QStringLiteral("bzip2"), QStringLiteral("tbz"), QStringLiteral("tpz"),
        QStringLiteral("tzst"), QStringLiteral("z")
    };
    return extensions.contains(QFileInfo(fileName).suffix().toLower());
}

bool copyIntoEmptyPath(const QString &source, const QString &destination, QString &error)
{
    const QFileInfo sourceInfo(source);
    if (!sourceInfo.exists() && !sourceInfo.isSymLink()) {
        error = QStringLiteral("Source does not exist: %1").arg(source);
        return false;
    }

    if (sourceInfo.isSymLink()) {
        if (QFile::link(sourceInfo.symLinkTarget(), destination))
            return true;
        error = QStringLiteral("Could not copy symbolic link: %1").arg(source);
        return false;
    }

    if (!sourceInfo.isDir()) {
        if (!QFile::copy(source, destination)) {
            error = QStringLiteral("Could not copy %1 to %2").arg(source, destination);
            return false;
        }
        QFile::setPermissions(destination, sourceInfo.permissions());
        return true;
    }

    if (!QDir().mkdir(destination)) {
        error = QStringLiteral("Could not create directory: %1").arg(destination);
        return false;
    }
    const QFileInfoList children = QDir(source).entryInfoList(
        QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System);
    for (const QFileInfo &child : children) {
        if (!copyIntoEmptyPath(child.filePath(),
                               QDir(destination).filePath(child.fileName()), error))
            return false;
    }
    QFile::setPermissions(destination, sourceInfo.permissions());
    return true;
}

bool renameFilesystemPath(const QString &source, const QString &destination)
{
    const QFileInfo info(source);
    if (info.isDir() && !info.isSymLink())
        return QDir().rename(source, destination);
    return QFile::rename(source, destination);
}

QString archiveTypeForPath(const QString &path)
{
    const QString fileName = QFileInfo(path).fileName().toLower();
    const QString suffix = QFileInfo(fileName).suffix();
    if (suffix == QStringLiteral("7z"))
        return QStringLiteral("7z");
    if (suffix == QStringLiteral("zip"))
        return QStringLiteral("zip");
    if (suffix == QStringLiteral("tar"))
        return QStringLiteral("tar");
    if (suffix == QStringLiteral("gz") && !fileName.endsWith(QStringLiteral(".tar.gz")))
        return QStringLiteral("gzip");
    if (suffix == QStringLiteral("bz2") && !fileName.endsWith(QStringLiteral(".tar.bz2")))
        return QStringLiteral("bzip2");
    if (suffix == QStringLiteral("xz") && !fileName.endsWith(QStringLiteral(".tar.xz")))
        return QStringLiteral("xz");
    return suffix.isEmpty() ? QStringLiteral("7z") : QString();
}

} // namespace FileManagerWindowUtils
