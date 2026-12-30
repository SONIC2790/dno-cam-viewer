#pragma once
#include <QObject>
#include <QSet>
#include <QVector>

class QUdpSocket;

// Что удалось узнать об устройстве при поиске (любое поле может быть пустым)
struct FoundDevice {
    QString host;
    QString vendor;   // ключ VendorProfile: dahua, hikvision, onvif…
    QString model;
    QString mac;
    QString serial;
    QString note;     // «не активирована», «другая подсеть» и т.п.
    int httpPort = 0;
    QString source;   // «Dahua», «SADP», «ONVIF», «порты»
};

// Поиск камер и регистраторов в своей сети по фирменным протоколам (широковещание/мультикаст):
//  - Dahua DHDiscover (UDP 37810) — Dahua и OEM (Imou, RVi, Tantos, EZ-IP…), находит и в чужой подсети;
//  - Hikvision SADP (UDP 37020) — Hikvision, HiWatch и OEM, в т.ч. неактивированные;
//  - ONVIF WS-Discovery (UDP 3702) — остальные.
class LanDiscovery : public QObject {
    Q_OBJECT
public:
    explicit LanDiscovery(QObject *parent = nullptr);
    ~LanDiscovery() override;
    void start(int timeoutMs = 4000);

signals:
    void found(const FoundDevice &d);
    void finished();

private:
    void readDahua(QUdpSocket *s);
    void readSadp(QUdpSocket *s);
    void report(FoundDevice d);

    QVector<QUdpSocket *> sockets_;
    QSet<QString> seen_; // источник + адрес
    int pending_ = 0;
};

// Определение производителя по HTTP без пароля (у найденных сканированием портов хостов):
// Dahua — 401 «Login to …» на magicBox.cgi, Hikvision — ISAPI, прочие — по заголовкам и странице входа.
class HttpFingerprint : public QObject {
    Q_OBJECT
public:
    explicit HttpFingerprint(QObject *parent = nullptr);
    void check(const QString &host, int port);
    void checkRtsp(const QString &host, int port);
    void checkOnvif(const QString &host, int port);
    void cancel() { ++generation_; pending_ = 0; }
    int pending() const { return pending_; }

signals:
    // vendor пустой — не похоже на камеру
    void identified(const QString &host, const QString &vendor, const QString &model);

private:
    void step(const QString &host, int port, int stage);
    int pending_ = 0;
    int generation_ = 0;
};

// Адрес этого компьютера (свои службы на 554/80 — не камеры)
bool isOwnAddress(const QString &host);
// Адрес из одной из своих подсетей?
bool isInLocalSubnet(const QString &host);
