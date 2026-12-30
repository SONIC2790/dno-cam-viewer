#include "Onvif.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QNetworkAccessManager>
#include <QNetworkInterface>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRandomGenerator>
#include <QSet>
#include <QTimer>
#include <QUrl>
#include <QUuid>
#include <QXmlStreamReader>

#include <algorithm>
#include <map>

namespace {

// Текст первого элемента с данным локальным именем
QString firstText(const QByteArray &xml, const QString &localName)
{
    QXmlStreamReader r(xml);
    while (!r.atEnd()) {
        if (r.readNext() == QXmlStreamReader::StartElement && r.name() == localName)
            return r.readElementText(QXmlStreamReader::IncludeChildElements).trimmed();
    }
    return QString();
}

QString faultText(const QByteArray &xml)
{
    QString t = firstText(xml, "Text");
    if (t.isEmpty())
        t = firstText(xml, "Reason");
    if (t.isEmpty())
        t = firstText(xml, "faultstring");
    return t;
}

// Время устройства (UTC) из ответа GetSystemDateAndTime
QDateTime deviceUtc(const QByteArray &xml)
{
    QXmlStreamReader r(xml);
    bool inUtc = false;
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    while (!r.atEnd()) {
        r.readNext();
        if (r.isStartElement()) {
            const auto n = r.name();
            if (n == QLatin1String("UTCDateTime"))
                inUtc = true;
            else if (inUtc && n == QLatin1String("Year")) y = r.readElementText().toInt();
            else if (inUtc && n == QLatin1String("Month")) mo = r.readElementText().toInt();
            else if (inUtc && n == QLatin1String("Day")) d = r.readElementText().toInt();
            else if (inUtc && n == QLatin1String("Hour")) h = r.readElementText().toInt();
            else if (inUtc && n == QLatin1String("Minute")) mi = r.readElementText().toInt();
            else if (inUtc && n == QLatin1String("Second")) s = r.readElementText().toInt();
        } else if (r.isEndElement() && r.name() == QLatin1String("UTCDateTime")) {
            inUtc = false;
        }
    }
    return QDateTime(QDate(y, mo, d), QTime(h, mi, s), Qt::UTC);
}

} // namespace

// =================== OnvifClient ===================

OnvifClient::OnvifClient(QObject *parent) : QObject(parent), nam_(new QNetworkAccessManager(this)) {}

QString OnvifClient::envelope(const QString &body, bool auth, const QString &action, const QString &to) const
{
    QString header;
    QString addressing;
    if (!action.isEmpty())
        addressing = QString("<wsa:Action>%1</wsa:Action><wsa:To>%2</wsa:To>").arg(action.toHtmlEscaped(), to.toHtmlEscaped());
    if (auth && !user_.isEmpty()) {
        QByteArray nonce(16, 0);
        for (auto &c : nonce)
            c = char(QRandomGenerator::global()->bounded(256));
        const QString created = QDateTime::currentDateTimeUtc().addSecs(clockOffset_).toString("yyyy-MM-ddTHH:mm:ssZ");
        const QByteArray digest =
            QCryptographicHash::hash(nonce + created.toUtf8() + pass_.toUtf8(), QCryptographicHash::Sha1).toBase64();
        header = QString(
                     "<s:Header><Security s:mustUnderstand=\"1\" "
                     "xmlns=\"http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-secext-1.0.xsd\">"
                     "<UsernameToken><Username>%1</Username>"
                     "<Password Type=\"http://docs.oasis-open.org/wss/2004/01/"
                     "oasis-200401-wss-username-token-profile-1.0#PasswordDigest\">%2</Password>"
                     "<Nonce EncodingType=\"http://docs.oasis-open.org/wss/2004/01/"
                     "oasis-200401-wss-soap-message-security-1.0#Base64Binary\">%3</Nonce>"
                     "<Created xmlns=\"http://docs.oasis-open.org/wss/2004/01/"
                     "oasis-200401-wss-wssecurity-utility-1.0.xsd\">%4</Created>"
                     "</UsernameToken></Security>%5</s:Header>")
                     .arg(user_.toHtmlEscaped(), QString::fromLatin1(digest),
                          QString::fromLatin1(nonce.toBase64()), created, addressing);
    } else if (!addressing.isEmpty()) {
        header = "<s:Header>" + addressing + "</s:Header>";
    }
    return QString("<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                   "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" "
                   "xmlns:wsa=\"http://www.w3.org/2005/08/addressing\">%1<s:Body>%2</s:Body></s:Envelope>")
        .arg(header, body);
}

// Устройство за NAT часто сообщает свой внутренний адрес — подменяем на тот, по которому подключались.
QString OnvifClient::fixHost(const QString &url) const
{
    QUrl u(url);
    if (!u.isValid() || u.host().isEmpty())
        return url;
    u.setHost(host_);
    return u.toString();
}

void OnvifClient::post(const QString &url, const QString &body, bool auth,
                       std::function<void(const QByteArray &)> ok)
{
    QNetworkRequest req{QUrl(url)};
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/soap+xml; charset=utf-8");
    req.setTransferTimeout(8000);
    QNetworkReply *rep = nam_->post(req, envelope(body, auth).toUtf8());
    connect(rep, &QNetworkReply::finished, this, [this, rep, ok] {
        rep->deleteLater();
        if (done_)
            return;
        const QByteArray data = rep->readAll();
        const int http = rep->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (rep->error() != QNetworkReply::NoError && data.isEmpty()) {
            fail(tr("Нет ответа ONVIF (%1)").arg(rep->errorString()));
            return;
        }
        if (http >= 400 || data.contains("Fault>")) {
            const QString f = faultText(data);
            if (http == 401 || f.contains("auth", Qt::CaseInsensitive) || f.contains("Sender", Qt::CaseInsensitive))
                fail(tr("ONVIF: неверный логин/пароль или пользователь ONVIF не создан (%1)").arg(f));
            else
                fail(tr("ONVIF: ошибка %1 %2").arg(http).arg(f));
            return;
        }
        ok(data);
    });
}

void OnvifClient::setTarget(const QString &host, int httpPort, const QString &user, const QString &password)
{
    host_ = host;
    port_ = httpPort;
    user_ = user;
    pass_ = password;
    deviceUrl_ = QString("http://%1:%2/onvif/device_service").arg(host).arg(httpPort);
}

QString OnvifClient::fixedUrl(const QString &url) const
{
    QUrl u(fixHost(url));
    if (u.isValid() && !u.host().isEmpty())
        u.setPort(port_);
    return u.toString();
}

void OnvifClient::call(const QString &url, const QString &body, bool auth,
                       std::function<void(bool, const QByteArray &, const QString &)> cb, const QString &action,
                       const QString &to, int timeoutMs)
{
    QNetworkRequest req{QUrl(url)};
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/soap+xml; charset=utf-8");
    req.setTransferTimeout(timeoutMs);
    QNetworkReply *rep = nam_->post(req, envelope(body, auth, action, to.isEmpty() ? url : to).toUtf8());
    connect(rep, &QNetworkReply::finished, this, [rep, cb] {
        rep->deleteLater();
        const QByteArray data = rep->readAll();
        const int http = rep->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (rep->error() != QNetworkReply::NoError && data.isEmpty()) {
            cb(false, data, rep->errorString());
            return;
        }
        if (http >= 400 || data.contains("Fault>")) {
            const QString f = faultText(data);
            cb(false, data, http == 401 ? tr("неверный логин/пароль") : (f.isEmpty() ? QString("HTTP %1").arg(http) : f));
            return;
        }
        cb(true, data, QString());
    });
}

void OnvifClient::syncClock(std::function<void(const QByteArray &)> done)
{
    call(deviceUrl_, "<GetSystemDateAndTime xmlns=\"http://www.onvif.org/ver10/device/wsdl\"/>", false,
         [this, done](bool ok, const QByteArray &xml, const QString &) {
             const QDateTime dev = ok ? deviceUtc(xml) : QDateTime();
             if (dev.isValid())
                 clockOffset_ = QDateTime::currentDateTimeUtc().secsTo(dev);
             done(ok ? xml : QByteArray());
         });
}

void OnvifClient::fail(const QString &err)
{
    if (done_)
        return;
    done_ = true;
    res_.ok = false;
    res_.error = err;
    emit finished(res_);
}

void OnvifClient::query(const QString &host, int httpPort, const QString &user, const QString &password)
{
    host_ = host;
    port_ = httpPort;
    user_ = user;
    pass_ = password;
    deviceUrl_ = QString("http://%1:%2/onvif/device_service").arg(host).arg(httpPort);
    res_ = OnvifResult();
    done_ = false;
    profiles_.clear();

    // 1. Время устройства (без авторизации) — чтобы подпись не отвергли из-за расхождения часов
    post(deviceUrl_, "<GetSystemDateAndTime xmlns=\"http://www.onvif.org/ver10/device/wsdl\"/>", false,
         [this](const QByteArray &xml) {
             QXmlStreamReader r(xml);
             bool inUtc = false;
             int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
             while (!r.atEnd()) {
                 r.readNext();
                 if (r.isStartElement()) {
                     const auto n = r.name();
                     if (n == QLatin1String("UTCDateTime"))
                         inUtc = true;
                     else if (inUtc && n == QLatin1String("Year")) y = r.readElementText().toInt();
                     else if (inUtc && n == QLatin1String("Month")) mo = r.readElementText().toInt();
                     else if (inUtc && n == QLatin1String("Day")) d = r.readElementText().toInt();
                     else if (inUtc && n == QLatin1String("Hour")) h = r.readElementText().toInt();
                     else if (inUtc && n == QLatin1String("Minute")) mi = r.readElementText().toInt();
                     else if (inUtc && n == QLatin1String("Second")) s = r.readElementText().toInt();
                 } else if (r.isEndElement() && r.name() == QLatin1String("UTCDateTime")) {
                     inUtc = false;
                 }
             }
             const QDateTime dev(QDate(y, mo, d), QTime(h, mi, s), Qt::UTC);
             if (dev.isValid())
                 clockOffset_ = QDateTime::currentDateTimeUtc().secsTo(dev);

             // 2. Сведения об устройстве
             post(deviceUrl_, "<GetDeviceInformation xmlns=\"http://www.onvif.org/ver10/device/wsdl\"/>", true,
                  [this](const QByteArray &xml) {
                      res_.manufacturer = firstText(xml, "Manufacturer");
                      res_.model = firstText(xml, "Model");
                      res_.firmware = firstText(xml, "FirmwareVersion");
                      res_.serial = firstText(xml, "SerialNumber");
                      // 3. Адрес медиа-сервиса
                      post(deviceUrl_,
                           "<GetCapabilities xmlns=\"http://www.onvif.org/ver10/device/wsdl\">"
                           "<Category>Media</Category></GetCapabilities>",
                           true, [this](const QByteArray &xml) {
                               QXmlStreamReader r(xml);
                               while (!r.atEnd()) {
                                   r.readNext();
                                   if (r.isStartElement() && r.name() == QLatin1String("Media")) {
                                       while (!r.atEnd()) {
                                           r.readNext();
                                           if (r.isStartElement() && r.name() == QLatin1String("XAddr")) {
                                               mediaUrl_ = r.readElementText().trimmed();
                                               break;
                                           }
                                       }
                                       break;
                                   }
                               }
                               mediaUrl_ = mediaUrl_.isEmpty()
                                               ? QString("http://%1:%2/onvif/media_service").arg(host_).arg(port_)
                                               : fixHost(mediaUrl_);
                               QUrl mu(mediaUrl_);
                               mu.setPort(port_);
                               mediaUrl_ = mu.toString();
                               step3Profiles();
                           });
                  });
         });
}

void OnvifClient::step3Profiles()
{
    post(mediaUrl_, "<GetProfiles xmlns=\"http://www.onvif.org/ver10/media/wsdl\"/>", true,
         [this](const QByteArray &xml) {
             QXmlStreamReader r(xml);
             Profile cur;
             bool inProfile = false, inEncoder = false;
             int depth = 0, profileDepth = 0;
             while (!r.atEnd()) {
                 r.readNext();
                 if (r.isStartElement()) {
                     ++depth;
                     const auto n = r.name();
                     if (n == QLatin1String("Profiles")) {
                         inProfile = true;
                         profileDepth = depth;
                         cur = Profile();
                         cur.token = r.attributes().value("token").toString();
                     } else if (inProfile && n == QLatin1String("SourceToken") && cur.source.isEmpty()) {
                         cur.source = r.readElementText().trimmed();
                         --depth;
                     } else if (inProfile && n == QLatin1String("VideoEncoderConfiguration")) {
                         inEncoder = true;
                     } else if (inProfile && inEncoder && n == QLatin1String("Width") && !cur.width) {
                         cur.width = r.readElementText().toInt();
                         --depth;
                     } else if (inProfile && inEncoder && n == QLatin1String("Height") && !cur.height) {
                         cur.height = r.readElementText().toInt();
                         --depth;
                     }
                 } else if (r.isEndElement()) {
                     const auto n = r.name();
                     if (n == QLatin1String("VideoEncoderConfiguration"))
                         inEncoder = false;
                     if (inProfile && n == QLatin1String("Profiles") && depth == profileDepth) {
                         inProfile = false;
                         if (!cur.token.isEmpty() && cur.width > 0) // профили без видеокодера пропускаем
                             profiles_.push_back(cur);
                     }
                     --depth;
                 }
             }
             if (profiles_.isEmpty()) {
                 fail(tr("ONVIF: у устройства нет видеопрофилей"));
                 return;
             }
             step4Uris(0);
         });
}

void OnvifClient::step4Uris(int i)
{
    if (i >= profiles_.size()) {
        finish();
        return;
    }
    const QString body =
        QString("<GetStreamUri xmlns=\"http://www.onvif.org/ver10/media/wsdl\"><StreamSetup>"
                "<Stream xmlns=\"http://www.onvif.org/ver10/schema\">RTP-Unicast</Stream>"
                "<Transport xmlns=\"http://www.onvif.org/ver10/schema\"><Protocol>RTSP</Protocol></Transport>"
                "</StreamSetup><ProfileToken>%1</ProfileToken></GetStreamUri>")
            .arg(profiles_[i].token.toHtmlEscaped());
    post(mediaUrl_, body, true, [this, i](const QByteArray &xml) {
        QString uri = firstText(xml, "Uri");
        profiles_[i].uri = uri.isEmpty() ? QString() : fixHost(uri);
        step4Uris(i + 1);
    });
}

void OnvifClient::finish()
{
    // Группируем профили по видеовходу; в каждом: самый большой — основной, следующий — дополнительный
    QVector<QString> order;
    std::map<QString, QVector<Profile>> bySource;
    for (const auto &p : profiles_) {
        if (p.uri.isEmpty())
            continue;
        const QString src = p.source.isEmpty() ? p.token : p.source;
        if (!bySource.count(src))
            order.push_back(src);
        bySource[src].push_back(p);
    }
    for (const auto &src : order) {
        auto list = bySource[src];
        std::stable_sort(list.begin(), list.end(),
                         [](const Profile &a, const Profile &b) { return a.width * a.height > b.width * b.height; });
        StreamUris s;
        s.main = list[0].uri;
        s.sourceToken = list[0].source;
        if (list.size() > 1 && list[1].uri != list[0].uri)
            s.sub = list[1].uri;
        res_.channels.push_back(s);
    }
    if (res_.channels.isEmpty()) {
        fail(tr("ONVIF: не удалось получить адреса потоков"));
        return;
    }
    done_ = true;
    res_.ok = true;
    emit finished(res_);
}

// =================== OnvifDiscovery ===================

OnvifDiscovery::OnvifDiscovery(QObject *parent) : QObject(parent) {}

void OnvifDiscovery::start(int timeoutMs)
{
    const QByteArray probe =
        QString("<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                "<e:Envelope xmlns:e=\"http://www.w3.org/2003/05/soap-envelope\" "
                "xmlns:w=\"http://schemas.xmlsoap.org/ws/2004/08/addressing\" "
                "xmlns:d=\"http://schemas.xmlsoap.org/ws/2005/04/discovery\" "
                "xmlns:dn=\"http://www.onvif.org/ver10/network/wsdl\">"
                "<e:Header><w:MessageID>uuid:%1</w:MessageID>"
                "<w:To e:mustUnderstand=\"true\">urn:schemas-xmlsoap-org:ws:2005:04:discovery</w:To>"
                "<w:Action e:mustUnderstand=\"true\">http://schemas.xmlsoap.org/ws/2005/04/discovery/Probe</w:Action>"
                "</e:Header><e:Body><d:Probe><d:Types>dn:NetworkVideoTransmitter</d:Types></d:Probe></e:Body>"
                "</e:Envelope>")
            .arg(QUuid::createUuid().toString(QUuid::WithoutBraces))
            .toUtf8();

    // Отправляем с каждого сетевого интерфейса — иначе уйдёт только в сеть «по умолчанию»
    for (const QNetworkInterface &iface : QNetworkInterface::allInterfaces()) {
        if (!(iface.flags() & QNetworkInterface::IsUp) || (iface.flags() & QNetworkInterface::IsLoopBack))
            continue;
        for (const QNetworkAddressEntry &e : iface.addressEntries()) {
            if (e.ip().protocol() != QAbstractSocket::IPv4Protocol)
                continue;
            auto *s = new QUdpSocket(this);
            if (!s->bind(e.ip(), 0)) {
                s->deleteLater();
                continue;
            }
            s->setMulticastInterface(iface);
            connect(s, &QUdpSocket::readyRead, this, [this, s] { readPending(s); });
            s->writeDatagram(probe, QHostAddress("239.255.255.250"), 3702);
            sockets_.push_back(s);
        }
    }
    QTimer::singleShot(timeoutMs, this, [this] {
        for (auto *s : sockets_)
            s->deleteLater();
        sockets_.clear();
        emit finished();
    });
}

void OnvifDiscovery::readPending(QUdpSocket *s)
{
    while (s->hasPendingDatagrams()) {
        QByteArray data(int(s->pendingDatagramSize()), 0);
        QHostAddress from;
        s->readDatagram(data.data(), data.size(), &from);
        const QString xaddrs = firstText(data, "XAddrs");
        const QString scopes = firstText(data, "Scopes");
        const QString types = firstText(data, "Types");
        if (xaddrs.isEmpty() || (!types.contains("NetworkVideoTransmitter") && !types.contains("NetworkVideoStorage") &&
                                 !scopes.contains("onvif://www.onvif.org/type/video_encoder", Qt::CaseInsensitive) &&
                                 !scopes.contains("onvif://www.onvif.org/Profile/Streaming", Qt::CaseInsensitive)))
            continue;
        QString host = QHostAddress(from.toIPv4Address()).toString();
        int port = 80;
        for (const QString &x : xaddrs.split(' ', Qt::SkipEmptyParts)) {
            QUrl u(x);
            if (u.host() == host || xaddrs.split(' ').size() == 1) {
                port = u.port(80);
                break;
            }
        }
        if (seen_.contains(host))
            continue;
        seen_.insert(host);
        QString name, hardware;
        for (const QString &sc : scopes.split(' ', Qt::SkipEmptyParts)) {
            if (sc.contains("/name/"))
                name = QUrl::fromPercentEncoding(sc.section("/name/", 1).toUtf8());
            else if (sc.contains("/hardware/"))
                hardware = QUrl::fromPercentEncoding(sc.section("/hardware/", 1).toUtf8());
        }
        emit found(host, port, name, hardware);
    }
}
