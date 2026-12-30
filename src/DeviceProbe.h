#pragma once
#include "Model.h"

#include <QObject>
#include <QSet>
#include <QStringList>

class QNetworkAccessManager;
class OnvifClient;

// Автоопределение устройства: модель, серийный номер, тип (IPC/NVR/DVR), число и названия каналов.
// Порядок: родной HTTP API производителя (Dahua CGI, Hikvision ISAPI), XMeye (DVRIP 34567), затем ONVIF.
// Производитель «auto»: сначала проверяются открытые порты (37777 — Dahua, 8000 — Hikvision, 34567 — XMeye,
// ONVIF на 80/8899/8080/2020…), по ним выбирается порядок опроса; заодно находятся порты HTTP, RTSP и служебный.
struct ProbeResult {
    bool ok = false;
    QString error;
    QString vendor;   // dahua / hikvision / onvif
    QString manufacturer, model, serial, firmware, type;
    int channels = 0;
    QMap<int, QString> channelNames;
    QVector<StreamUris> onvifUris;
    QString method;   // чем определили
    int httpPort = 0;    // где ответил HTTP API / ONVIF (0 — не менялся)
    int rtspPort = 0;    // открытый порт RTSP (автоопределение)
    int servicePort = 0; // служебный порт производителя (37777, 8000, 34567), если открыт
    QString streamUrl;   // найден подбором (MJPEG по HTTP или общий адрес RTSP): адрес потока без логина (профиль «Другая»)
    QString streamSubUrl; // доп. поток к нему (если у адреса есть пара), иначе пусто
};

// Перенести результат опроса в устройство (модель, каналы, адреса ONVIF…)
void applyProbe(DeviceInfo &d, const ProbeResult &r);
// Устройство, найденное по ONVIF, у которого есть свой профиль с архивом (Uniview, TP-Link VIGI NVR); пусто — остаётся ONVIF
QString onvifVendorProfile(const ProbeResult &r);

class DeviceStore;

// Фоновый опрос многих устройств (после импорта / сканирования), не больше N одновременно.
class ProbeQueue : public QObject {
    Q_OBJECT
public:
    ProbeQueue(DeviceStore *store, QObject *parent = nullptr);
    void enqueue(const QVector<QString> &deviceIds);
    int pending() const { return queue_.size() + running_; }

signals:
    void progress(int left);

private:
    void pump();
    DeviceStore *store_;
    QVector<QString> queue_;
    int running_ = 0;
};

class DeviceProbe : public QObject {
    Q_OBJECT
public:
    explicit DeviceProbe(QObject *parent = nullptr);
    // vendorHint: ключ профиля, если известен (иначе пробуем всё)
    void start(const QString &host, int httpPort, const QString &user, const QString &password,
               const QString &vendorHint);
    void setTrustSelfSigned(bool on) { trust_ = on; } // TRASSIR Server: принять самоподписанный сертификат
    void setServicePort(int port) { servicePort_ = port; } // XMeye: порт DVRIP (34567)

signals:
    void finished(const ProbeResult &r);
    void progress(const QString &text);

private:
    void get(const QString &path, std::function<void(int http, const QByteArray &)> cb);
    void tryEverfocus();
    void tryDahua();
    void tryHikvision();
    void tryOnvif();
    void tryTrassir();
    void tryEchd();
    void tryXmeye();
    void tryRtspGuess(); // ни один API не ответил: подобрать адрес RTSP по профилям производителей
    void tryHttpMjpeg(); // старые камеры без RTSP: подобрать адрес MJPEG по HTTP (TRENDnet, D-Link…)
    void scanPorts();
    void nextStep();
    void done();

    QNetworkAccessManager *nam_;
    QString host_, user_, pass_, hint_;
    int port_ = 80;
    bool trust_ = false;
    bool auto_ = false;
    int servicePort_ = 0;
    int onvifPort_ = 0;
    QStringList steps_;
    QSet<int> open_;
    ProbeResult res_;
    QStringList errors_;
};
