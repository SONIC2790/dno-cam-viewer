#include "LanDiscovery.h"
#include "Onvif.h"

#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkInterface>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QTcpSocket>
#include <QTimer>
#include <QUdpSocket>
#include <QUrl>
#include <QUuid>
#include <QtEndian>

namespace {

constexpr quint16 kDahuaPort = 37810;
constexpr quint16 kSadpPort = 37020;
const QHostAddress kDahuaGroup("239.255.255.251");
const QHostAddress kSadpGroup("239.255.255.250");

struct Iface {
    QNetworkInterface iface;
    QNetworkAddressEntry entry;
};

QVector<Iface> ipv4Interfaces()
{
    QVector<Iface> out;
    for (const QNetworkInterface &i : QNetworkInterface::allInterfaces()) {
        if (!(i.flags() & QNetworkInterface::IsUp) || (i.flags() & QNetworkInterface::IsLoopBack) ||
            !(i.flags() & QNetworkInterface::CanMulticast))
            continue;
        for (const QNetworkAddressEntry &e : i.addressEntries())
            if (e.ip().protocol() == QAbstractSocket::IPv4Protocol)
                out.push_back({i, e});
    }
    return out;
}

QUdpSocket *listenSocket(QObject *parent, quint16 port, const QHostAddress &group, const QVector<Iface> &ifs)
{
    auto *s = new QUdpSocket(parent);
    // Порт может быть занят другой программой (SmartPSS, SADP Tool) — делим его; не вышло — любой свободный
    if (!s->bind(QHostAddress::AnyIPv4, port, QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint) &&
        !s->bind(QHostAddress(QHostAddress::AnyIPv4), quint16(0))) {
        delete s;
        return nullptr;
    }
    for (const Iface &i : ifs)
        s->joinMulticastGroup(group, i.iface);
    return s;
}

QString xmlText(const QByteArray &xml, const char *tag)
{
    const QRegularExpression re(QString("<(?:\\w+:)?%1>([^<]*)</(?:\\w+:)?%1>").arg(tag));
    const auto m = re.match(QString::fromUtf8(xml));
    return m.hasMatch() ? m.captured(1).trimmed() : QString();
}

QString normMac(QString mac)
{
    mac = mac.trimmed().toUpper();
    mac.replace('-', ':');
    return mac;
}

} // namespace

bool isOwnAddress(const QString &host)
{
    const QHostAddress a(host);
    for (const QHostAddress &own : QNetworkInterface::allAddresses())
        if (own.protocol() == QAbstractSocket::IPv4Protocol && own.isEqual(a, QHostAddress::ConvertV4MappedToIPv4))
            return true;
    return false;
}

bool isInLocalSubnet(const QString &host)
{
    const QHostAddress a(host);
    for (const Iface &i : ipv4Interfaces())
        if (i.entry.prefixLength() > 0 && a.isInSubnet(i.entry.ip(), i.entry.prefixLength()))
            return true;
    return false;
}

// ======================= LanDiscovery =======================

LanDiscovery::LanDiscovery(QObject *parent) : QObject(parent) {}

LanDiscovery::~LanDiscovery() = default;

void LanDiscovery::start(int timeoutMs)
{
    const QVector<Iface> ifs = ipv4Interfaces();

    // ---- Dahua DHDiscover: 32-байтовый заголовок «DHIP» + JSON ----
    if (QUdpSocket *s = listenSocket(this, kDahuaPort, kDahuaGroup, ifs)) {
        connect(s, &QUdpSocket::readyRead, this, [this, s] { readDahua(s); });
        sockets_.push_back(s);
        const QByteArray body = R"({"method":"DHDiscover.search","params":{"mac":"","uni":1}})";
        QByteArray pkt(32, 0);
        auto *h = reinterpret_cast<uchar *>(pkt.data());
        qToLittleEndian<quint32>(0x20, h);
        memcpy(h + 4, "DHIP", 4);
        qToLittleEndian<quint32>(quint32(body.size()), h + 16);
        qToLittleEndian<quint32>(quint32(body.size()), h + 24);
        pkt += body;
        for (const Iface &i : ifs) {
            s->setMulticastInterface(i.iface);
            s->writeDatagram(pkt, kDahuaGroup, kDahuaPort);
            if (!i.entry.broadcast().isNull())
                s->writeDatagram(pkt, i.entry.broadcast(), kDahuaPort);
        }
        s->writeDatagram(pkt, QHostAddress::Broadcast, kDahuaPort);
    }

    // ---- Hikvision SADP: XML-запрос inquiry на мультикаст 239.255.255.250:37020 ----
    if (QUdpSocket *s = listenSocket(this, kSadpPort, kSadpGroup, ifs)) {
        connect(s, &QUdpSocket::readyRead, this, [this, s] { readSadp(s); });
        sockets_.push_back(s);
        const QByteArray probe = QString("<?xml version=\"1.0\" encoding=\"utf-8\"?><Probe><Uuid>%1</Uuid>"
                                         "<Types>inquiry</Types></Probe>")
                                     .arg(QUuid::createUuid().toString(QUuid::WithoutBraces).toUpper())
                                     .toUtf8();
        for (const Iface &i : ifs) {
            s->setMulticastInterface(i.iface);
            s->writeDatagram(probe, kSadpGroup, kSadpPort);
        }
    }

    // ---- ONVIF WS-Discovery ----
    auto *onvif = new OnvifDiscovery(this);
    connect(onvif, &OnvifDiscovery::found, this,
            [this](const QString &host, int port, const QString &name, const QString &hw) {
                FoundDevice d;
                d.host = host;
                d.httpPort = port;
                d.source = "ONVIF";
                d.model = QString("%1 %2").arg(name, hw).trimmed();
                const QString all = d.model.toLower();
                if (all.contains("dahua") || hw.startsWith("DH-") || hw.startsWith("IPC-H"))
                    d.vendor = "dahua";
                else if (all.contains("hikvision") || hw.startsWith("DS-"))
                    d.vendor = "hikvision";
                else
                    d.vendor = "onvif";
                report(d);
            });
    connect(onvif, &OnvifDiscovery::finished, onvif, &QObject::deleteLater);
    onvif->start(timeoutMs);

    QTimer::singleShot(timeoutMs + 200, this, [this] {
        for (auto *s : sockets_)
            s->deleteLater();
        sockets_.clear();
        emit finished();
    });
}

void LanDiscovery::report(FoundDevice d)
{
    const QString key = d.source + "|" + d.host;
    if (d.host.isEmpty() || seen_.contains(key) || isOwnAddress(d.host))
        return;
    seen_.insert(key);
    if (!isInLocalSubnet(d.host)) {
        const QString n = tr("другая подсеть — смените IP устройства или адрес ПК");
        d.note = d.note.isEmpty() ? n : d.note + ", " + n;
    }
    emit found(d);
}

void LanDiscovery::readDahua(QUdpSocket *s)
{
    while (s->hasPendingDatagrams()) {
        QByteArray data(int(s->pendingDatagramSize()), 0);
        QHostAddress from;
        s->readDatagram(data.data(), data.size(), &from);
        const int a = data.indexOf('{'), b = data.lastIndexOf('}');
        if (a < 0 || b <= a)
            continue;
        const QJsonObject root = QJsonDocument::fromJson(data.mid(a, b - a + 1)).object();
        if (root.value("method").toString() == "DHDiscover.search")
            continue; // собственный запрос вернулся мультикастом
        const QJsonObject info = root.value("params").toObject().value("deviceInfo").toObject();
        if (info.isEmpty())
            continue;
        FoundDevice d;
        d.source = "Dahua";
        d.vendor = "dahua";
        d.host = info.value("IPv4Address").toObject().value("IPAddress").toString();
        if (d.host.isEmpty())
            d.host = QHostAddress(from.toIPv4Address()).toString();
        d.model = info.value("DeviceType").toString();
        if (d.model.isEmpty())
            d.model = info.value("DeviceClass").toString();
        const QString oem = info.value("Vendor").toString();
        if (!oem.isEmpty() && oem.compare("Dahua", Qt::CaseInsensitive) != 0 &&
            oem.compare("General", Qt::CaseInsensitive) != 0)
            d.model = (oem + " " + d.model).trimmed();
        d.serial = info.value("SerialNo").toString();
        d.mac = normMac(info.value("Mac").toString());
        d.httpPort = info.value("HttpPort").toInt();
        report(d);
    }
}

void LanDiscovery::readSadp(QUdpSocket *s)
{
    while (s->hasPendingDatagrams()) {
        QByteArray data(int(s->pendingDatagramSize()), 0);
        QHostAddress from;
        s->readDatagram(data.data(), data.size(), &from);
        if (!data.contains("ProbeMatch"))
            continue; // свои запросы и запросы других программ
        FoundDevice d;
        d.source = "SADP";
        d.vendor = "hikvision";
        d.host = xmlText(data, "IPv4Address");
        if (d.host.isEmpty())
            d.host = QHostAddress(from.toIPv4Address()).toString();
        d.model = xmlText(data, "DeviceDescription");
        if (d.model.isEmpty())
            d.model = xmlText(data, "DeviceType");
        d.serial = xmlText(data, "DeviceSN");
        d.mac = normMac(xmlText(data, "MAC"));
        d.httpPort = xmlText(data, "HttpPort").toInt();
        if (xmlText(data, "Activated").compare("false", Qt::CaseInsensitive) == 0)
            d.note = tr("не активирована — задайте пароль в SADP или веб-интерфейсе");
        report(d);
    }
}

// ======================= HttpFingerprint =======================

namespace {

// Ключевые слова в заголовке Server, странице входа и realm
QString vendorByText(const QString &textLower, const QString &url)
{
    struct K {
        const char *word;
        const char *vendor;
    };
    static const K keys[] = {
        {"dahua", "dahua"},         {"hikvision", "hikvision"},   {"app-webs", "hikvision"},
        {"doc/page/login.asp", "hikvision"}, {"hiwatch", "hikvision"}, {"uniview", "uniview"}, {"tiandy", "tiandy"},
        {"milesight", "milesight"}, {"reolink", "reolink"},       {"trassir", "trassir"},
        {"axis communications", "axis"},           {"vivotek", "vivotek"},       {"bosch", "bosch"},
        {"grandstream", "grandstream"}, {"beward", "beward"},
        {"tp-link", "tplink"}, {"tapo", "tplink"}, {"vigi", "tplink"},
        {"polyvision", "polyvision"}, {"activecam", "activecam"},
        {"netsurveillance", "xiongmai"}, {"xmeye", "xiongmai"},   {"satvision", "satvision"},
        {"foscam", "foscam"},       {"trendnet", "trendnet"},     {"tv-ip", "trendnet"},
    };
    const QString all = textLower + " " + url.toLower();
    static const QRegularExpression infrastructure(
        R"(yandexstation|tl-(?:sg|sl|sx|er)\d|\barcher\b|\bomada\b|\b(?:ethernet|gigabit|managed|smart)\s+switch\b|\b(?:wi-?fi|wireless|broadband)\s+router\b)");
    if (infrastructure.match(all).hasMatch())
        return {};
    static const QRegularExpression video(
        R"(\btapo\b|\bvigi\b|\b(?:ip|network|security)\s+camera\b|\b(?:nvr|dvr|onvif)\b|netsurveillance|app-webs|/doc/page/login\.asp|\btv-ip\w+)");
    if (!video.match(all).hasMatch())
        return {};
    for (const K &k : keys)
        if (all.contains(QLatin1String(k.word)))
            return QLatin1String(k.vendor);
    return QString();
}

} // namespace

HttpFingerprint::HttpFingerprint(QObject *parent) : QObject(parent) {}

void HttpFingerprint::check(const QString &host, int port)
{
    ++pending_;
    step(host, port, 0);
}

void HttpFingerprint::checkRtsp(const QString &host, int port)
{
    ++pending_;
    auto *socket = new QTcpSocket(this);
    socket->setReadBufferSize(16385);
    auto *timeout = new QTimer(socket);
    timeout->setSingleShot(true);
    const int generation = generation_;
    auto finish = [this, socket, timeout, host, generation](bool confirmed) {
        timeout->stop();
        socket->disconnect(this);
        socket->abort();
        socket->deleteLater();
        if (generation != generation_)
            return;
        --pending_;
        emit identified(host, confirmed ? QStringLiteral("rtsp") : QString(), QString());
    };
    connect(timeout, &QTimer::timeout, this, [finish] { finish(false); });
    connect(socket, &QTcpSocket::errorOccurred, this, [finish](QAbstractSocket::SocketError) { finish(false); });
    connect(socket, &QTcpSocket::connected, this, [socket, host, port] {
        QUrl url;
        url.setScheme("rtsp");
        url.setHost(host);
        url.setPort(port);
        url.setPath("/");
        socket->write("DESCRIBE " + url.toEncoded() + " RTSP/1.0\r\nCSeq: 1\r\nAccept: application/sdp\r\n\r\n");
    });
    connect(socket, &QTcpSocket::readyRead, this, [socket, finish] {
        const auto data = socket->peek(16385);
        const int end = data.indexOf("\r\n\r\n");
        if (data.size() > 16384)
            return finish(false);
        if (end < 0)
            return;
        if (!data.startsWith("RTSP/1.0 "))
            return finish(false);
        const auto headers = data.left(end).toLower();
        if (data.mid(9, 3) == "401")
            return finish(headers.contains("\r\nwww-authenticate:"));
        if (data.mid(9, 3) != "200")
            return finish(false);
        const auto sdp = data.mid(end + 4);
        if (sdp.startsWith("m=video ") || sdp.contains("\nm=video "))
            finish(true);
    });
    timeout->start(1800);
    socket->connectToHost(host, quint16(port));
}

void HttpFingerprint::checkOnvif(const QString &host, int port)
{
    ++pending_;
    const int generation = generation_;
    auto *client = new OnvifClient(this);
    client->setTarget(host, port, {}, {});
    client->call(client->deviceServiceUrl(),
                 QStringLiteral("<GetServices xmlns=\"http://www.onvif.org/ver10/device/wsdl\"><IncludeCapability>false</IncludeCapability></GetServices>"),
                 false, [this, client, host, generation](bool ok, const QByteArray &xml, const QString &) {
        client->deleteLater();
        if (generation != generation_)
            return;
        const bool media = ok && xml.contains("GetServicesResponse") &&
                           (xml.contains("www.onvif.org/ver10/media/wsdl") || xml.contains("www.onvif.org/ver20/media/wsdl"));
        --pending_;
        emit identified(host, media ? QStringLiteral("onvif") : QString(), QString());
    }, {}, {}, 1800);
}

void HttpFingerprint::step(const QString &host, int port, int stage)
{
    // 3 — поток MJPEG старых камер (TRENDnet TV-IP и подобные); 4 — заведомо несуществующий адрес: если и он
    // требует пароль, то 401 на шаге 3 ничего не значит (так отвечают многие роутеры)
    static const char *paths[] = {"/cgi-bin/magicBox.cgi?action=getDeviceType", "/ISAPI/System/deviceInfo", "/",
                                  "/cgi/mjpg/mjpg.cgi", "/dnocam-no-such-page.cgi"};
    if (stage >= 5) {
        --pending_;
        emit identified(host, QString(), QString());
        return;
    }
    QNetworkRequest req(QUrl(QString("http://%1:%2%3").arg(host).arg(port).arg(paths[stage])));
    req.setTransferTimeout(2500);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    req.setMaximumRedirectsAllowed(3);
    auto *nam = new QNetworkAccessManager(this); // без общих кэшей авторизации
    const int generation = generation_;
    QNetworkReply *r = nam->get(req);
    // Поток MJPEG не кончается: заголовков достаточно
    connect(r, &QNetworkReply::metaDataChanged, r, [r] {
        if (r->rawHeader("Content-Type").toLower().startsWith("multipart/")) {
            r->setProperty("code", r->attribute(QNetworkRequest::HttpStatusCodeAttribute)); // после abort() может пропасть
            r->setProperty("multipart", true);
            r->abort();
        }
    });
    connect(r, &QNetworkReply::finished, this, [=] {
        const bool multipart = r->property("multipart").toBool();
        const int code = multipart ? r->property("code").toInt() : r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray body = r->read(64 * 1024);
        const QString realm = QString::fromLatin1(r->rawHeader("WWW-Authenticate"));
        const QString server = QString::fromLatin1(r->rawHeader("Server"));
        const QString url = r->url().toString();
        r->deleteLater();
        nam->deleteLater();
        if (generation != generation_)
            return;
        QString vendor, model;
        if (stage == 0) {
            // Dahua: 401 с realm «Login to <серийный>» либо type=<модель> без пароля
            if ((code == 401 && realm.contains("Login to")) || body.startsWith("type=")) {
                vendor = "dahua";
                if (body.startsWith("type="))
                    model = QString::fromUtf8(body.mid(5)).trimmed();
            }
        } else if (stage == 1) {
            if (code == 200 && body.contains("<DeviceInfo")) {
                vendor = "hikvision";
                model = xmlText(body, "model");
            } else if (code == 401 && (realm.contains("DS-") || realm.contains("Hik") || realm.contains("IP Camera") ||
                                       realm.contains("DVR") || realm.contains("NVR"))) {
                vendor = "hikvision";
            }
        } else if (stage == 2) {
            if (code > 0)
                vendor = vendorByText((server + " " + realm + " " + QString::fromUtf8(body)).toLower(), url);
            if (vendor == "trendnet") {
                const QRegularExpressionMatch m = QRegularExpression("TV-IP\\w+").match(realm + " " + QString::fromUtf8(body));
                if (m.hasMatch())
                    model = m.captured(0);
            }
        } else if (stage == 3) {
            if (code == 200 && multipart) {
                vendor = "trendnet";
            } else if (code != 401) { // 404 и прочее — не камера MJPEG
                --pending_;
                emit identified(host, QString(), QString());
                return;
            }
        } else if (stage == 4) {
            if (code == 404) // пароль спрашивает только адрес потока — это камера
                vendor = "trendnet";
            else {
                --pending_;
                emit identified(host, QString(), QString());
                return;
            }
        }
        if (!vendor.isEmpty()) {
            --pending_;
            emit identified(host, vendor, model);
            return;
        }
        if (code == 0 && stage == 0) { // HTTP не отвечает — дальше пробовать бессмысленно
            --pending_;
            emit identified(host, QString(), QString());
            return;
        }
        step(host, port, stage + 1);
    });
}
