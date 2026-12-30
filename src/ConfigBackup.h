#pragma once

#include <QJsonObject>

class DeviceStore;

namespace ConfigBackup {

QString write(const DeviceStore &store, const QString &path, const QString &password);
QJsonObject read(const QString &path, const QString &password, QString *error);
QString stage(const QJsonObject &backup);
QString applyPending(DeviceStore &store);

} // namespace ConfigBackup
