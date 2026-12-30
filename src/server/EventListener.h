#pragma once
#include <QObject>
#include <QPointer>
#include <QTimer>

class OnvifClient;
class QNetworkAccessManager;
class QNetworkReply;
struct ServerCam;

// События движения и тревоги с устройства (одно подключение на устройство — для всех его каналов):
//  Dahua / RVi — /cgi-bin/eventManager.cgi?action=attach (поток «Code=VideoMotion;action=Start;index=0»);
//  Hikvision — /ISAPI/Event/notification/alertStream (поток XML EventNotificationAlert);
//  остальные (Uniview, ONVIF) — ONVIF PullPoint: CreatePullPointSubscription → PullMessages.
// Неверный пароль повторно отправляется не раньше чем через 10 минут (не блокировать учётную запись).
class EventListener : public QObject {
    Q_OBJECT
public:
    struct Target {
        QString vendor, host, user, password;
        int httpPort = 80;
    };
    explicit EventListener(const Target &t, QObject *parent = nullptr);
    ~EventListener() override;

    static QString keyOf(const ServerCam &c); // одно подключение на устройство и учётную запись
    static Target targetOf(const ServerCam &c);
    QString error() const { return error_; }
    QString kindName() const;

signals:
    // channel — номер канала с 1 (0 — неизвестен); kind: m — движение, a — тревога/пересечение;
    // pulse — событие без «конца» (продлевается повторами)
    void event(int channel, char kind, bool active, bool pulse);

private:
    void start();
    void retry(int ms, const QString &error);
    void startStream(const QString &path);
    void onData();
    void parseDahua();
    void parseHik();
    void onvifCaps();
    void onvifSubscribe();
    void onvifPull();
    void onvifRenew();
    void onvifParse(const QByteArray &xml);

    enum class Kind { Dahua, Hik, Onvif };
    Target t_;
    Kind kind_;
    QNetworkAccessManager *nam_ = nullptr;
    QPointer<QNetworkReply> rep_;
    QByteArray buf_;
    QTimer retry_;
    QTimer watchdog_;
    QString error_;
    OnvifClient *onvif_ = nullptr;
    QString eventsUrl_, pullUrl_, pullTo_;
    qint64 lastRenewMs_ = 0;
    bool stopped_ = false;
    int gen_ = 0;
};
