#pragma once

#include <QString>

class QWidget;

namespace FileManagerWindowUtils {

QString formatSize(quint64 size);
QString cleanMemberPath(QString path);
bool isSameOrChildPath(const QString &parent, const QString &path);
bool confirmNoDefault(QWidget *parent, const QString &title, const QString &text);
bool isArchiveFile(const QString &path);
bool copyIntoEmptyPath(const QString &source, const QString &destination, QString &error);
bool renameFilesystemPath(const QString &source, const QString &destination);
QString archiveTypeForPath(const QString &path);

} // namespace FileManagerWindowUtils
