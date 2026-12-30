#pragma once
#include "Model.h"

#include <QObject>
#include <QPointer>
#include <QUdpSocket>

class QNetworkAccessManager;
class QNetworkReply;

struct OnvifResult {
    bool ok = false;
    QString error;
    QString manufacturer, model, firmware, serial;
    QVector<StreamUris> channels; // по видеовходам: основной и дополнительный поток
};

// Запрос сведений об устройстве и адресов потоков по ONVIF (WS-UsernameToken).
class OnvifClient : public QObject {
    Q_OBJECT
public:
    explicit OnvifClient(QObject *parent = nullptr);
    void query(const QString &host, int httpPort, const QString &user, const QString &password);

    // Для сбора сведений (окно «Свойства»): произвольные запросы с подписью, ошибка не прерывает работу
    void setTarget(const QString &host, int httpPort, const QString &user, const QString &password);
    // Узнать время устройства (без авторизации); xml — ответ GetSystemDateAndTime или пусто
    void syncClock(std::function<void(const QByteArray &xml)> done);
    // action — заголовки WS-Addressing (Action и To = to или url): их требуют PullMessages / Renew у части устройств
    void call(const QString &url, const QString &body, bool auth,
              std::function<void(bool ok, const QByteArray &xml, const QString &err)> cb,
              const QString &action = QString(), const QString &to = QString(), int timeoutMs = 8000);
    QString deviceServiceUrl() const { return deviceUrl_; }
    QString fixedUrl(const QString &url) const; // адрес и порт, по которым подключались

signals:
    void finished(const OnvifResult &r);

private:
    struct Profile {
        QString token, source;
        int width = 0, height = 0;
        QString uri;
    };
    void post(const QString &url, const QString &body, bool auth, std::function<void(const QByteArray &)> ok);
    void fail(const QString &err);
    QString envelope(const QString &body, bool auth, const QString &action = QString(), const QString &to = QString()) const;
    QString fixHost(const QString &url) const;
    void step3Profiles();
    void step4Uris(int i);
    void finish();

    QNetworkAccessManager *nam_;
    QString host_, user_, pass_;
    int port_ = 80;
    qint64 clockOffset_ = 0; // секунды: время устройства минус наше
    QString deviceUrl_, mediaUrl_;
    QVector<Profile> profiles_;
    OnvifResult res_;
    bool done_ = false;
};

// Поиск ONVIF-устройств в локальной сети (WS-Discovery, мультикаст 239.255.255.250:3702).
// Работает только в своей подсети — маршрутизаторы мультикаст обычно не пропускают.
class OnvifDiscovery : public QObject {
    Q_OBJECT
public:
    explicit OnvifDiscovery(QObject *parent = nullptr);
    void start(int timeoutMs = 3000);

signals:
    void found(const QString &host, int httpPort, const QString &name, const QString &hardware);
    void finished();

private:
    void readPending(QUdpSocket *s);
    QVector<QUdpSocket *> sockets_;
    QSet<QString> seen_;
};
