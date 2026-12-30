#pragma once
#include "Model.h"

#include <QMap>
#include <QObject>
#include <QPair>
#include <QStringList>

#include <functional>

class OnvifClient;

// Технические сведения об устройстве для окна «Свойства»: модель, версии ПО, каналы и форматы потоков,
// жёсткие диски, сеть, время и NTP. Источник — родной API производителя (Hikvision ISAPI, Dahua CGI),
// для остальных и как запасной вариант — ONVIF.

struct StreamFormat {
    QString codec;
    int width = 0, height = 0;
    double fps = 0;
    int kbps = 0;
    QString rateControl; // CBR / VBR
    QString audio;       // кодек звука, пусто — без звука
    bool known() const { return !codec.isEmpty() || width > 0; }
    QString text() const;
};

struct ChannelDetail {
    int channel = 0;  // номер канала в программе
    QString deviceName; // имя на регистраторе
    QString source;   // адрес IP-камеры / «аналоговый вход»
    QString protocol; // протокол подключения IP-камеры
    QString model;
    int state = -1;   // -1 неизвестно, 0 нет связи, 1 в сети
    QString stateText;
    StreamFormat main, sub;
};

struct DiskDetail {
    QString name, type, status, extra; // extra — SMART, температура, наработка
    qint64 totalMB = -1, freeMB = -1;
    bool alarm = false;
    bool absent = false; // пустой отсек / диск не установлен — не неисправность
};

using KeyValues = QVector<QPair<QString, QString>>;

struct DeviceDetails {
    bool ok = false;
    QString error;
    QString method;            // чем получено
    KeyValues general;         // модель, серийный номер, версии
    KeyValues state;           // время работы, загрузка процессора и памяти
    KeyValues network;
    KeyValues time;            // время устройства, часовой пояс, NTP
    QVector<ChannelDetail> channels;
    bool disksKnown = false;   // устройство ответило на запрос о дисках
    int diskHttp = 0;          // код ответа на запрос о дисках (401/403 — нет прав)
    QVector<DiskDetail> disks;
    QStringList alarms;        // неисправности (диски)
    QStringList warnings;      // каналы без связи, расхождение часов
    QStringList notes;         // что получить не удалось
};

class DetailsCollector : public QObject {
    Q_OBJECT
public:
    explicit DetailsCollector(QObject *parent = nullptr);
    void start(const DeviceInfo &d);
    // Только диски и SMART (фоновая проверка DiskHealth): Hikvision ISAPI, Dahua CGI; другие — сразу finished с ok=false
    void startDisks(const DeviceInfo &d);

signals:
    void progress(const QString &text);
    void finished(const DeviceDetails &d);

private:
    using Handler = std::function<void(int http, const QByteArray &data)>;
    void get(const QString &path, Handler cb);
    void step(const QString &path, Handler cb);     // HTTP-запрос в очередь
    void task(std::function<void()> fn);            // произвольный шаг; по завершении вызвать next()
    void soap(const QString &url, const QString &body, std::function<void(bool ok, const QByteArray &xml)> cb);
    void next();
    void tryNext(); // следующий способ опроса
    void hikvision();
    void dahua();
    void hikDisks();   // шаги: диски и SMART (в очередь)
    void dahuaDisks();
    void onvif();
    void finish();
    void noteFail(const QString &what, int http);
    ChannelDetail &chan(int ch);
    void checkClock(const QDateTime &deviceTime, bool isUtc);

    DeviceInfo dev_;
    DeviceDetails res_;
    QStringList methods_, errors_;
    QVector<std::function<void()>> queue_;
    QMap<int, ChannelDetail> chans_;
    OnvifClient *onvif_ = nullptr;
    bool finished_ = false;
};

QString formatSizeMB(qint64 mb);
