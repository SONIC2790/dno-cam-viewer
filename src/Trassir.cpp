#include "Trassir.h"
#include "Echd.h"

extern "C" {
#include <libavformat/avio.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/time.h>
}

#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QObject>
#include <QRegularExpression>
#include <QUrl>
#include <QUrlQuery>

#include <chrono>
#include <mutex>
#include <thread>

namespace {

// ---------------- HTTP(S) через FFmpeg ----------------

struct IoCtx {
    int64_t deadline;
    const std::atomic<bool> *stop;
};

int ioInterrupt(void *p)
{
    auto *c = static_cast<IoCtx *>(p);
    return (c->stop && c->stop->load()) || av_gettime_relative() > c->deadline;
}

bool sleepMs(int ms, const std::atomic<bool> *stop)
{
    for (int w = 0; w < ms; w += 50) {
        if (stop && stop->load())
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return !(stop && stop->load());
}

struct Server {
    QString base; // https://IP:8080
    QString host;
    int videoPort = 555;
    QString user, password;
    bool trustSelfSigned = false; // явное разрешение пользователя в настройках устройства
};

// GET. Сертификат сервера проверяется; самоподписанный (обычный для TRASSIR) принимается,
// только если пользователь сам разрешил это для устройства.
QByteArray httpGet(const Server &s, const QString &url, int timeoutMs, QString *error, const std::atomic<bool> *stop)
{
    IoCtx ctx{av_gettime_relative() + int64_t(timeoutMs) * 1000, stop};
    AVIOInterruptCB cb{ioInterrupt, &ctx};
    AVDictionary *o = nullptr;
    if (url.startsWith("https://"))
        av_dict_set(&o, "tls_verify", s.trustSelfSigned ? "0" : "1", 0);
    av_dict_set(&o, "timeout", QByteArray::number(qint64(timeoutMs) * 1000).constData(), 0);
    av_dict_set(&o, "user_agent", "DNO.CAM Viewer", 0);
    AVIOContext *io = nullptr;
    const QByteArray u = url.toUtf8();
    const int r = avio_open2(&io, u.constData(), AVIO_FLAG_READ, &cb, &o);
    av_dict_free(&o);
    if (r < 0) {
        char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
        av_strerror(r, buf, sizeof(buf));
        if (error)
            *error = QString::fromLocal8Bit(buf);
        return QByteArray();
    }
    QByteArray out;
    unsigned char buf[16384];
    int n;
    while ((n = avio_read(io, buf, sizeof(buf))) > 0 && out.size() < 8 * 1024 * 1024)
        out.append(reinterpret_cast<const char *>(buf), n);
    avio_closep(&io);
    return out;
}

// Ответы SDK — JSON, иногда с комментарием /* … */ в конце
QJsonDocument parseJson(QByteArray data)
{
    static const QRegularExpression comments("/\\*.*?\\*/", QRegularExpression::DotMatchesEverythingOption);
    QString str = QString::fromUtf8(data);
    str.remove(comments);
    return QJsonDocument::fromJson(str.toUtf8());
}

bool okResult(const QJsonObject &o) { return o.value("success").toVariant().toInt() == 1; }

// ---------------- Сессии (sid живёт 15 мин; вход не чаще раза в 5 с) ----------------

struct Session {
    QString sid;
    QStringList guids, names;
    int64_t lastUse = 0;
    int64_t lastLogin = 0;
};

std::mutex g_m;
QHash<QString, Session> g_sessions;

QString key(const Server &s) { return s.base + "|" + s.user; }

QString sdkError(const QJsonObject &o, const QString &fallback)
{
    const QString e = o.value("error_code").toString();
    if (e.contains("password", Qt::CaseInsensitive) || e.contains("user", Qt::CaseInsensitive))
        return QObject::tr("TRASSIR: неверный логин/пароль (нужен пользователь с правом входа с мобильных/веб)");
    return e.isEmpty() ? fallback : QObject::tr("TRASSIR: %1").arg(e);
}

QString connectError(const Server &s, const QString &err)
{
    if (!s.trustSelfSigned && s.base.startsWith("https://"))
        return QObject::tr("TRASSIR SDK недоступен (%1). Если на сервере самоподписанный сертификат — включите "
                           "«Доверять сертификату сервера» в настройках устройства. Также проверьте порт SDK и что SDK включён")
            .arg(err.isEmpty() ? QObject::tr("нет ответа") : err);
    return QObject::tr("TRASSIR SDK недоступен (%1). Проверьте порт SDK и что SDK включён на сервере")
        .arg(err.isEmpty() ? QObject::tr("нет ответа") : err);
}

// Вход (или готовая сессия) и список каналов
bool session(const Server &s, Session *out, QString *error, const std::atomic<bool> *stop, bool forceLogin = false)
{
    const int64_t now = av_gettime_relative();
    int64_t waitUs = 0;
    {
        std::lock_guard<std::mutex> lk(g_m);
        Session &c = g_sessions[key(s)];
        if (!forceLogin && !c.sid.isEmpty() && now - c.lastUse < int64_t(14) * 60 * 1000000) {
            c.lastUse = now;
            *out = c;
            return true;
        }
        waitUs = c.lastLogin + 5500000 - now; // не чаще раза в 5 с (иначе сервер блокирует адрес)
    }
    if (waitUs > 0 && !sleepMs(int(waitUs / 1000), stop))
        return false;
    {
        std::lock_guard<std::mutex> lk(g_m);
        g_sessions[key(s)].lastLogin = av_gettime_relative();
    }
    QString err;
    const QByteArray d = httpGet(s, s.base + "/login?username=" + QUrl::toPercentEncoding(s.user) +
                                        "&password=" + QUrl::toPercentEncoding(s.password),
                                 8000, &err, stop);
    const QJsonObject o = parseJson(d).object();
    if (!okResult(o) || o.value("sid").toString().isEmpty()) {
        *error = d.isEmpty() ? connectError(s, err) : sdkError(o, QObject::tr("TRASSIR: вход не выполнен"));
        return false;
    }
    Session c;
    c.sid = o.value("sid").toString();
    c.lastLogin = av_gettime_relative();
    // Каналы: свои, затем удалённые (порядок — как в списке сервера)
    const QJsonObject ch = parseJson(httpGet(s, s.base + "/channels?sid=" + c.sid, 8000, &err, stop)).object();
    for (const char *arr : {"channels", "remote_channels"})
        for (const auto &v : ch.value(arr).toArray()) {
            const QJsonObject x = v.toObject();
            if (x.value("guid").toString().isEmpty())
                continue;
            c.guids << x.value("guid").toString();
            c.names << x.value("name").toString();
        }
    c.lastUse = av_gettime_relative();
    {
        std::lock_guard<std::mutex> lk(g_m);
        g_sessions[key(s)] = c;
    }
    *out = c;
    return true;
}

// Запрос с sid; устаревшая сессия — один повторный вход
QJsonObject call(const Server &s, const QString &pathWithQuery, QString *error, const std::atomic<bool> *stop)
{
    for (int attempt = 0; attempt < 2; ++attempt) {
        Session c;
        if (!session(s, &c, error, stop, attempt > 0))
            return QJsonObject();
        QString err;
        const QString sep = pathWithQuery.contains('?') ? "&" : "?";
        const QByteArray d = httpGet(s, s.base + pathWithQuery + sep + "sid=" + c.sid, 8000, &err, stop);
        const QJsonObject o = parseJson(d).object();
        if (okResult(o))
            return o;
        const QString e = o.value("error_code").toString();
        if (attempt == 0 && (e.contains("sid", Qt::CaseInsensitive) || e.contains("session", Qt::CaseInsensitive)))
            continue; // сессия истекла
        *error = d.isEmpty() ? connectError(s, err) : sdkError(o, QObject::tr("TRASSIR: ошибка запроса"));
        return QJsonObject();
    }
    return QJsonObject();
}

Server serverOf(const QUrl &u)
{
    Server s;
    const QUrlQuery q(u);
    s.host = u.host();
    s.base = QString("https://%1:%2").arg(u.host()).arg(u.port(8080));
    s.user = u.userName(QUrl::FullyDecoded);
    s.password = u.password(QUrl::FullyDecoded);
    s.videoPort = q.queryItemValue("video").toInt();
    if (s.videoPort <= 0)
        s.videoPort = 555;
    s.trustSelfSigned = q.queryItemValue("trust") == "1";
    return s;
}

Server serverOf(const DeviceInfo &d)
{
    Server s;
    s.host = d.host;
    s.base = QString("https://%1:%2").arg(d.host).arg(d.httpPort);
    s.user = d.user;
    s.password = d.password;
    s.videoPort = d.rtspPort;
    s.trustSelfSigned = d.trustSelfSigned;
    return s;
}

QString guidOf(const Server &s, int channel, QString *error, const std::atomic<bool> *stop)
{
    Session c;
    if (!session(s, &c, error, stop))
        return QString();
    if (channel < 1 || channel > c.guids.size()) {
        *error = QObject::tr("TRASSIR: канала %1 нет на сервере (каналов: %2)").arg(channel).arg(c.guids.size());
        return QString();
    }
    return c.guids[channel - 1];
}

QString pseudo(const DeviceInfo &d, const QString &path, QUrlQuery q)
{
    QUrl u;
    u.setScheme("trassir");
    u.setHost(d.host);
    u.setPort(d.httpPort);
    u.setUserName(d.user);
    u.setPassword(d.password);
    u.setPath(path);
    q.addQueryItem("video", QString::number(d.rtspPort));
    if (d.trustSelfSigned)
        q.addQueryItem("trust", "1");
    u.setQuery(q);
    return u.toString(QUrl::FullyEncoded);
}

} // namespace

namespace Trassir {

bool isServer(const DeviceInfo &d) { return d.vendor == "trassir_server"; }

// echd:// (сервер ЕЦХД, 2-й тип) идёт тем же путём: адрес RTSP запрашивается при подключении
bool isPseudo(const QString &url) { return url.startsWith("trassir://") || Echd::isPseudo(url); }

QString liveUrl(const DeviceInfo &d, int channel, bool mainStream)
{
    QUrlQuery q;
    q.addQueryItem("stream", mainStream ? "main" : "sub");
    return pseudo(d, QString("/live/%1").arg(channel), q);
}

QString archiveUrl(const DeviceInfo &d, int channel, const QDateTime &from, const QDateTime &to)
{
    QUrlQuery q;
    q.addQueryItem("from", QString::number(from.toSecsSinceEpoch()));
    q.addQueryItem("to", QString::number(to.toSecsSinceEpoch()));
    return pseudo(d, QString("/archive/%1").arg(channel), q);
}

Resolved resolve(const QString &pseudoUrl, const std::atomic<bool> *stop, int playbackSpeed)
{
    Resolved r;
    if (Echd::isPseudo(pseudoUrl)) {
        r.rtsp = Echd::resolve(pseudoUrl, &r.error, stop);
        return r;
    }
    const QUrl u(pseudoUrl);
    const Server s = serverOf(u);
    const QStringList parts = u.path().split('/', Qt::SkipEmptyParts); // live|archive, канал
    if (parts.size() != 2) {
        r.error = QObject::tr("TRASSIR: неверный адрес потока");
        return r;
    }
    const bool archive = parts[0] == "archive";
    const int channel = parts[1].toInt();
    const QUrlQuery q(u);
    const QString guid = guidOf(s, channel, &r.error, stop);
    if (guid.isEmpty())
        return r;
    const QString stream = archive ? "archive_main" : (q.queryItemValue("stream") == "sub" ? "sub" : "main");
    const QJsonObject o = call(s, QString("/get_video?channel=%1&container=rtsp&stream=%2").arg(guid, stream), &r.error, stop);
    const QString token = o.value("token").toString();
    if (token.isEmpty()) {
        if (r.error.isEmpty())
            r.error = QObject::tr("TRASSIR: сервер не выдал поток (проверьте права пользователя на канал)");
        return r;
    }
    r.rtsp = QString("rtsp://%1:%2/%3").arg(s.host).arg(s.videoPort).arg(token);
    if (archive) {
        Session c;
        if (session(s, &c, &r.error, stop))
            r.playUrl = QString("%1/archive_command?command=play&start=%2&stop=%3&speed=%6&sid=%4&token=%5")
                            .arg(s.base, q.queryItemValue("from"), q.queryItemValue("to"), c.sid, token, QString::number(playbackSpeed));
        r.trust = s.trustSelfSigned;
    }
    return r;
}

void afterOpen(const Resolved &r, const std::atomic<bool> *stop)
{
    if (r.playUrl.isEmpty())
        return;
    Server s;
    s.trustSelfSigned = r.trust;
    QString err;
    httpGet(s, r.playUrl, 8000, &err, stop);
}

ChannelList channels(const DeviceInfo &d)
{
    ChannelList out;
    const Server s = serverOf(d);
    Session c;
    if (!session(s, &c, &out.error, nullptr, true))
        return out;
    out.names = c.names;
    if (out.names.isEmpty())
        out.error = QObject::tr("TRASSIR: у пользователя нет доступных каналов");
    return out;
}

QVector<QPair<int, int>> decodeTimeline(const QString &hex)
{
    QVector<QPair<int, int>> out;
    int start = -1, sec = 0;
    for (const QChar ch : hex) {
        bool ok = false;
        const int v = QString(ch).toInt(&ok, 16);
        if (!ok)
            continue;
        for (int b = 3; b >= 0; --b, ++sec) {
            const bool on = (v >> b) & 1;
            if (on && start < 0) {
                start = sec;
            } else if (!on && start >= 0) {
                out.push_back({start, sec});
                start = -1;
            }
        }
    }
    if (start >= 0)
        out.push_back({start, std::min(sec, 86400)});
    return out;
}

QVector<QPair<QDateTime, QDateTime>> recordedDay(const DeviceInfo &d, int channel, const QDate &day, QString *error,
                                                 const std::atomic<bool> *stop, const QDate &lastDay)
{
    QVector<QPair<QDateTime, QDateTime>> out;
    const bool calendar = lastDay.isValid() && lastDay > day;
    const Server s = serverOf(d);
    const QString guid = guidOf(s, channel, error, stop);
    if (guid.isEmpty())
        return out;
    // Архивный поток (1 кадр в минуту — почти без трафика): события архива сервер отдаёт только при открытом потоке
    const QJsonObject o = call(s, QString("/get_video?channel=%1&container=mjpeg&stream=archive_main&framerate=60000&quality=10")
                                      .arg(guid),
                               error, stop);
    const QString token = o.value("token").toString();
    if (token.isEmpty()) {
        if (error->isEmpty())
            *error = QObject::tr("TRASSIR: нет доступа к архиву канала");
        return out;
    }
    std::atomic<bool> streamStop{false};
    std::thread reader([&] {
        IoCtx ctx{av_gettime_relative() + 30000000, &streamStop};
        AVIOInterruptCB cb{ioInterrupt, &ctx};
        AVDictionary *opt = nullptr;
        av_dict_set(&opt, "timeout", "10000000", 0);
        AVIOContext *io = nullptr;
        const QByteArray u = QString("http://%1:%2/%3").arg(s.host).arg(s.videoPort).arg(token).toUtf8();
        if (avio_open2(&io, u.constData(), AVIO_FLAG_READ, &cb, &opt) >= 0) {
            unsigned char buf[8192];
            while (!streamStop.load() && avio_read(io, buf, sizeof(buf)) > 0) {
            }
            avio_closep(&io);
        }
        av_dict_free(&opt);
    });
    struct Join {
        std::atomic<bool> &stop;
        std::thread &t;
        ~Join()
        {
            stop = true;
            if (t.joinable())
                t.join();
        }
    } join{streamStop, reader};

    sleepMs(400, stop);
    const qint64 dayStart = QDateTime(day, QTime(0, 0)).toSecsSinceEpoch();
    QString err;
    call(s, QString("/archive_command?command=seek&timestamp=%1&direction=1&token=%2").arg(dayStart).arg(token), &err, stop);
    const QString dayStr = day.toString("yyyy-MM-dd");
    bool calendarSaysEmpty = false;
    for (int attempt = 0; attempt < 10 && !(stop && stop->load()); ++attempt) {
        sleepMs(500, stop);
        Session c;
        if (!session(s, &c, error, stop))
            break;
        const QByteArray data =
            httpGet(s, QString("%1/archive_events?token=%2&sid=%3").arg(s.base, token, c.sid), 8000, &err, stop);
        const QJsonDocument doc = parseJson(data);
        const QJsonArray events = doc.isArray() ? doc.array() : doc.object().value("events").toArray();
        for (const auto &v : events) {
            const QJsonObject e = v.toObject();
            const QString name = e.value("event_name").toString();
            if (name == "CalendarEvent") {
                bool has = false;
                for (const auto &c2 : e.value("calendar").toArray()) {
                    has |= c2.toString() == dayStr;
                    if (calendar) {
                        const QDate d2 = QDate::fromString(c2.toString(), Qt::ISODate);
                        if (d2.isValid() && d2 >= day && d2 <= lastDay)
                            out.push_back({QDateTime(d2, QTime(0, 0)), QDateTime(d2.addDays(1), QTime(0, 0))});
                    }
                }
                if (calendar) {
                    call(s, QString("/archive_command?command=stop&token=%1").arg(token), &err, stop);
                    return out;
                }
                calendarSaysEmpty = !has;
            } else if (!calendar && name == "TimelineEvent" && e.value("day_start").toString() == dayStr) {
                const QDateTime base(day, QTime(0, 0));
                for (const auto &seg : decodeTimeline(e.value("timeline").toString()))
                    out.push_back({base.addSecs(seg.first), base.addSecs(seg.second)});
                call(s, QString("/archive_command?command=stop&token=%1").arg(token), &err, stop);
                return out;
            }
        }
        if (calendarSaysEmpty && attempt >= 1)
            break; // в календаре этого дня нет — записей нет
    }
    call(s, QString("/archive_command?command=stop&token=%1").arg(token), &err, stop);
    if (!calendarSaysEmpty && error->isEmpty())
        *error = QObject::tr("TRASSIR: сервер не прислал шкалу записей (воспроизведение — щелчком по шкале)");
    return out;
}

} // namespace Trassir
