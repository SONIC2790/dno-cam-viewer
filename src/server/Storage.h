#pragma once
#include "ServerConfig.h"

#include <QDate>
#include <QDateTime>
#include <QHash>
#include <QMutex>
#include <QSet>
#include <QVector>

#include <atomic>

// Пул дисков записи.
// Файлы: <диск>/DNO.CAM Records/<ключ камеры>/<гггг-мм-дд>/<чч-мм-сс>_<вид>.mkv (.mp4 — запись со сжатием).
//   вид: c — постоянная, m — движение (камера), d — детектор службы, a — тревога.
//   Начало — в имени файла, конец — время последнего изменения файла (запись идёт — «сейчас»).
//   Так шкала строится без базы данных и без вскрытия файлов, а после сбоя ничего не нужно чинить.
// События (для шкалы при постоянной записи): <папка данных>/events/<ключ камеры>/<дата>.txt
// Новый кусок пишется на диск, где больше всего места сверх запаса. Свободно меньше запаса —
// удаляются самые старые куски на этом диске (перезапись по кругу). Срок хранения камеры — отдельно.
struct VolumeStatus {
    QString path;       // как в настройках
    QString root;       // <path>/DNO.CAM Records
    bool enabled = true;
    qint64 reserve = 0; // байт
    bool ok = false;    // можно писать
    QString state;      // ok | missing | readonly | error | disabled
    QString error;
    qint64 total = 0, free = 0;
    qint64 records = 0;  // байт наших записей (по последнему обходу)
    int files = 0;
    QDate oldest;        // самая старая запись на диске
    QString fs, device;
    int smart = -1;      // -1 — нет данных, 0 — норма, 1 — диск сообщает о скором отказе
    QString smartText;
    int writeErrors = 0;
    qint64 errorUntilMs = 0;
    QJsonObject toJson() const;
};

struct FileSeg {
    QString path;
    QDateTime start, end;
    char kind = 'c';
    qint64 size = 0;
};

struct EventMark {
    QDateTime start, end;
    char kind = 'm';
};

class Storage {
public:
    Storage(const QString &dataDir);

    void setVolumes(const QVector<StorageVolume> &list);
    // Подготовить новый диск пула: создать папку записей. Потом папка сама не создаётся: если диск
    // не подключён (Linux: не смонтирован), запись не должна уйти на системный диск.
    static bool initVolume(const QString &path, QString *error);
    QVector<VolumeStatus> status() const;
    QStringList roots() const; // все папки записей (и выключенных дисков — для чтения)

    // Папка дня для нового куска (создаётся). Пусто — писать некуда (error — почему).
    QString openDir(const QString &camKey, const QDateTime &start, QString *volumeRoot, QString *error);
    void reportWriteError(const QString &volumeRoot, const QString &error);
    void setActive(const QString &file, bool on); // файл сейчас пишется
    bool isActive(const QString &file) const;

    // Обновить состояние дисков (быстро: место, доступность). Потокобезопасно.
    void refresh();
    // Обслуживание (в отдельном потоке, долго): перезапись по кругу, срок хранения, обход размеров, SMART.
    // keepDays: ключ камеры → дней (0 — без срока)
    void maintain(const QHash<QString, int> &keepDays, bool full);
    bool needsUrgentCleanup() const;

    QVector<FileSeg> files(const QString &camKey, const QDate &day) const;
    QVector<EventMark> events(const QString &camKey, const QDate &day) const;
    void appendEvent(const QString &camKey, const EventMark &e);
    QVector<QDate> days(const QString &camKey, const QDate &from, const QDate &to) const; // дни с записями

    qint64 bytesPerDay() const;  // средний объём записи в сутки (по обходу)
    double daysCapacity() const; // на сколько суток хватает пула при таком объёме (0 — неизвестно)

    static QString camKey(const QString &camId); // "<deviceId>/<канал>" → имя папки
    static bool parseName(const QString &name, QTime *t, char *kind);

private:
    struct Vol {
        StorageVolume cfg;
        VolumeStatus st;
    };
    void refreshOne(Vol &v);
    void cleanupVolume(const QString &root, qint64 reserve);
    void applyRetention(const QString &root, const QHash<QString, int> &keepDays);
    void scanSizes();
    void checkSmart();
    bool removeFile(const QString &path);

    QString dataDir_;
    mutable QMutex m_;
    QVector<Vol> vols_;
    QSet<QString> active_;
    qint64 lastScanMs_ = 0, lastSmartMs_ = 0;
    qint64 bytesPerDay_ = 0;
};
