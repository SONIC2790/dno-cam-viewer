#include "ConfigBackup.h"

#include "Autostart.h"
#include "Crypto.h"
#include "DeviceStore.h"
#include "RecServer.h"
#include "TlsServer.h"

#include <QDir>
#include <QCryptographicHash>
#include <QFile>
#include <QJsonDocument>
#include <QSaveFile>
#include <QSettings>

namespace {

constexpr qint64 kMaxBackup = 32 * 1024 * 1024;
const QStringList keys{"app/closeToTray", "archive/source", "discovery/ranges", "discovery/user",
                       "grid/showInfo", "grid/stretch", "web/enabled", "web/port", "web/https",
                       "window/geometry", "window/panelHidden", "window/splitter"};

bool binarySetting(const QString &key)
{
    return key == "window/geometry" || key == "window/splitter";
}

QString pendingPath() { return QDir(configDir()).filePath("restore-config.pending"); }

bool writePrivate(const QString &path, const QByteArray &data)
{
    QSaveFile file(path);
    return file.open(QIODevice::WriteOnly) &&
           file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner) &&
           file.write(data) == data.size() && file.commit();
}

bool valid(const QJsonObject &backup)
{
    if (backup.value("version").toInt() != 1 || !backup.value("settings").isObject())
        return false;
    if (backup.contains("recorder")) {
        const auto recorder = backup.value("recorder").toObject();
        if (!recorder.value("tasks").isArray() || !recorder.value("volumes").isArray())
            return false;
        for (const auto &v : recorder.value("tasks").toArray())
            if (RecordTask::fromJson(v.toObject()).id.isEmpty())
                return false;
    }
    const auto config = backup.value("config").toObject();
    return config.value("version").toInt() == 2 && config.value("devices").isArray() &&
           config.value("views").isArray() && config.value("groups").isArray() &&
           config.value("security").isObject();
}

} // namespace

namespace ConfigBackup {

QString write(const DeviceStore &store, const QString &path, const QString &password)
{
    if (password.size() < 8)
        return QObject::tr("Пароль должен содержать не менее 8 символов.");
    if (store.lostPasswords() > 0)
        return QObject::tr("Часть паролей устройств не удалось загрузить. Восстановите их перед экспортом.");
    QSettings settings;
    QJsonObject values;
    for (const auto &key : keys) {
        if (!settings.contains(key))
            continue;
        const auto value = settings.value(key);
        values[key] = binarySetting(key) ? QJsonValue(QString::fromLatin1(value.toByteArray().toBase64()))
                                         : QJsonValue::fromVariant(value);
    }
    QJsonObject backup{{"version", 1}, {"config", store.portableConfig()}, {"settings", values},
                       {"autostart", Autostart::enabled()}};
    if (settings.contains("recserver/pendingRestore")) {
        backup["recorder"] = QJsonDocument::fromJson(settings.value("recserver/pendingRestore").toByteArray()).object();
    } else if (RecServer::available()) {
        const auto *server = RecServer::instance();
        if (!server || server->state() != RecServer::State::Online || !server->config().value("tasks").isArray())
            return QObject::tr("Служба записи недоступна. Подключитесь к ней, чтобы включить расписания и диски в экспорт.");
        backup["recorder"] = QJsonObject{{"tasks", server->config().value("tasks")},
                                         {"volumes", server->config().value("volumes")}};
    }
    const QString pfx = TlsServer::pfxSetting();
    if (!pfx.isEmpty()) {
        QFile cert(pfx);
        if (!cert.open(QIODevice::ReadOnly) || cert.size() > kMaxBackup / 2)
            return QObject::tr("Не удалось прочитать файл сертификата сервера.");
        const auto pfxData = cert.readAll();
        if (pfxData.isEmpty() || cert.error() != QFileDevice::NoError)
            return QObject::tr("Не удалось прочитать файл сертификата сервера.");
        backup["certificate"] = QString::fromLatin1(pfxData.toBase64());
        backup["certificatePassword"] = TlsServer::pfxPasswordSetting();
    }
    const auto plain = QJsonDocument(backup).toJson(QJsonDocument::Compact);
    if (plain.size() > kMaxBackup / 2)
        return QObject::tr("Файл настроек слишком большой.");
    const QString encrypted = Crypto::seal(QString::fromUtf8(plain), Crypto::deriveKey(password));
    if (encrypted.isEmpty() || !writePrivate(path, encrypted.toLatin1()))
        return QObject::tr("Не удалось записать файл настроек.");
    return {};
}

QJsonObject read(const QString &path, const QString &password, QString *error)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() > kMaxBackup) {
        *error = QObject::tr("Не удалось прочитать файл настроек или он слишком большой.");
        return {};
    }
    bool ok = false;
    const auto plain = Crypto::unseal(QString::fromLatin1(file.readAll()), password, &ok, nullptr);
    const auto backup = QJsonDocument::fromJson(plain.toUtf8()).object();
    if (!ok || !valid(backup)) {
        *error = QObject::tr("Неверный пароль, повреждённый или неподдерживаемый файл настроек.");
        return {};
    }
    return backup;
}

QString stage(const QJsonObject &backup)
{
    const auto plain = QJsonDocument(backup).toJson(QJsonDocument::Compact);
    const QString encrypted = Crypto::protectLocal(QString::fromUtf8(plain));
    if (!valid(backup) || encrypted.isEmpty() || !writePrivate(pendingPath(), encrypted.toLatin1()))
        return QObject::tr("Не удалось подготовить импорт на следующий запуск.");
    return {};
}

QString applyPending(DeviceStore &store)
{
    QFile file(pendingPath());
    if (!file.exists())
        return {};
    if (!file.open(QIODevice::ReadOnly) || file.size() > kMaxBackup)
        return QObject::tr("Не удалось прочитать ожидающий импорт.");
    const auto plain = Crypto::unprotectLocal(QString::fromLatin1(file.readAll()));
    file.close();
    const auto backup = QJsonDocument::fromJson(plain.toUtf8()).object();
    if (!valid(backup))
        return QObject::tr("Не удалось расшифровать ожидающий импорт.");

    QString pfx;
    if (backup.contains("certificate")) {
        const auto data = QByteArray::fromBase64(backup.value("certificate").toString().toLatin1());
        const auto id = QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex().left(16);
        pfx = QDir(configDir()).filePath("restored-web-" + QString::fromLatin1(id) + ".pfx");
        if (data.isEmpty() || !writePrivate(pfx, data))
            return QObject::tr("Не удалось восстановить сертификат сервера.");
    }
    if (!store.writeImportedConfig(backup.value("config").toObject()))
        return QObject::tr("Не удалось восстановить основной файл настроек.");

    QSettings settings;
    const auto values = backup.value("settings").toObject();
    for (const auto &key : keys) {
        if (values.contains(key)) {
            const auto v = values.value(key);
            settings.setValue(key, binarySetting(key) ? QVariant(QByteArray::fromBase64(v.toString().toLatin1())) : v.toVariant());
        } else {
            settings.remove(key);
        }
    }
    TlsServer::saveHttpsSettings(settings.value("web/https", true).toBool(), pfx,
                                backup.value("certificatePassword").toString());
    if (backup.value("recorder").isObject()) {
        settings.setValue("recserver/pendingRestore",
                          QJsonDocument(backup.value("recorder").toObject()).toJson(QJsonDocument::Compact));
        settings.remove("recserver/restoreError");
    } else {
        settings.remove("recserver/pendingRestore");
        settings.remove("recserver/restoreError");
    }
    settings.sync();
    if (settings.status() != QSettings::NoError)
        return QObject::tr("Не удалось записать дополнительные настройки. Импорт будет повторён при следующем запуске.");
    const bool autostartOk = Autostart::setEnabled(backup.value("autostart").toBool());
    if (!file.remove())
        return QObject::tr("Настройки восстановлены, но не удалось удалить файл ожидающего импорта.");
    return autostartOk ? QString() : QObject::tr("Настройки восстановлены, но не удалось настроить автозапуск.");
}

} // namespace ConfigBackup
