#include "EventListener.h"
#include "ServerConfig.h"
#include "../Onvif.h"

#include <QAuthenticator>
#include <QDateTime>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QUrl>

namespace {
constexpr int kRetryMs = 30000;
constexpr int kAuthRetryMs = 10 * 60 * 1000;
constexpr int kSilenceMs = 90000; // нет данных (и пульса) — переподключение

QString tagText(const QByteArray &xml, const char *tag)
{
    const QRegularExpression re(QString("<(?:[A-Za-z0-9_]+:)?%1[^>]*>([^<]*)<").arg(tag));
    const auto m = re.match(QString::fromUtf8(xml));
    return m.hasMatch() ? m.captured(1).trimmed() : QString();
}
} // namespace

QString EventListener::keyOf(const ServerCam &c)
{
    return c.vendor + "|" + c.host + "|" + QString::number(c.httpPort) + "|" + c.user;
}

EventListener::Target EventListener::targetOf(const ServerCam &c)
{
    Target t;
    t.vendor = c.vendor;
    t.host = c.host;
    t.httpPort = c.httpPort;
    t.user = c.user;
    t.password = c.password;
    return t;
}

EventListener::EventListener(const Target &t, QObject *parent) : QObject(parent), t_(t)
{
    if (t.vendor == "dahua")
        kind_ = Kind::Dahua;
    else if (t.vendor == "hikvision" || t.vendor == "hikvision_old")
        kind_ = Kind::Hik;
    else
        kind_ = Kind::Onvif;
    retry_.setSingleShot(true);
    connect(&retry_, &QTimer::timeout, this, &EventListener::start);
    watchdog_.setInterval(5000);
    connect(&watchdog_, &QTimer::timeout, this, [this] {
        if (kind_ == Kind::Onvif) {
            if (!pullUrl_.isEmpty() && QDateTime::currentMSecsSinceEpoch() - lastRenewMs_ > 60000)
                onvifRenew();
            return;
        }
        if (rep_ && rep_->property("lastData").toLongLong() + kSilenceMs < QDateTime::currentMSecsSinceEpoch()) {
            RecLog::write(QString("События %1: нет данных, переподключение").arg(t_.host));
            rep_->abort();
        }
    });
    watchdog_.start();
    QTimer::singleShot(500, this, &EventListener::start);
}

EventListener::~EventListener()
{
    stopped_ = true;
    if (rep_)
        rep_->abort();
    if (kind_ == Kind::Onvif && onvif_ && !pullUrl_.isEmpty()) // вежливо закрыть подписку (ответ не ждём)
        onvif_->call(pullUrl_, "<Unsubscribe xmlns=\"http://docs.oasis-open.org/wsn/b-2\"/>", true,
                     [](bool, const QByteArray &, const QString &) {},
                     "http://docs.oasis-open.org/wsn/bw-2/SubscriptionManager/UnsubscribeRequest", pullTo_, 2000);
}

QString EventListener::kindName() const
{
    switch (kind_) {
    case Kind::Dahua:
        return "Dahua";
    case Kind::Hik:
        return "Hikvision";
    default:
        return "ONVIF";
    }
}

void EventListener::retry(int ms, const QString &error)
{
    if (stopped_)
        return;
    if (error != error_ && !error.isEmpty())
        RecLog::write(QString("События %1 (%2): %3").arg(t_.host, kindName(), error));
    error_ = error;
    pullUrl_.clear();
    retry_.start(ms);
}

void EventListener::start()
{
    if (stopped_)
        return;
    ++gen_;
    switch (kind_) {
    case Kind::Dahua:
        startStream("/cgi-bin/eventManager.cgi?action=attach&codes=%5BVideoMotion,AlarmLocal,CrossLineDetection,"
                    "CrossRegionDetection,SmartMotionHuman,SmartMotionVehicle%5D&heartbeat=5");
        break;
    case Kind::Hik:
        startStream("/ISAPI/Event/notification/alertStream");
        break;
    case Kind::Onvif:
        if (!onvif_)
            onvif_ = new OnvifClient(this);
        onvif_->setTarget(t_.host, t_.httpPort, t_.user, t_.password);
        onvif_->syncClock([this, g = gen_](const QByteArray &) {
            if (g == gen_)
                onvifCaps();
        });
        break;
    }
}

// ---------------- Dahua / Hikvision: длинный HTTP-ответ ----------------

void EventListener::startStream(const QString &path)
{
    // Свой менеджер на каждое подключение: Dahua не принимает повторно использованный nonce Digest
    if (nam_)
        nam_->deleteLater();
    nam_ = new QNetworkAccessManager(this);
    const QString user = t_.user, pass = t_.password;
    connect(nam_, &QNetworkAccessManager::authenticationRequired, this, [user, pass](QNetworkReply *r, QAuthenticator *a) {
        if (r->property("authTried").toBool())
            return; // неверный пароль — не повторяем
        r->setProperty("authTried", true);
        a->setUser(user);
        a->setPassword(pass);
    });
    QNetworkRequest req(QUrl(QString("http://%1:%2%3").arg(t_.host).arg(t_.httpPort).arg(path)));
    req.setTransferTimeout(0);
    buf_.clear();
    rep_ = nam_->get(req);
    rep_->setProperty("lastData", QDateTime::currentMSecsSinceEpoch());
    QNetworkReply *rep = rep_;
    connect(rep, &QNetworkReply::readyRead, this, &EventListener::onData);
    connect(rep, &QNetworkReply::finished, this, [this, rep] {
        rep->deleteLater();
        if (stopped_)
            return;
        const int http = rep->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (http == 401 || rep->error() == QNetworkReply::AuthenticationRequiredError)
            retry(kAuthRetryMs, tr("неверный логин или пароль (повтор через 10 минут)"));
        else if (http == 404 || http == 501)
            retry(kAuthRetryMs, tr("устройство не поддерживает поток событий (HTTP %1)").arg(http));
        else
            retry(kRetryMs, rep->error() != QNetworkReply::NoError ? rep->errorString() : tr("поток событий закрыт"));
    });
}

void EventListener::onData()
{
    if (!rep_)
        return;
    rep_->setProperty("lastData", QDateTime::currentMSecsSinceEpoch());
    buf_ += rep_->readAll();
    if (!error_.isEmpty()) {
        RecLog::write(QString("События %1 (%2): подключено").arg(t_.host, kindName()));
        error_.clear();
    }
    if (kind_ == Kind::Dahua)
        parseDahua();
    else
        parseHik();
    if (buf_.size() > 1024 * 1024)
        buf_.clear();
}

void EventListener::parseDahua()
{
    int nl;
    while ((nl = buf_.indexOf('\n')) >= 0) {
        const QByteArray line = buf_.left(nl).trimmed();
        buf_.remove(0, nl + 1);
        if (!line.startsWith("Code="))
            continue;
        QString code, action;
        int index = -1;
        for (const QByteArray &part : line.split(';')) {
            const int eq = part.indexOf('=');
            if (eq < 0)
                continue;
            const QByteArray k = part.left(eq), v = part.mid(eq + 1);
            if (k == "Code")
                code = QString::fromLatin1(v);
            else if (k == "action")
                action = QString::fromLatin1(v);
            else if (k == "index")
                index = v.toInt();
        }
        if (code.isEmpty() || action.isEmpty())
            continue;
        const char kind = code == "AlarmLocal" || code.startsWith("Cross") ? 'a' : 'm';
        const int ch = index >= 0 ? index + 1 : 0;
        if (action == "Start")
            emit event(ch, kind, true, false);
        else if (action == "Stop")
            emit event(ch, kind, false, false);
        else if (action == "Pulse")
            emit event(ch, kind, true, true);
    }
}

void EventListener::parseHik()
{
    for (;;) {
        const int end = buf_.indexOf("</EventNotificationAlert>");
        if (end < 0)
            return;
        const int begin = buf_.lastIndexOf("<EventNotificationAlert", end);
        const QByteArray xml = begin >= 0 ? buf_.mid(begin, end - begin) : QByteArray();
        buf_.remove(0, end + 25);
        if (xml.isEmpty())
            continue;
        const QString type = tagText(xml, "eventType").toLower();
        const QString state = tagText(xml, "eventState").toLower();
        if (type.isEmpty() || type == "videoloss")
            continue;
        int ch = tagText(xml, "dynChannelID").toInt();
        if (ch <= 0) {
            ch = tagText(xml, "channelID").toInt();
            if (ch > 32)
                ch -= 32; // старые NVR: IP-каналы с 33
        }
        char kind;
        if (type == "vmd" || type.contains("motion"))
            kind = 'm';
        else if (type == "io" || type.contains("detection") || type.startsWith("region") || type.contains("alarm"))
            kind = 'a';
        else
            continue;
        if (state == "active")
            emit event(ch, kind, true, true); // Hikvision повторяет «active» раз в секунду, пока событие идёт
        else if (state == "inactive")
            emit event(ch, kind, false, false);
    }
}

// ---------------- ONVIF PullPoint ----------------

void EventListener::onvifCaps()
{
    onvif_->call(onvif_->deviceServiceUrl(),
                 "<GetCapabilities xmlns=\"http://www.onvif.org/ver10/device/wsdl\"><Category>Events</Category></GetCapabilities>",
                 true, [this, g = gen_](bool ok, const QByteArray &xml, const QString &err) {
                     if (g != gen_ || stopped_)
                         return;
                     if (!ok) {
                         retry(err.contains("логин") ? kAuthRetryMs : kRetryMs, tr("ONVIF: %1").arg(err));
                         return;
                     }
                     const QString s = QString::fromUtf8(xml);
                     const int ev = s.indexOf(QRegularExpression("<(?:[A-Za-z0-9_]+:)?Events>"));
                     const QString addr = ev >= 0 ? tagText(s.mid(ev).toUtf8(), "XAddr") : QString();
                     if (addr.isEmpty()) {
                         retry(kAuthRetryMs, tr("ONVIF: устройство не поддерживает события"));
                         return;
                     }
                     eventsUrl_ = onvif_->fixedUrl(addr);
                     onvifSubscribe();
                 });
}

void EventListener::onvifSubscribe()
{
    onvif_->call(eventsUrl_,
                 "<CreatePullPointSubscription xmlns=\"http://www.onvif.org/ver10/events/wsdl\">"
                 "<InitialTerminationTime>PT120S</InitialTerminationTime></CreatePullPointSubscription>",
                 true, [this, g = gen_](bool ok, const QByteArray &xml, const QString &err) {
                     if (g != gen_ || stopped_)
                         return;
                     const QString addr = ok ? tagText(xml, "Address") : QString();
                     if (addr.isEmpty()) {
                         retry(kRetryMs, tr("ONVIF: подписка на события не создана (%1)").arg(err));
                         return;
                     }
                     pullTo_ = addr;
                     pullUrl_ = onvif_->fixedUrl(addr);
                     lastRenewMs_ = QDateTime::currentMSecsSinceEpoch();
                     if (!error_.isEmpty())
                         RecLog::write(QString("События %1 (ONVIF): подключено").arg(t_.host));
                     error_.clear();
                     onvifPull();
                 },
                 "http://www.onvif.org/ver10/events/wsdl/EventPortType/CreatePullPointSubscriptionRequest", eventsUrl_);
}

void EventListener::onvifPull()
{
    if (pullUrl_.isEmpty() || stopped_)
        return;
    onvif_->call(pullUrl_,
                 "<PullMessages xmlns=\"http://www.onvif.org/ver10/events/wsdl\"><Timeout>PT5S</Timeout>"
                 "<MessageLimit>32</MessageLimit></PullMessages>",
                 true, [this, g = gen_](bool ok, const QByteArray &xml, const QString &err) {
                     if (g != gen_ || stopped_)
                         return;
                     if (!ok) {
                         retry(kRetryMs, tr("ONVIF: %1").arg(err));
                         return;
                     }
                     onvifParse(xml);
                     QTimer::singleShot(50, this, &EventListener::onvifPull);
                 },
                 "http://www.onvif.org/ver10/events/wsdl/PullPointSubscription/PullMessagesRequest", pullTo_, 15000);
}

void EventListener::onvifRenew()
{
    lastRenewMs_ = QDateTime::currentMSecsSinceEpoch();
    onvif_->call(pullUrl_, "<Renew xmlns=\"http://docs.oasis-open.org/wsn/b-2\"><TerminationTime>PT120S</TerminationTime></Renew>",
                 true, [](bool, const QByteArray &, const QString &) {
                     // не все устройства умеют Renew; подписку держат и сами PullMessages
                 },
                 "http://docs.oasis-open.org/wsn/bw-2/SubscriptionManager/RenewRequest", pullTo_);
}

void EventListener::onvifParse(const QByteArray &data)
{
    const QString xml = QString::fromUtf8(data);
    static const QRegularExpression msgRe("<(?:[A-Za-z0-9_]+:)?NotificationMessage>(.*?)</(?:[A-Za-z0-9_]+:)?NotificationMessage>",
                                          QRegularExpression::DotMatchesEverythingOption);
    static const QRegularExpression topicRe("<(?:[A-Za-z0-9_]+:)?Topic[^>]*>([^<]*)<");
    static const QRegularExpression itemRe("<(?:[A-Za-z0-9_]+:)?SimpleItem[^>]*Name=\"([^\"]*)\"[^>]*Value=\"([^\"]*)\"");
    static const QRegularExpression dataRe("<(?:[A-Za-z0-9_]+:)?Data>(.*?)</(?:[A-Za-z0-9_]+:)?Data>",
                                           QRegularExpression::DotMatchesEverythingOption);
    static const QRegularExpression srcRe("<(?:[A-Za-z0-9_]+:)?Source>(.*?)</(?:[A-Za-z0-9_]+:)?Source>",
                                          QRegularExpression::DotMatchesEverythingOption);
    static const QRegularExpression tailNum("(\\d+)$");
    auto it = msgRe.globalMatch(xml);
    while (it.hasNext()) {
        const QString m = it.next().captured(1);
        const QString topic = topicRe.match(m).captured(1);
        char kind;
        if (topic.contains("Motion", Qt::CaseInsensitive))
            kind = 'm';
        else if (topic.contains("DigitalInput", Qt::CaseInsensitive) || topic.contains("LineDetector", Qt::CaseInsensitive) ||
                 topic.contains("FieldDetector", Qt::CaseInsensitive) || topic.contains("Intrusion", Qt::CaseInsensitive))
            kind = 'a';
        else
            continue;
        const QString dataPart = dataRe.match(m).captured(1);
        auto di = itemRe.globalMatch(dataPart);
        QString value;
        while (di.hasNext() && value.isEmpty()) {
            const auto mm = di.next();
            const QString v = mm.captured(2).toLower();
            if (v == "true" || v == "false" || v == "1" || v == "0")
                value = v;
        }
        if (value.isEmpty())
            continue;
        int ch = 0;
        auto si = itemRe.globalMatch(srcRe.match(m).captured(1));
        while (si.hasNext()) {
            const auto mm = si.next();
            if (!mm.captured(1).contains("Source", Qt::CaseInsensitive) && !mm.captured(1).contains("Token", Qt::CaseInsensitive))
                continue;
            const auto num = tailNum.match(mm.captured(2));
            if (num.hasMatch()) {
                const int n = num.captured(1).toInt();
                ch = n == 0 ? 1 : n;
                break;
            }
        }
        emit event(ch, kind, value == "true" || value == "1", false);
    }
}
