#include "Echd.h"

#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <QObject>
#include <QRegularExpression>
#include <QUrl>
#include <QUrlQuery>
#include <algorithm>
#include <mutex>

extern "C" {
#include <libavformat/avio.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/time.h>
}

namespace Echd {
namespace {

struct Server {
    QString host, user, pass;
    int port = 80;
    QString base() const // http://user:pass@IP:порт — FFmpeg сам выберет Basic/Digest, если сервер спросит
    {
        QUrl u;
        u.setScheme("http");
        u.setHost(host);
        u.setPort(port);
        if (!user.isEmpty()) {
            u.setUserName(user);
            u.setPassword(pass);
        }
        return u.toString(QUrl::FullyEncoded);
    }
    QString key() const { return host + ":" + QString::number(port) + "|" + user; }
};

Server serverOf(const DeviceInfo &d)
{
    Server s;
    s.host = d.host;
    s.port = d.httpPort > 0 ? d.httpPort : 80;
    s.user = d.user;
    s.pass = d.password;
    return s;
}

Server serverOf(const QUrl &u)
{
    Server s;
    s.host = u.host();
    s.port = u.port(80);
    s.user = u.userName(QUrl::FullyDecoded);
    s.pass = u.password(QUrl::FullyDecoded);
    return s;
}

struct IoCtx {
    int64_t deadline;
    const std::atomic<bool> *stop;
};
int ioInterrupt(void *o)
{
    auto *c = static_cast<IoCtx *>(o);
    return (c->stop && c->stop->load()) || av_gettime_relative() > c->deadline;
}

// GET и JSON-ответ; 401/403 — «неверный логин или пароль» (повторно не шлём — один запрос)
QJsonDocument getJson(const Server &s, const QString &pathQuery, QString *error, const std::atomic<bool> *stop,
                      int *status = nullptr)
{
    if (status)
        *status = 0;
    IoCtx ctx{av_gettime_relative() + 10 * 1000000LL, stop};
    AVIOInterruptCB cb{ioInterrupt, &ctx};
    AVDictionary *o = nullptr;
    av_dict_set(&o, "timeout", "8000000", 0);
    av_dict_set(&o, "user_agent", "DNO.CAM Viewer", 0);
    AVIOContext *io = nullptr;
    const int r = avio_open2(&io, (s.base() + pathQuery).toUtf8().constData(), AVIO_FLAG_READ, &cb, &o);
    av_dict_free(&o);
    if (r < 0) {
        if (status)
            *status = r == AVERROR_HTTP_NOT_FOUND ? 404 : r == AVERROR_HTTP_UNAUTHORIZED ? 401 : r == AVERROR_HTTP_FORBIDDEN ? 403 : -1;
        if (error) {
            if (r == AVERROR_HTTP_UNAUTHORIZED || r == AVERROR_HTTP_FORBIDDEN)
                *error = QObject::tr("ЕЦХД API: неверный логин или пароль");
            else if (r == AVERROR_HTTP_NOT_FOUND)
                *error = QObject::tr("ЕЦХД API не найден на этом порту (нет %1)").arg(pathQuery.section('?', 0, 0));
            else if (r == AVERROR(ETIMEDOUT) || r == AVERROR_EXIT)
                *error = QObject::tr("ЕЦХД API: нет ответа от сервера");
            else {
                char buf[128] = {0};
                av_strerror(r, buf, sizeof(buf));
                *error = QObject::tr("ЕЦХД API: %1").arg(QString::fromLocal8Bit(buf));
            }
        }
        return {};
    }
    QByteArray body;
    unsigned char buf[16384];
    int n;
    while ((n = avio_read(io, buf, sizeof(buf))) > 0 && body.size() < 8 * 1024 * 1024)
        body.append(reinterpret_cast<const char *>(buf), n);
    avio_closep(&io);
    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(body, &pe);
    if (doc.isNull() && error)
        *error = QObject::tr("ЕЦХД API: ответ не JSON (%1)").arg(pe.errorString());
    return doc;
}

QString str(const QJsonValue &v) { return v.isString() ? v.toString() : v.isDouble() ? QString::number(qint64(v.toDouble())) : QString(); }

QVector<Camera> parseCameras(const QJsonDocument &doc)
{
    QVector<Camera> out;
    QJsonArray arr = doc.isArray() ? doc.array() : doc.object().value("cameras").toArray();
    if (arr.isEmpty() && doc.isObject())
        arr = doc.object().value("Cameras").toArray();
    for (const auto &v : arr) {
        const QJsonObject o = v.toObject();
        Camera c;
        c.id = str(o.value("id"));
        if (c.id.isEmpty())
            c.id = str(o.value("cameraid"));
        c.channel = str(o.value("channel")).toInt();
        c.name = o.value("channel_name").toString();
        if (c.name.isEmpty())
            c.name = o.value("name").toString();
        c.status = o.value("status").toString();
        if (!c.id.isEmpty())
            out << c;
    }
    return out;
}

// Кэш списка камер сервера: канал программы → id камеры
std::mutex g_m;
struct Cache {
    QVector<Camera> cams;
    qint64 at = 0;
};
QHash<QString, Cache> g_cache;

// Канал N: камера с полем channel == N (если номера каналов есть и не повторяются), иначе N-я по порядку
QString cameraId(const Server &s, int channel, QString *error, const std::atomic<bool> *stop, bool fresh = false)
{
    QVector<Camera> cams;
    if (!fresh) {
        std::lock_guard<std::mutex> lk(g_m);
        const auto it = g_cache.constFind(s.key());
        if (it != g_cache.constEnd() && QDateTime::currentMSecsSinceEpoch() - it->at < 5 * 60 * 1000)
            cams = it->cams;
    }
    if (cams.isEmpty()) {
        cams = parseCameras(getJson(s, "/getcameras", error, stop));
        if (cams.isEmpty()) {
            if (error && error->isEmpty())
                *error = QObject::tr("ЕЦХД API: сервер не вернул ни одной камеры");
            return {};
        }
        std::lock_guard<std::mutex> lk(g_m);
        g_cache[s.key()] = Cache{cams, QDateTime::currentMSecsSinceEpoch()};
    }
    QSet<int> chans;
    bool byChannel = true;
    for (const Camera &c : cams) {
        if (c.channel <= 0 || chans.contains(c.channel))
            byChannel = false;
        chans.insert(c.channel);
    }
    if (byChannel) {
        for (const Camera &c : cams)
            if (c.channel == channel)
                return c.id;
    } else if (channel >= 1 && channel <= cams.size()) {
        return cams[channel - 1].id;
    }
    if (error)
        *error = QObject::tr("ЕЦХД API: на сервере нет канала %1").arg(channel);
    return {};
}

QString pseudo(const DeviceInfo &d, const QString &path, const QUrlQuery &q = QUrlQuery())
{
    QUrl u;
    u.setScheme("echd");
    u.setHost(d.host);
    u.setPort(d.httpPort > 0 ? d.httpPort : 80);
    u.setUserName(d.user);
    u.setPassword(d.password);
    u.setPath(path);
    if (!q.isEmpty())
        u.setQuery(q);
    return u.toString(QUrl::FullyEncoded);
}

// UNIX-время из ответа: секунды, миллисекунды или микросекунды (в документации встречается по-разному)
QDateTime fromUnix(double v)
{
    qint64 x = qint64(v);
    if (x > 100000000000000LL)
        x /= 1000000; // мкс
    else if (x > 100000000000LL)
        x /= 1000; // мс
    return QDateTime::fromSecsSinceEpoch(x);
}

} // namespace

bool isServer(const DeviceInfo &d) { return d.vendor == "echd"; }
bool isPseudo(const QString &url) { return url.startsWith("echd://"); }

QString liveUrl(const DeviceInfo &d, int channel, bool mainStream)
{
    QUrlQuery q;
    if (!mainStream)
        q.addQueryItem("stream", "sub");
    return pseudo(d, QString("/live/%1").arg(channel), q);
}

QString archiveUrl(const DeviceInfo &d, int channel, const QDateTime &from, const QDateTime &to)
{
    QUrlQuery q;
    q.addQueryItem("from", QString::number(from.toSecsSinceEpoch()));
    q.addQueryItem("to", QString::number(to.toSecsSinceEpoch()));
    return pseudo(d, QString("/archive/%1").arg(channel), q);
}

QVector<Camera> cameras(const DeviceInfo &d, QString *error, const std::atomic<bool> *stop)
{
    const Server s = serverOf(d);
    const QVector<Camera> cams = parseCameras(getJson(s, "/getcameras", error, stop));
    if (!cams.isEmpty()) {
        std::lock_guard<std::mutex> lk(g_m);
        g_cache[s.key()] = Cache{cams, QDateTime::currentMSecsSinceEpoch()};
    } else if (error && error->isEmpty()) {
        *error = QObject::tr("ЕЦХД API: сервер не вернул ни одной камеры");
    }
    return cams;
}

QString resolve(const QString &pseudoUrl, QString *error, const std::atomic<bool> *stop)
{
    const QUrl u(pseudoUrl);
    const Server s = serverOf(u);
    const QStringList parts = u.path().split('/', Qt::SkipEmptyParts); // live|archive, канал
    if (parts.size() != 2) {
        if (error)
            *error = QObject::tr("ЕЦХД: неверный адрес потока");
        return {};
    }
    const bool archive = parts[0] == "archive";
    const int channel = parts[1].toInt();
    QDateTime from, to;
    if (archive) {
        const QUrlQuery q(u);
        from = QDateTime::fromSecsSinceEpoch(q.queryItemValue("from").toLongLong()).toUTC();
        to = QDateTime::fromSecsSinceEpoch(q.queryItemValue("to").toLongLong()).toUTC();
        if (!to.isValid() || to <= from)
            to = from.addSecs(3600);
        // Конец периода — не в будущем: архива «на завтра» сервер не выдаст (404)
        const QDateTime now = QDateTime::currentDateTimeUtc().addSecs(-2);
        if (to > now)
            to = now;
        if (to <= from)
            to = from.addSecs(60);
    }
    auto request = [&](const QString &id) {
        if (!archive)
            return "/getliveurl?cameraid=" + QString::fromLatin1(QUrl::toPercentEncoding(id));
        return QString("/getarchiveurl?cameraid=%1&fromdatetime=%2&todatetime=%3")
            .arg(QString::fromLatin1(QUrl::toPercentEncoding(id)), from.toString("yyyy-MM-ddTHH:mm:ss"),
                 to.toString("yyyy-MM-ddTHH:mm:ss"));
    };
    QString id = cameraId(s, channel, error, stop);
    if (id.isEmpty())
        return {};
    int status = 0;
    QString err;
    QJsonDocument doc = getJson(s, request(id), &err, stop, &status);
    if (status == 404 && !(stop && stop->load())) {
        // 404: список камер мог смениться (id устарели) — берём заново; архив — период по отрезкам записи
        id = cameraId(s, channel, error, stop, true);
        if (id.isEmpty())
            return {};
        if (archive) {
            const QJsonDocument rd = getJson(s, "/getarchiveranges?cameraid=" + QString::fromLatin1(QUrl::toPercentEncoding(id)),
                                             nullptr, stop);
            QDateTime end;
            bool inside = false;
            for (const auto &v : rd.object().value("ranges").toArray()) {
                const QDateTime a = fromUnix(v.toObject().value("from").toDouble()).toUTC();
                const QDateTime b = fromUnix(v.toObject().value("to").toDouble()).toUTC();
                if (a <= from && b > from)
                    inside = true;
                if (b > from && (!end.isValid() || b > end))
                    end = b;
            }
            if (!rd.isNull() && !inside) {
                if (error)
                    *error = QObject::tr("Нет записи с этого момента");
                return {};
            }
            if (end.isValid() && end < to)
                to = end;
        }
        err.clear();
        doc = getJson(s, request(id), &err, stop, &status);
    }
    QString rtsp = doc.object().value("rtspurl").toString();
    if (rtsp.isEmpty())
        rtsp = doc.object().value("url").toString();
    if (rtsp.isEmpty()) {
        if (error)
            *error = status == 404 ? (archive ? QObject::tr("Сервер ЕЦХД: нет записи за этот период (404)")
                                              : QObject::tr("Сервер ЕЦХД: камера не найдена (404)"))
                     : !err.isEmpty() ? err
                     : archive        ? QObject::tr("Сервер ЕЦХД не выдал адрес архива за этот период")
                                      : QObject::tr("Сервер ЕЦХД не выдал адрес потока");
        return {};
    }
    // Логин и пароль устройства — если сервер не вписал свои
    QUrl r(rtsp, QUrl::TolerantMode);
    if (r.userName().isEmpty() && !s.user.isEmpty()) {
        r.setUserName(s.user);
        r.setPassword(s.pass);
        rtsp = r.toString(QUrl::FullyEncoded);
    }
    // Доп. поток: getliveurl его не различает. Rubezh Video Operator отдаёт rtsp://…/live/<id>, а на том же сервере
    // /live/<id>/1 — второй поток камеры (живой 192.0.2.10: 704×576 вместо 1920×1080; /live/<id>/0 — основной,
    // /live/<id>/2 — 404). У других серверов вид адреса другой — остаётся основной.
    if (!archive && QUrlQuery(u).queryItemValue("stream") == "sub") {
        QUrl r(rtsp, QUrl::TolerantMode);
        static const QRegularExpression rubezh("^/live/[^/]+/?$");
        if (rubezh.match(r.path()).hasMatch()) {
            QString p = r.path();
            if (p.endsWith('/'))
                p.chop(1);
            r.setPath(p + "/1");
            rtsp = r.toString(QUrl::FullyEncoded);
        }
    }
    // Место в архиве — ещё и заголовком RTSP «Range: clock=<UTC>-» в первом PLAY (метка rtspseek, устройству
    // не отправляется). Живой Rubezh Video Operator время из адреса (fromdatetime) не учитывает и без Range играет
    // самый старый архив (журнал 16.11.2026: на кадре 17-09 вместо 16-11); Range: clock он понимает.
    if (archive && from.isValid())
        rtsp += "#npt=0&clock=" + from.toString("yyyyMMddTHHmmss") + "Z";
    return rtsp;
}

QVector<QPair<QDateTime, QDateTime>> recordedDay(const DeviceInfo &d, int channel, const QDate &day, QString *error,
                                                 const std::atomic<bool> *stop, const QDate &lastDay)
{
    QVector<QPair<QDateTime, QDateTime>> out;
    const Server s = serverOf(d);
    const QString id = cameraId(s, channel, error, stop);
    if (id.isEmpty())
        return out;
    const QJsonDocument doc = getJson(s, "/getarchiveranges?cameraid=" + QString::fromLatin1(QUrl::toPercentEncoding(id)), error, stop);
    const QDateTime dayStart(day, QTime(0, 0)), dayEnd((lastDay.isValid() ? lastDay : day).addDays(1), QTime(0, 0));
    for (const auto &v : doc.object().value("ranges").toArray()) {
        const QJsonObject o = v.toObject();
        const QDateTime a = fromUnix(o.value("from").toDouble()).toLocalTime();
        const QDateTime b = fromUnix(o.value("to").toDouble()).toLocalTime();
        if (!a.isValid() || !b.isValid() || b <= dayStart || a >= dayEnd)
            continue;
        out.push_back({std::max(a, dayStart), std::min(b, dayEnd)});
    }
    std::sort(out.begin(), out.end());
    return out;
}

} // namespace Echd
