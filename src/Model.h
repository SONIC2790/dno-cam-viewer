#pragma once
#include <QJsonObject>
#include <QMap>
#include <QRect>
#include <QString>
#include <QVector>

// ---------- Профили производителей ----------
// Шаблоны пути RTSP. Подстановки: {ch} — номер канала, {ch2} — номер канала из 2 цифр,
// {ch0} — номер канала с нуля, {user}, {pass} — учётные данные (для прошивок, где они в пути).
struct VendorProfile {
    QString key;
    QString name;        // отображаемое название
    QString brands;      // кто ещё использует ту же прошивку / адреса
    int servicePort;     // служебный порт производителя (37777, 8000, 34567…) или HTTP
    int rtspPort;
    QString mainPath;
    QString subPath;     // пусто — дополнительного потока нет
    bool credsInPath = false;
    QString note;
    bool httpStream = false; // поток MJPEG по HTTP (порт HTTP), а не RTSP

    static const QVector<VendorProfile> &all();
    static const VendorProfile &byKey(const QString &key);
    // Угадать производителя по открытому служебному порту
    static QString guessByPort(int port);
};

// ---------- Устройство (камера, регистратор) ----------
struct StreamUris {
    QString main;
    QString sub;
    QString sourceToken; // ONVIF VideoSourceConfiguration SourceToken
};

struct DeviceInfo {
    QString id;
    QString name;
    QString vendor = "dahua";   // ключ VendorProfile; "onvif" — адреса из ONVIF; "custom" — вручную
    QString type = "IPC";       // IPC | NVR | DVR
    QString host;
    int port = 37777;           // служебный порт (как в SmartPSS); для видео не используется
    int rtspPort = 554;
    int httpPort = 80;          // веб-интерфейс и ONVIF
    QString user = "admin";
    QString password;
    int channels = 1;
    int firstChannel = 1;
    QString model;
    QString serial;
    QString firmware;
    QString groupId;
    bool tcp = true;
    bool trustSelfSigned = false; // TRASSIR Server: принять самоподписанный сертификат HTTPS (решение пользователя)
    QString customMain;         // для vendor=custom: полный адрес (можно с {ch})
    QString customSub;
    QVector<StreamUris> onvifUris;      // для vendor=onvif: по каналам
    QMap<int, QString> channelNames;    // имена каналов, полученные с регистратора
    QMap<int, QString> channelAliases;  // свои имена каналов — только на этом компьютере (не экспортируются)
};

struct GroupInfo {
    QString id;
    QString name;
    QString parentId;
};

// Канал устройства — то, что показывается в плитке.
// id канала: "<deviceId>/<номер>"
struct CameraInfo {
    QString id;
    QString deviceId;
    int channel = 1;
    QString name;
    QString mainUrl;
    QString subUrl; // пусто — только основной
    bool tcp = true;
};

QString channelId(const QString &deviceId, int channel);
bool parseChannelId(const QString &id, QString *deviceId, int *channel);
QString channelName(const DeviceInfo &d, int channel);  // для плиток: своё имя → имя с регистратора → «Имя — Канал N»
QString channelTitle(const DeviceInfo &d, int channel); // своё имя или имя с регистратора, может быть пустым
CameraInfo makeChannel(const DeviceInfo &d, int channel);
QString buildStreamUrl(const DeviceInfo &d, int channel, bool mainStream);
QString buildStreamUrl(const CameraInfo &cam, bool mainStream);
QString maskedUrl(const QString &url);
// Папка настроек: обычно %LOCALAPPDATA%\CamViewer\CamViewer; переменная CAMVIEWER_CONFIG_DIR — своя папка
// (отладка, вторая копия программы — без влияния на основные настройки)
QString configDir();

// ---------- Раскладки и виды ----------
struct LayoutTemplate {
    QString name;
    int cols = 1;
    int rows = 1;
    QVector<QRect> cells;

    static LayoutTemplate grid(const QString &name, int cols, int rows);
    static const QVector<LayoutTemplate> &presets();
    static LayoutTemplate byName(const QString &name);
};

struct ViewInfo {
    QString id;
    QString name;
    QString layout = "4x4";
    QVector<QString> cells; // id канала по индексу ячейки
    QVector<int> streams;   // выбор потока пользователем по ячейкам: 0 — авто (по размеру плитки), 1 — основной, 2 — доп.
};

// ---------- Запись (сервер записи) ----------
// Задание: какие камеры, в какие дни и часы писать, как (постоянно / по движению), с каким сжатием и сколько хранить.
// Выполняет служба записи (src/server), файлы — на дисках пула службы.
struct RecordTask {
    enum Mode {
        Continuous = 0,   // постоянно (в окне расписания)
        CameraMotion = 1, // по событиям движения/тревоги с камеры
        Analysis = 2,     // по детектору движения службы
        AnyMotion = 3     // по событиям камеры или детектору
    };
    QString id;
    QString name;
    bool enabled = true;
    QVector<QString> cameras; // id каналов ("<deviceId>/<номер>")
    bool mainStream = true;   // основной поток (иначе дополнительный — меньше места)
    int days = 0x7f;          // дни недели: бит 0 — понедельник … бит 6 — воскресенье
    int fromMin = 0;          // начало, минуты от полуночи
    int toMin = 24 * 60;      // конец; меньше начала — через полночь; from == 0 и to == 1440 — круглосуточно
    int quality = 0;          // ExportQuality: 0 — как с камеры, 1 — хорошее, 2 — сильное, 3 — максимальное сжатие
    int segmentMin = 30;      // длина одного файла, мин
    int keepDays = 0;         // хранить дней (0 — не удалять; место освобождается перезаписью по кругу)
    int mode = Continuous;
    int preSec = 5;           // предзапись перед событием, с
    int postSec = 15;         // запись после окончания события, с
    int sensitivity = 5;      // детектор движения: 1 — грубо … 10 — очень чувствительно

    bool motionMode() const { return mode != Continuous; }
    bool cameraEvents() const { return mode == CameraMotion || mode == AnyMotion; }
    bool analysis() const { return mode == Analysis || mode == AnyMotion; }
    QJsonObject toJson() const;
    static RecordTask fromJson(const QJsonObject &o);

    bool activeAt(const class QDateTime &t) const; // попадает ли момент в расписание
    int secondsLeft(const class QDateTime &t) const; // сколько секунд до конца текущего окна (если активно)
};
