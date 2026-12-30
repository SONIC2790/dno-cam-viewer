#pragma once
#include "../Model.h"

#include <QString>
#include <QVector>

// Настройки службы записи (сервер записи). Файл <папка данных>/recorder.json.
// Пароли камер и адреса потоков (в них логин и пароль) хранятся зашифрованными ключом этого компьютера
// (Crypto::protectLocal; ключ — <папка данных>/secret.key, у службы — DPAPI учётной записи службы).

// Камера, которую пишет служба. Передаёт программа (только те, что есть в заданиях).
struct ServerCam {
    QString id;      // "<deviceId>/<канал>" — как в программе
    QString name;    // название канала
    QString device;  // название устройства
    QString mainUrl; // адреса потоков с учётными данными (в памяти — открыто, в файле — зашифровано)
    QString subUrl;
    bool tcp = true;
    // События движения / тревоги с устройства
    QString vendor;  // ключ профиля: dahua, hikvision, uniview, onvif…
    QString host;
    int httpPort = 80;
    QString user;
    QString password;
    int channel = 1;

    QJsonObject toJson(bool forFile) const; // forFile — с зашифрованными секретами; иначе без секретов
    static ServerCam fromJson(const QJsonObject &o, bool fromFile);
    bool sameSecrets(const ServerCam &o) const;
};

// Диск (папка) пула записи
struct StorageVolume {
    QString path;       // выбранная папка; записи — в <path>/DNO.CAM Records
    bool enabled = true;
    int reserveGb = 10; // оставлять свободным: меньше — удаляются самые старые записи (перезапись по кругу)
    QJsonObject toJson() const;
    static StorageVolume fromJson(const QJsonObject &o);
};

struct ServerConfig {
    QString passHash; // PBKDF2 пароля доступа к службе (base64), пусто — пароль ещё не задан
    QString passSalt;
    int port = 8095;  // API на 127.0.0.1
    QVector<ServerCam> cams;
    QVector<RecordTask> tasks;
    QVector<StorageVolume> volumes;

    bool load(const QString &file, QString *error);
    bool save(const QString &file, QString *error) const;
    const ServerCam *cam(const QString &id) const;
    void setPassword(const QString &password);
    bool checkPassword(const QString &password) const;
};

// Журнал службы: <папка данных>/recorder.log (до 2 МБ, предыдущий — recorder.log.1). Паролей не писать.
namespace RecLog {
void init(const QString &dir, bool console);
void write(const QString &line);
} // namespace RecLog

// Папка данных службы: Windows — %ProgramData%\DNO.CAM Viewer\Recorder, Linux — /var/lib/dnocam-recorder
QString recorderDataDir();
// Папка записей по умолчанию (пул пуст): <папка данных>/Records
QString defaultRecordsDir();
