#include "DnoArchiveSdk.h"
#include "Archive.h"
#include "RecServer.h"
#include "Xmeye.h"
#include "HiChip.h"
#include "Echd.h"
#include "Everfocus.h"
#include "Onvif.h"
#include "Trassir.h"
#include "XiaomiBridge.h"

#include <QAuthenticator>
#include <QCache>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkProxy>
#include <QRegularExpression>
#include <QUrl>
#include <QUrlQuery>
#include <QUuid>
#include <QXmlStreamReader>
#include <QCoreApplication>
#include <QPointer>

#include <memory>
#include <thread>

#include <algorithm>
#include <cstdio>

namespace {

bool isDahua(const DeviceInfo &d) { return d.vendor == "dahua"; }
bool isHik(const DeviceInfo &d) { return d.vendor == "hikvision" || d.vendor == "hikvision_old"; }
bool isUniview(const DeviceInfo &d) { return d.vendor == "uniview"; }
bool isTiandy(const DeviceInfo &d)
{
    return d.vendor == "tiandy" ||
           ((d.vendor == "onvif" || d.vendor == "auto" || d.vendor == "custom") &&
            (d.model.contains("tiandy", Qt::CaseInsensitive) ||
             d.model.trimmed().startsWith("TC-R", Qt::CaseInsensitive)));
}

// Replay URI is acquired by RecordSearch from the authenticated recorder; never guess a vendor URL.
QMutex g_tiandyReplayMx;
QCache<QString, QUrl> g_tiandyReplay(512);
QString tiandyReplayKey(const DeviceInfo &d, int channel)
{
    return d.id + "|" + d.host + "|" + QString::number(d.httpPort) + "|" + d.user + "|" + QString::number(channel);
}
QString tiandyReplayPlayback(const DeviceInfo &d, int channel, const QDateTime &from)
{
    if (!from.isValid())
        return {};
    QMutexLocker lock(&g_tiandyReplayMx);
    const auto *cached = g_tiandyReplay.object(tiandyReplayKey(d, channel));
    if (!cached)
        return {};
    QUrl u(*cached);
    u.setUserName(d.user);
    u.setPassword(d.password);
    u.setFragment("npt=0&clock=" + from.toUTC().toString("yyyyMMdd'T'HHmmss'Z'") + "&onvif=1");
    return u.toString(QUrl::FullyEncoded);
}

bool isTrassirServer(const DeviceInfo &d) { return d.vendor == "trassir_server"; }
bool isEchd(const DeviceInfo &d) { return d.vendor == "echd"; }
bool isXmeye(const DeviceInfo &d) { return d.vendor == "xiongmai"; }
bool isHiChip(const DeviceInfo &d) { return d.vendor == "hichip"; }
bool isEverfocus(const DeviceInfo &d) { return d.vendor == "everfocus"; }
bool isXiaomi(const DeviceInfo &d) { return d.vendor == "xiaomi"; }
bool isVigi(const DeviceInfo &d) { return d.vendor == "tplink_nvr"; }
bool isDlink(const DeviceInfo &d)
{
    return d.vendor == "dlink_942l" ||
           ((d.vendor == "onvif" || d.vendor == "custom" || d.vendor == "auto" || d.vendor.isEmpty()) &&
            d.model.trimmed().compare("DCS-942L", Qt::CaseInsensitive) == 0);
}

struct DlinkClip {
    QDateTime start, end;
    QString file;
};
struct XiaomiClip {
    QDateTime start, end;
    QString ticket;
    bool cloud = false;
};
QMutex g_xiaomiArchiveMutex;
QCache<QString, QVector<XiaomiClip>> g_xiaomiDays(30);

QString xiaomiDayKey(const DeviceInfo &d, const QDate &day)
{
    return XiaomiBridge::streamKey(d.customMain) + '/' + day.toString(Qt::ISODate);
}

XiaomiClip xiaomiClipAt(const DeviceInfo &d, const QDateTime &from)
{
    QMutexLocker lock(&g_xiaomiArchiveMutex);
    if (const auto *clips = g_xiaomiDays.object(xiaomiDayKey(d, from.date()))) {
        for (const auto &clip : *clips) {
            if (clip.start > from)
                break;
            if (from < clip.end)
                return clip;
        }
    }
    return {};
}
QMutex g_dlinkMx;
QCache<QString, QVector<DlinkClip>> g_dlinkDays(100);

QString dlinkKey(const DeviceInfo &d, const QDate &day)
{
    return QString("%1:%2/%3/%4").arg(d.host).arg(d.httpPort).arg(d.user, day.toString(Qt::ISODate));
}

QString dlinkPlayback(const DeviceInfo &d, const QDateTime &from)
{
    QMutexLocker lock(&g_dlinkMx);
    const auto *clips = g_dlinkDays.object(dlinkKey(d, from.date()));
    if (!clips)
        return {};
    for (const auto &clip : *clips) {
        if (from < clip.start || from >= clip.end)
            continue;
        QUrl url;
        url.setScheme("http");
        url.setHost(d.host);
        url.setPort(d.httpPort);
        if (!d.user.isEmpty()) {
            url.setUserName(d.user);
            url.setPassword(d.password);
        }
        url.setPath("/cgi/admin/getSDFile.cgi");
        QUrlQuery query;
        query.addQueryItem("file", clip.file);
        query.addQueryItem("path", "DCS-942L/" + clip.start.toString("yyyyMMdd/HH/") + clip.file);
        url.setQuery(query);
        url.setFragment("npt=" + QString::number(clip.start.secsTo(from)) + "&file=1");
        return url.toString(QUrl::FullyEncoded);
    }
    return {};
}

// TP-Link VIGI: время в адресе — UTC, вид 20250911t150000z
QString vigiTime(const QDateTime &t)
{
    const QDateTime u = t.toUTC();
    return u.toString("yyyyMMdd") + "t" + u.toString("HHmmss") + "z";
}

bool hikNeedsBasic(const DeviceInfo &d)
{
    return d.model.trimmed().compare("RVi-HDR16LB-TA", Qt::CaseInsensitive) == 0;
}

QString hikAuthMarker(const DeviceInfo &d, const QString &url)
{
    if (!hikNeedsBasic(d))
        return url;
    return url + (url.contains("#npt=") ? "&basic=1" : "#npt=0&basic=1");
}

QString rtspBase(const DeviceInfo &d)
{
    QUrl u;
    u.setScheme("rtsp");
    u.setHost(d.host);
    u.setPort(d.rtspPort);
    if (!d.user.isEmpty()) {
        u.setUserName(d.user);
        u.setPassword(d.password);
    }
    return u.toString(QUrl::FullyEncoded);
}

RecordSegment::Kind dahuaKind(const QString &flags)
{
    if (flags.contains("Manual", Qt::CaseInsensitive))
        return RecordSegment::Manual;
    if (flags.contains("Alarm", Qt::CaseInsensitive))
        return RecordSegment::Alarm;
    if (flags.contains("Motion", Qt::CaseInsensitive) || flags.contains("Event", Qt::CaseInsensitive))
        return RecordSegment::Motion;
    return RecordSegment::Continuous;
}

QString xmlValue(const QString &xml, const QString &tag, int from = 0)
{
    const int a = xml.indexOf("<" + tag + ">", from);
    if (a < 0)
        return QString();
    const int s = a + tag.size() + 2;
    const int b = xml.indexOf("</" + tag + ">", s);
    return b < 0 ? QString() : xml.mid(s, b - s).trimmed();
}

// Hikvision пишет время как «2026-11-12T10:00:00Z»; местное это время или UTC — зависит от прошивки (hikShift)
QDateTime hikTime(QString s)
{
    s.remove('Z');
    const int plus = s.indexOf('+', 10);
    if (plus > 0)
        s = s.left(plus);
    return QDateTime::fromString(s.left(19), "yyyy-MM-ddTHH:mm:ss");
}

// Одни прошивки Hikvision (обычно регистраторы) понимают время ISAPI и RTSP «…Z» как местное, другие (камеры,
// например DS-2CD2432F-I) — как настоящее UTC. Определяется при поиске (hikProbe) и запоминается на время работы:
// сдвиг, с — время для устройства = местное − сдвиг (0 — местное).
QMutex g_dahuaFilesMx;
QCache<QString, QVector<QDateTime>> g_dahuaFileStarts(100);

QString dahuaDayKey(const DeviceInfo &d, int channel, const QDate &day)
{
    return QString("%1:%2/%3/%4").arg(d.host).arg(d.httpPort).arg(channel).arg(day.toString(Qt::ISODate));
}

QMutex g_hikMx;
QHash<QString, int> g_hikShift;

QString hikKey(const DeviceInfo &d) { return d.host + ":" + QString::number(d.httpPort); }

int hikShift(const DeviceInfo &d)
{
    QMutexLocker l(&g_hikMx);
    return g_hikShift.value(hikKey(d), 0);
}

// Адреса воспроизведения из последнего поиска (playbackURI): камеры с картой памяти дают в них имя и размер файла
// (…/Streaming/tracks/101/?starttime=…&endtime=…&name=…&size=…) и без них играют самую старую запись карты
struct HikUri {
    QDateTime from, to; // местное время
    QString uri;
    int track = 0;
};
QCache<QString, QVector<HikUri>> g_hikUris(100); // устройство, канал и дата → отрезки

QString hikUriKey(const DeviceInfo &d, int channel, const QDate &day)
{
    return hikKey(d) + "/" + d.user + "/" + QString::number(channel) + "/" + day.toString(Qt::ISODate);
}

HikUri hikUri(const DeviceInfo &d, int channel, const QDateTime &t)
{
    QMutexLocker l(&g_hikMx);
    const auto *list = g_hikUris.object(hikUriKey(d, channel, t.date()));
    HikUri match;
    if (list) {
        for (const HikUri &u : *list) {
            if (t >= u.from && t < u.to &&
                (!match.from.isValid() || (match.uri.isEmpty() && !u.uri.isEmpty()) ||
                 (u.uri.isEmpty() == match.uri.isEmpty() && u.from > match.from)))
                match = u;
        }
    }
    return match;
}

// Адрес устройства с подставленным временем; вид времени (регистр «T/Z») и остальные параметры — как у устройства
QString hikFromTemplate(const DeviceInfo &d, const HikUri &match, int shift, const QDateTime &from, const QDateTime &to)
{
    const QString &uri = match.uri;
    const int q = uri.indexOf('?');
    const int p = uri.indexOf('/', uri.indexOf("://") + 3);
    if (q < 0 || p < 0 || p > q)
        return QString();
    // Камера (живая DS-2CD2432F-I) по starttime только выбирает файл и всегда играет его с начала. Поэтому starttime
    // оставляем как у устройства (начало файла), а место в файле передаём в первом PLAY (метка «#npt=…&clock=…»,
    // см. RtspSeek.h): «Range: clock=<время>-», а без своей сборки FFmpeg — «Range: npt=<с от начала файла>-».
    QStringList items = uri.mid(q + 1).split('&');
    const bool named = QUrlQuery(QUrl(uri)).hasQueryItem("name");
    QDateTime fileStart = named ? match.from.addSecs(-shift) : QDateTime();
    for (QString &it : items) {
        const int eq = it.indexOf('=');
        const QString k = it.left(eq).toLower(), v = it.mid(eq + 1);
        if (k == "starttime") {
            const auto time = QDateTime::fromString(v.left(15).toUpper(), "yyyyMMddTHHmmss");
            if (time.isValid() && time <= from)
                fileStart = time;
            if (!fileStart.isValid() || fileStart > from) { // неизвестно начало файла — просим нужное время
                fileStart = QDateTime();
                const QString t = from.toString("yyyyMMddTHHmmssZ");
                it = it.left(eq + 1) + (v.contains('t') || v.contains('z') ? t.toLower() : t);
            }
        } else if (k == "endtime" && !named) {
            const QString t = to.toString("yyyyMMddTHHmmssZ");
            it = it.left(eq + 1) + (v.contains('t') || v.contains('z') ? t.toLower() : t);
        }
    }
    QString url = rtspBase(d) + uri.mid(p, q - p) + "?" + items.join('&');
    const qint64 off = fileStart.isValid() ? fileStart.secsTo(from) : 0;
    // Живая DS-2CD2432F-I npt тоже не понимает — главное «Range: clock=<время устройства>-» (если FFmpeg умеет)
    if (off > 0)
        url += "#npt=" + QString::number(off) + "&clock=" + from.toString("yyyyMMddTHHmmss") + "Z";
    return hikAuthMarker(d, url);
}

} // namespace

namespace Archive {

namespace {
Source g_source = Source::Device;
} // namespace

Source source() { return g_source; }
void setSource(Source s) { g_source = s; }

bool supported(const DeviceInfo &d, Source src)
{
    if (src == Source::Server)
        return true; // служба пишет любые камеры (что записано — покажет поиск)
    return isDahua(d) || isHik(d) || isUniview(d) || isTiandy(d) || isTrassirServer(d) || isXmeye(d) || isVigi(d) || isHiChip(d) || isEchd(d) ||
           isEverfocus(d) || isDlink(d) || isXiaomi(d);
}

QDateTime playbackEnd(const DeviceInfo &d, const QDateTime &from, Source src)
{
    return src == Source::Device && isXiaomi(d) ? xiaomiClipAt(d, from).end : QDateTime();
}

QString playbackUrl(const DeviceInfo &d, int channel, const QDateTime &from, const QDateTime &to, Source src)
{
    if (src == Source::Server)
        return RecServer::instance() ? RecServer::instance()->playUrl(channelId(d.id, channel), from, to) : QString();
    if (isXiaomi(d)) {
        const auto clip = xiaomiClipAt(d, from);
        auto &bridge = XiaomiBridge::instance();
        if (clip.ticket.isEmpty() || !bridge.ready())
            return {};
        auto url = bridge.apiRequest("/api/xiaomi/clip/" + clip.ticket
                                    + (clip.cloud ? "/index.m3u8" : "/clip.mp4")).url();
        url.setFragment(QString("npt=%1&localclip=1%2").arg(clip.start.secsTo(from))
                            .arg(clip.cloud ? QString() : "&file=1"));
        return url.toString(QUrl::FullyEncoded);
    }
    if (isDahua(d)) {
        return rtspBase(d) + QString("/cam/playback?channel=%1&subtype=0&starttime=%2&endtime=%3")
                                 .arg(channel)
                                 .arg(from.toString("yyyy_MM_dd_HH_mm_ss"))
                                 .arg(to.toString("yyyy_MM_dd_HH_mm_ss"));
    }
    if (isEchd(d))
        return Echd::archiveUrl(d, channel, from, to); // псевдоадрес: адрес архива — по запросу getarchiveurl
    if (isTrassirServer(d))
        return Trassir::archiveUrl(d, channel, from, to); // псевдоадрес: токен архива — при подключении
    if (isXmeye(d))
        return Xmeye::archiveUrl(d, channel, from, to); // архив XMeye — только по DVRIP (34567), не по RTSP
    if (isHiChip(d))
        return HiChip::archiveUrl(d, channel, from, to); // CamHi — файлы карты памяти по HTTP
    if (isEverfocus(d))
        return Everfocus::archiveUrl(d, channel, from, to); // Playback.cgi — свой поток кадров, не RTSP
    if (isDlink(d) && channel == 1)
        return dlinkPlayback(d, from);
    if (isTiandy(d))
        return tiandyReplayPlayback(d, channel, from);
    if (isVigi(d)) // документ TP-Link «How to establish an NVR RTSP server»; поток 1 — основной
        return rtspBase(d) + QString("/replay/%1/1/avm?starttime=%2&endtime=%3").arg(channel).arg(vigiTime(from), vigiTime(to));
    if (isUniview(d)) {
        // Uniview / Uniarch: время — UNIX (секунды UTC), см. «How to Get the URLs for Uniview IPC and NVR»
        return rtspBase(d) + QString("/c%1/b%2/e%3/replay/")
                                 .arg(channel)
                                 .arg(from.toSecsSinceEpoch())
                                 .arg(to.toSecsSinceEpoch());
    }
    if (isHik(d)) {
        const int shift = hikShift(d);
        const auto match = hikUri(d, channel, from);
        const bool namedOnly = d.model.contains("DS-2CD2432F-I", Qt::CaseInsensitive);
        if (!match.uri.isEmpty() && (!namedOnly || !QUrlQuery(QUrl(match.uri)).queryItemValue("name").isEmpty())) {
            const QString u = hikFromTemplate(d, match, shift, from.addSecs(-shift), to.addSecs(-shift));
            if (!u.isEmpty())
                return u;
        }
        // Эта камера при запросе без имени файла может открыть самую старую запись карты.
        if (namedOnly)
            return {};
        return hikAuthMarker(d, rtspBase(d) + QString("/Streaming/tracks/%1?starttime=%2&endtime=%3")
                                 .arg(match.track > 0 ? match.track : channel * 100 + 1)
                                 .arg(from.addSecs(-shift).toString("yyyyMMddTHHmmssZ"))
                                 .arg(to.addSecs(-shift).toString("yyyyMMddTHHmmssZ")));
    }
    return QString();
}

bool supportsCalendarRange(const DeviceInfo &d)
{
    return isDahua(d) || isHik(d) || isUniview(d) || isTiandy(d) || isVigi(d) || isXmeye(d) || isEchd(d) || isTrassirServer(d) || isXiaomi(d);
}

bool usesHikvisionArchive(const DeviceInfo &d) { return isHik(d); }
bool supportsFileList(const DeviceInfo &d, Source src) { return supported(d, src); }

QVector<QDateTime> dahuaFileStarts(const DeviceInfo &d, int channel, const QDateTime &from, const QDateTime &to)
{
    QVector<QDateTime> starts;
    if (!isDahua(d))
        return starts;
    QMutexLocker lock(&g_dahuaFilesMx);
    for (QDate day = from.date(); day <= to.date(); day = day.addDays(1)) {
        const auto *files = g_dahuaFileStarts.object(dahuaDayKey(d, channel, day));
        if (files)
            for (const auto &t : *files)
                if (t > from && t < to)
                    starts.push_back(t);
    }
    return starts;
}

QString filePlaybackUrl(const DeviceInfo &d, int channel, const ArchiveFile &file)
{
    if (isXiaomi(d) && !file.reference.isEmpty())
        return file.reference;
    if (isHik(d) && !file.reference.isEmpty()) {
        const int shift = hikShift(d);
        const auto url = hikFromTemplate(d, {file.start, file.end, file.reference, channel * 100 + 1}, shift,
                                         file.start.addSecs(-shift), file.end.addSecs(-shift));
        if (!url.isEmpty())
            return url;
    }
    return playbackUrl(d, channel, file.start, file.end, Source::Device);
}

QUrl downloadDevice(const DeviceInfo &d)
{
    QUrl u;
    u.setScheme("http");
    u.setHost(d.host);
    u.setPort(d.httpPort);
    if (!d.user.isEmpty()) {
        u.setUserName(d.user, QUrl::DecodedMode);
        u.setPassword(d.password, QUrl::DecodedMode);
    }
    return u;
}

QString exactFileUrl(const DeviceInfo &d, int channel, const ArchiveFile &file, QByteArray *xml, QString *format)
{
    if (isDahua(d))
        return downloadUrl(d, channel, file.start, file.end, format, Source::Device);
    QUrl uri(file.reference);
    if (!isHik(d) || uri.scheme() != "rtsp" || !QUrlQuery(uri).hasQueryItem("name"))
        return {};
    const auto request = DnoArchiveSdk::hikvision(downloadDevice(d), uri);
    *xml = request.xml;
    return request.endpoint.toString(QUrl::FullyEncoded);
}

QString hikDownload(const DeviceInfo &d, int channel, const QDateTime &from, const QDateTime &to, QVector<QPair<int, QByteArray>> *parts)
{
    if (!isHik(d))
        return {};
    const int shift = hikShift(d);
    QVector<QPair<int, QByteArray>> plan;
    QDateTime cursor = from;
    while (cursor < to) {
        const auto match = hikUri(d, channel, cursor);
        if (match.uri.isEmpty() || match.to <= cursor)
            return {};
        QUrl uri(match.uri);
        uri.setUserInfo({});
        const QUrlQuery query(uri);
        int offset = 0;
        const bool named = query.hasQueryItem("name") || query.hasQueryItem("size");
        if (named) {
            // RVi отдаёт файл целиком. Не скачиваем ради короткой выборки длинный префикс.
            const auto start = QDateTime::fromString(query.queryItemValue("starttime").left(15).toUpper(), "yyyyMMddTHHmmss");
            offset = int(from.secsTo(match.from));
            if (start != match.from.addSecs(-shift) || match.from.time() == QTime(0, 0)
                || -offset > from.secsTo(to) || (!plan.isEmpty() && match.from != cursor))
                return {};
        } else {
            if (!plan.isEmpty() || !query.hasQueryItem("starttime") || !query.hasQueryItem("endtime")
                || d.model.contains("DS-2CD2432F-I", Qt::CaseInsensitive))
                return {};
            QUrlQuery times = query;
            const auto setTime = [&](const QString &key, const QDateTime &t) {
                QString value = t.addSecs(-shift).toString("yyyyMMddTHHmmssZ");
                if (query.queryItemValue(key).contains('t'))
                    value = value.toLower();
                times.removeAllQueryItems(key);
                times.addQueryItem(key, value);
            };
            setTime("starttime", from);
            setTime("endtime", to);
            uri.setQuery(times);
        }
        const auto request = DnoArchiveSdk::hikvision(downloadDevice(d), uri);
        if (!request.valid())
            return {};
        plan.append(qMakePair(offset, request.xml));
        if (!named)
            break;
        cursor = match.to;
    }
    if (plan.isEmpty())
        return {};
    *parts = std::move(plan);
    auto url = downloadDevice(d);
    url.setPath("/ISAPI/ContentMgmt/download");
    return url.toString(QUrl::FullyEncoded);
}

QString downloadUrl(const DeviceInfo &d, int channel, const QDateTime &from, const QDateTime &to, QString *format, Source src)
{
    if (src == Source::Server) { // служба отдаёт записанное без ожидания реального времени
        if (format)
            *format = "matroska";
        return RecServer::instance() ? RecServer::instance()->playUrl(channelId(d.id, channel), from, to) : QString();
    }
    if (!isDahua(d))
        return QString();
    if (format)
        *format = "dhav";
    return DnoArchiveSdk::dahuaPeriod(downloadDevice(d), channel, from, to).endpoint.toString(QUrl::FullyEncoded);
}

} // namespace Archive

// ---------------- Поиск записей ----------------

RecordSearch::RecordSearch(QObject *parent) : QObject(parent), nam_(new QNetworkAccessManager(this))
{
    connect(nam_, &QNetworkAccessManager::authenticationRequired, this,
            [this](QNetworkReply *rep, QAuthenticator *auth) {
                // Неверный пароль — не повторяем бесконечно
                if (rep->property("authTried").toBool())
                    return;
                rep->setProperty("authTried", true);
                auth->setUser(dev_.user);
                auth->setPassword(dev_.password);
            });
}

RecordSearch::~RecordSearch() { cancel(); }

void RecordSearch::cancel()
{
    closeLog();
    logCallback_ = {};
    ++generation_;
    if (trassirStop_)
        *trassirStop_ = true; // фоновый запрос к TRASSIR — прервать
    if (onvif_) {
        if (!done_ && !searchUrl_.isEmpty() && !searchId_.isEmpty())
            onvifEnd(searchId_); // освободить поиск на устройстве (ответ не ждём)
        onvif_->deleteLater();
        onvif_ = nullptr;
    }
    if (!done_ && isDahua(dev_) && !object_.isEmpty()) {
        // Освобождаем объект поиска на устройстве (ответ не ждём)
        const QString obj = object_;
        request("/cgi-bin/mediaFileFind.cgi?action=close&object=" + obj, {}, nullptr);
        request("/cgi-bin/mediaFileFind.cgi?action=destroy&object=" + obj, {}, nullptr);
    }
    object_.clear();
    done_ = true;
}

void RecordSearch::start(const DeviceInfo &d, int channel, const QDate &day, Archive::Source src, bool calendarOnly,
                         const QDate &lastDay)
{
    cancel();
    dev_ = d;
    channel_ = channel;
    day_ = day;
    lastDay_ = lastDay.isValid() ? lastDay : day;
    calendarOnly_ = calendarOnly;
    segs_.clear();
    files_.clear();
    dlinkFiles_.clear();
    dlinkHours_.clear();
    warning_.clear();
    done_ = false;
    hikChecked_ = false;
    xiaomiIndexFailed_ = false;
    if (src == Archive::Source::Server) {
        RecServer *rs = RecServer::instance();
        if (!rs || rs->state() != RecServer::State::Online) {
            finish(tr("Служба записи: %1").arg(rs ? rs->stateText() : tr("нет связи")));
            return;
        }
        const int gen = generation_;
        rs->day(channelId(d.id, channel), day, [this, gen, guard = QPointer<RecordSearch>(this)](
                                                   const QVector<RecordSegment> &segs, const QString &err) {
            if (!guard || gen != generation_ || done_)
                return;
            segs_ = segs;
            finish(err);
        });
        return;
    }
    if (isDahua(d))
        dahuaCreate();
    else if (isHik(d)) {
        if (lastDay_ > day_)
            hikCalendar();
        else
            hikSearch(0);
    }
    else if (isUniview(d) || isVigi(d) || isTiandy(d))
        onvifSearch(); // ONVIF Profile G
    else if (isTrassirServer(d))
        trassirSearch();
    else if (isEchd(d))
        echdSearch();
    else if (isXmeye(d))
        xmeyeSearch();
    else if (isHiChip(d))
        hichipSearch();
    else if (isEverfocus(d))
        everfocusSearch();
    else if (isXiaomi(d))
        xiaomiSearch();
    else if (isDlink(d) && channel == 1)
        dlinkSearch();
    else
        finish(tr("Для этого типа устройства просмотр архива пока не поддерживается"));
}

void RecordSearch::xiaomiSearch(bool cloud)
{
    auto &bridge = XiaomiBridge::instance();
    const auto key = XiaomiBridge::streamKey(dev_.customMain);
    if (key.isEmpty() || !bridge.ready()) {
        finish(tr("Нет связи с компонентом Xiaomi"));
        return;
    }
    if (!cloud) {
        QMutexLocker lock(&g_xiaomiArchiveMutex);
        if (!calendarOnly_)
            g_xiaomiDays.remove(xiaomiDayKey(dev_, day_));
    }
    const auto from = QDateTime(day_, QTime(0, 0)).toMSecsSinceEpoch();
    const auto to = std::min(QDateTime((calendarOnly_ ? lastDay_ : day_).addDays(1), QTime(0, 0)), QDateTime::currentDateTime())
                        .toMSecsSinceEpoch();
    if (to <= from) {
        finish();
        return;
    }
    const QString path = QString("/api/xiaomi/%1?src=%2&begin=%3&end=%4")
                             .arg(cloud ? "events" : "sd", key).arg(from).arg(to)
                       + (calendarOnly_ ? "&calendar=1" : "");
    auto req = bridge.apiRequest(path);
    req.setTransferTimeout(cloud ? 25000 : 45000);
    auto *network = new QNetworkAccessManager(this);
    network->setProxy(QNetworkProxy::NoProxy);
    auto *reply = network->get(req);
    const int gen = generation_;
    connect(reply, &QNetworkReply::finished, this, [this, network, reply, gen, cloud] {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto json = QJsonDocument::fromJson(reply->readAll());
        network->deleteLater();
        if (gen != generation_ || done_)
            return;
        if (calendarOnly_ && status == 200 && json.isArray()) {
            for (const auto &entry : json.array()) {
                const auto clip = entry.toObject();
                const auto start = QDateTime::fromMSecsSinceEpoch(qint64(clip.value("start").toDouble()));
                const auto end = start.addSecs(qint64(clip.value("duration").toDouble()));
                if (start < end)
                    segs_.push_back({start, end, RecordSegment::Continuous});
            }
            finish();
            return;
        }
        if (calendarOnly_) {
            finish(tr("Не удалось получить календарь Xiaomi"));
            return;
        }
        if (status != 200 || !json.isArray() || json.array().isEmpty()) {
            if (!cloud) {
                xiaomiIndexFailed_ = status != 200 || !json.isArray();
                xiaomiSearch(true);
                return;
            }
            if (status != 200 || !json.isArray()) {
                finish(tr("Xiaomi не вернула список записей с карты памяти или из облака"));
                return;
            }
            if (xiaomiIndexFailed_)
                warning_ = tr("Камера не ответила на запрос карты памяти. Наличие записей на карте не проверено.");
            finish();
            return;
        }
        static const QRegularExpression token("^[0-9a-f]{32}$");
        auto clips = std::make_unique<QVector<XiaomiClip>>();
        for (const auto &entry : json.array()) {
            const auto o = entry.toObject();
            const qint64 start = qint64(o.value(cloud ? "createTime" : "start").toDouble());
            const QString ticket = o.value("ticket").toString();
            if (start <= 0 || !token.match(ticket).hasMatch())
                continue;
            qint64 end = cloud ? qint64(o.value("endTime").toDouble()) : 0;
            if (end <= start || end - start > 3600000) {
                const double duration = o.value("duration").toDouble();
                const qint64 elapsed = cloud && duration > 300 ? qint64(duration) : qint64(duration * 1000);
                end = start + qBound<qint64>(1000, elapsed, 3600000);
            }
            const auto beginTime = QDateTime::fromMSecsSinceEpoch(start);
            const auto endTime = QDateTime::fromMSecsSinceEpoch(end);
            clips->push_back({beginTime, endTime, ticket, cloud});
            if (!calendarOnly_) {
                auto url = XiaomiBridge::instance().apiRequest("/api/xiaomi/clip/" + ticket
                                  + (cloud ? "/index.m3u8" : "/clip.mp4")).url();
                url.setFragment(cloud ? "npt=0&localclip=1" : "npt=0&localclip=1&file=1");
                files_.push_back({beginTime, endTime, url.toString(QUrl::FullyEncoded), 0});
            }
            segs_.push_back({beginTime, endTime, cloud || o.value("motion").toBool()
                                                     ? RecordSegment::Motion : RecordSegment::Continuous});
        }
        std::sort(clips->begin(), clips->end(), [](const XiaomiClip &a, const XiaomiClip &b) { return a.start < b.start; });
        if (!calendarOnly_) {
            QMutexLocker lock(&g_xiaomiArchiveMutex);
            g_xiaomiDays.insert(xiaomiDayKey(dev_, day_), clips.release());
        }
        finish();
    });
}

void RecordSearch::request(const QString &path, const QByteArray &postBody, Cb cb)
{
    const QUrl url(QString("http://%1:%2%3").arg(dev_.host).arg(dev_.httpPort).arg(path));
    QNetworkRequest req(url);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    req.setTransferTimeout(15000);
    if (isDlink(dev_) && url.path() == "/eng/admin/adv_sdcard.cgi")
        req.setRawHeader("Referer", url.resolved(QUrl("/eng/mainFrame.cgi?nav=Setup")).toEncoded());
    // Dahua отклоняет повторно использованный nonce Digest, а QNetworkAccessManager его кэширует.
    // Поэтому на каждый запрос — свой менеджер: всегда свежий запрос-ответ авторизации.
    // Запросы освобождения Dahua должны завершиться и после удаления поиска.
    auto *nam = new QNetworkAccessManager(cb ? static_cast<QObject *>(this) : qApp);
    const QString user = dev_.user, pass = dev_.password;
    connect(nam, &QNetworkAccessManager::authenticationRequired, nam,
            [user, pass](QNetworkReply *r, QAuthenticator *auth) {
                if (r->property("authTried").toBool())
                    return; // неверный пароль — не повторяем
                r->setProperty("authTried", true);
                auth->setUser(user);
                auth->setPassword(pass);
            });
    QNetworkReply *rep;
    if (postBody.isNull()) {
        rep = nam->get(req);
    } else {
        req.setHeader(QNetworkRequest::ContentTypeHeader, "application/xml");
        rep = nam->post(req, postBody);
    }
    if (!cb) {
        connect(rep, &QNetworkReply::finished, nam, &QObject::deleteLater);
        return;
    }
    const int gen = generation_;
    connect(rep, &QNetworkReply::finished, this, [this, rep, nam, cb, gen] {
        rep->deleteLater();
        nam->deleteLater();
        if (!cb || gen != generation_)
            return;
        int http = rep->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (http == 0)
            http = -1;
        if (qEnvironmentVariableIsSet("CAMVIEWER_DEBUG") && !rep->url().path().endsWith("/log.cgi"))
        {
            fprintf(stderr, "archive: %s -> %d %s\n", qPrintable(rep->url().toString(QUrl::RemoveUserInfo)), http,
                    rep->error() ? qPrintable(rep->errorString()) : "");
            fflush(stderr);
        }
        cb(http, rep->readAll());
    });
}

void RecordSearch::dlinkSearch(const QString &hour, int pageSize)
{
    const QString date = day_.toString("yyyyMMdd");
    const QString folder = hour.isEmpty() ? date : date + "/" + hour;
    const QString path = "/eng/admin/adv_sdcard.cgi?folderpath=" + folder + "&command=video&filesperpage=" + QString::number(pageSize);
    request(path, {}, [this, date, folder, hour, pageSize](int http, const QByteArray &body) {
        if (http == 401)
            return finish(tr("D-Link: камера не приняла вход в SD Management (HTTP 401). Укажите в настройках устройства учётную запись, с которой открывается SD Management в браузере."));
        if (http == 403)
            return finish(tr("D-Link: камера запретила запрос списка файлов (HTTP 403). Проверьте доступ к SD Management под той же учётной записью в браузере."));
        if (http != 200 && http != 404)
            return finish(tr("D-Link: не удалось прочитать карту памяти (HTTP %1)").arg(http));

        const QString html = QString::fromUtf8(body);
        if (hour.isEmpty()) {
            const QRegularExpression hours(
                date + QStringLiteral(R"((?:/|%2F)([01]\d|2[0-3])\b|<a\b[^>]*>(?:\s|<[^>]+>)*?([01]\d|2[0-3])(?:\s|</[^>]+>)*?</a\s*>)"),
                QRegularExpression::CaseInsensitiveOption);
            auto matches = hours.globalMatch(html);
            while (matches.hasNext()) {
                const auto match = matches.next();
                const QString value = match.captured(1).isEmpty() ? match.captured(2) : match.captured(1);
                if (!dlinkHours_.contains(value))
                    dlinkHours_ << value;
            }
            if (http == 200 && dlinkHours_.isEmpty()) {
                if (pageSize == 100)
                    return dlinkSearch({}, 5);
                if (!html.contains("SD Management", Qt::CaseInsensitive) && !html.contains("folderpath", Qt::CaseInsensitive))
                    return finish(tr("D-Link: вместо списка записей получена другая страница (HTTP 200)"));
                // Часть прошивок формирует ссылки на часы в браузере. Проверяем папки напрямую.
                for (int h = 0; h < 24; ++h)
                    dlinkHours_ << QStringLiteral("%1").arg(h, 2, 10, QLatin1Char('0'));
            }
        } else {
            static const QRegularExpression files(R"(\b(\d{8}_\d{6}\.(?:avi|mp4))\b)",
                                                   QRegularExpression::CaseInsensitiveOption);
            const int before = dlinkFiles_.size();
            auto matches = files.globalMatch(html);
            while (matches.hasNext()) {
                const QString file = matches.next().captured(1);
                if (file.startsWith(date + "_" + hour) && !dlinkFiles_.contains(file))
                    dlinkFiles_ << file;
            }
            if (http == 200 && before == dlinkFiles_.size() && pageSize == 100)
                return dlinkSearch(hour, 5);
            if (qEnvironmentVariableIsSet("CAMVIEWER_DEBUG"))
                fprintf(stderr, "archive D-Link: %s, files=%d\n", qPrintable(folder), dlinkFiles_.size() - before);
        }
        if (!dlinkHours_.isEmpty())
            return dlinkSearch(dlinkHours_.takeFirst());

        std::sort(dlinkFiles_.begin(), dlinkFiles_.end());
        QVector<DlinkClip> clips;
        for (const auto &file : dlinkFiles_) {
            const QDateTime start = QDateTime::fromString(file.left(15), "yyyyMMdd_HHmmss");
            if (start.isValid())
                clips.push_back({start, {}, file});
        }
        for (int i = 0; i < clips.size(); ++i) {
            auto &clip = clips[i];
            // В списке D-Link есть только время начала. До проверки файла конец оцениваем по соседним записям.
            const qint64 gap = i > 0 ? clips[i - 1].start.secsTo(clip.start) : 0;
            const auto next = i + 1 < clips.size() ? clips[i + 1].start : QDateTime();
            const qint64 nextGap = next.isValid() ? clip.start.secsTo(next) : 0;
            const qint64 length = nextGap > 0 && nextGap <= 360 ? nextGap : (gap > 0 && gap <= 360 ? gap : 60);
            clip.end = clip.start.addSecs(length);
            segs_.push_back({clip.start, clip.end, RecordSegment::Continuous});
            if (!calendarOnly_)
                files_.push_back({clip.start, clip.end, clip.file, 0});
        }
        if (!calendarOnly_) {
            QMutexLocker lock(&g_dlinkMx);
            g_dlinkDays.insert(dlinkKey(dev_, day_), new QVector<DlinkClip>(std::move(clips)));
        }
        finish();
    });
}

void RecordSearch::finish(const QString &error)
{
    if (done_ && error.isEmpty() && segs_.isEmpty())
        return;
    if (isDahua(dev_) && !object_.isEmpty()) {
        const QString obj = object_;
        request("/cgi-bin/mediaFileFind.cgi?action=close&object=" + obj, {}, nullptr);
        request("/cgi-bin/mediaFileFind.cgi?action=destroy&object=" + obj, {}, nullptr);
        object_.clear();
    }
    done_ = true;
    if (error.isEmpty() && !calendarOnly_ && isDahua(dev_)) {
        QMutexLocker lock(&g_dahuaFilesMx);
        for (QDate date = day_; date <= lastDay_; date = date.addDays(1)) {
            auto starts = std::make_unique<QVector<QDateTime>>();
            for (const auto &file : files_)
                if (file.start.date() == date)
                    starts->push_back(file.start);
            std::sort(starts->begin(), starts->end());
            starts->erase(std::unique(starts->begin(), starts->end()), starts->end());
            g_dahuaFileStarts.insert(dahuaDayKey(dev_, channel_, date), starts.release());
        }
    }

    // Сортируем, обрезаем по суткам и склеиваем соседние отрезки одного типа (у Dahua файлы по часу)
    const QDateTime dayStart(day_, QTime(0, 0));
    const QDateTime dayEnd(lastDay_.addDays(1), QTime(0, 0));
    QVector<RecordSegment> v;
    QDateTime bogus; // самое раннее начало «бесконечного» отрезка
    for (auto s : segs_) {
        if (!s.start.isValid() || !s.end.isValid() || s.end <= dayStart || s.start >= dayEnd)
            continue;
        // Файлы записи — минуты или часы. Отрезок длиннее двух суток, захвативший этот день, обычно начат при
        // сбитых часах (камера без батарейки часов пишет с 2004 года до NTP): такой файл устройство играет
        // с начала для любого времени. Данные не меняем — только предупреждаем.
        if (!calendarOnly_ && s.start.secsTo(s.end) > 2 * 86400 && (!bogus.isValid() || s.start < bogus))
            bogus = s.start;
        s.start = std::max(s.start, dayStart);
        s.end = std::min(s.end, dayEnd);
        if (s.end > s.start)
            v.push_back(s);
    }
    std::sort(v.begin(), v.end(), [](const RecordSegment &a, const RecordSegment &b) { return a.start < b.start; });
    QVector<RecordSegment> merged;
    for (const auto &s : v) {
        if (!merged.isEmpty() && merged.last().kind == s.kind && s.start.toSecsSinceEpoch() - merged.last().end.toSecsSinceEpoch() <= 2) {
            merged.last().end = std::max(merged.last().end, s.end);
            continue;
        }
        merged.push_back(s);
    }
    if (bogus.isValid())
        warning_ = tr("запись на устройстве начата %1 (сбитые часы?) — воспроизведение может показывать не то время. "
                      "Проверьте время устройства и отформатируйте карту памяти")
                       .arg(bogus.toString("dd.MM.yyyy HH:mm"));
    emit finished(merged, error);
}

// ---------------- Dahua ----------------

void RecordSearch::dahuaCreate()
{
    request("/cgi-bin/mediaFileFind.cgi?action=factory.create", {}, [this](int http, const QByteArray &b) {
        const QString s = QString::fromUtf8(b).trimmed();
        if (http == 401)
            return finish(tr("Нет прав на просмотр архива (проверьте логин и пароль)"));
        if (http != 200 || !s.startsWith("result="))
            return finish(tr("Устройство не ответило на поиск записей (HTTP %1)").arg(http));
        object_ = s.mid(7).trimmed();
        dahuaFind();
    });
}

void RecordSearch::dahuaFind()
{
    const QString st = QDateTime(day_, QTime(0, 0)).toString("yyyy-MM-dd%20HH:mm:ss");
    const QString et = QDateTime(lastDay_, QTime(23, 59, 59)).toString("yyyy-MM-dd%20HH:mm:ss");
    request(QString("/cgi-bin/mediaFileFind.cgi?action=findFile&object=%1&condition.Channel=%2"
                    "&condition.StartTime=%3&condition.EndTime=%4&condition.Types[0]=dav")
                .arg(object_)
                .arg(channel_)
                .arg(st, et),
            {}, [this](int http, const QByteArray &b) {
                if (http != 200 || !b.trimmed().startsWith("OK")) {
                    // Нет записей за сутки — устройство отвечает ошибкой
                    return finish();
                }
                dahuaNext();
            });
}

void RecordSearch::dahuaNext()
{
    request(QString("/cgi-bin/mediaFileFind.cgi?action=findNextFile&object=%1&count=100").arg(object_), {},
            [this](int http, const QByteArray &b) {
                if (http != 200)
                    return finish();
                const QString text = QString::fromUtf8(b);
                static const QRegularExpression foundRe("found=(\\d+)");
                const auto fm = foundRe.match(text);
                const int found = fm.hasMatch() ? fm.captured(1).toInt() : 0;
                QMap<int, RecordSegment> items;
                QMap<int, QString> flags;
                QMap<int, ArchiveFile> files;
                static const QRegularExpression re("items\\[(\\d+)\\]\\.(\\w+)(?:\\[\\d+\\])?=([^\\r\\n]*)");
                auto it = re.globalMatch(text);
                while (it.hasNext()) {
                    const auto m = it.next();
                    const int i = m.captured(1).toInt();
                    const QString key = m.captured(2), val = m.captured(3).trimmed();
                    if (key == "StartTime")
                        items[i].start = QDateTime::fromString(val, "yyyy-MM-dd HH:mm:ss");
                    else if (key == "EndTime")
                        items[i].end = QDateTime::fromString(val, "yyyy-MM-dd HH:mm:ss");
                    else if (key == "FilePath")
                        files[i].reference = val;
                    else if (key == "Length")
                        files[i].bytes = val.toLongLong();
                    else if (key == "Flags" || key == "Events")
                        flags[i] += val + ";";
                }
                for (auto i = items.begin(); i != items.end(); ++i) {
                    RecordSegment s = i.value();
                    s.kind = dahuaKind(flags.value(i.key()));
                    segs_.push_back(s);
                    if (!calendarOnly_ && s.start.isValid() && s.end > s.start) {
                        auto file = files.value(i.key());
                        file.start = s.start;
                        file.end = s.end;
                        files_.push_back(file);
                    }
                }
                if (found >= 100 && segs_.size() < 5000)
                    dahuaNext();
                else if (found >= 100 && lastDay_ > day_)
                    finish(tr("Достигнут предел записей за период"));
                else
                    finish();
            });
}

// ---------------- Hikvision ----------------

namespace {
QByteArray hikSearchBody(const QString &id, int track, const QDateTime &from, const QDateTime &to, int max, int position)
{
    return QString("<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                   "<CMSearchDescription><searchID>%1</searchID>"
                   "<trackList><trackID>%2</trackID></trackList>"
                   "<timeSpanList><timeSpan><startTime>%3</startTime><endTime>%4</endTime></timeSpan></timeSpanList>"
                   "<maxResults>%5</maxResults><searchResultPostion>%6</searchResultPostion>"
                   "<metadataList><metadataDescriptor>//recordType.meta.std-cgi.com</metadataDescriptor></metadataList>"
                   "</CMSearchDescription>")
        .arg(id)
        .arg(track)
        .arg(from.toString("yyyy-MM-ddTHH:mm:ssZ"), to.toString("yyyy-MM-ddTHH:mm:ssZ"))
        .arg(max)
        .arg(position)
        .toUtf8();
}
} // namespace

// Часы и часовой пояс устройства: /ISAPI/System/time → localTime «2026-11-15T16:59:32+03:00»
// (или timeZone в записи POSIX: «CST-3:00:00» = UTC+3)
void RecordSearch::hikProbe()
{
    hikChecked_ = true;
    bool known;
    {
        QMutexLocker l(&g_hikMx);
        known = g_hikShift.contains(hikKey(dev_));
    }
    if (known)
        return hikSearch(0);
    request("/ISAPI/System/time", QByteArray(), [this](int http, const QByteArray &b) {
        const QString xml = QString::fromUtf8(b);
        const QString lt = xmlValue(xml, "localTime");
        bool haveOff = false;
        int off = 0;
        static const QRegularExpression offRe("([+-])(\\d{1,2}):?(\\d{2})$");
        const auto m = offRe.match(lt.mid(19));
        if (lt.size() > 19 && m.hasMatch()) {
            off = (m.captured(2).toInt() * 3600 + m.captured(3).toInt() * 60) * (m.captured(1) == "-" ? -1 : 1);
            haveOff = true;
        } else {
            static const QRegularExpression tzRe("^[A-Za-z]+([+-]?)(\\d{1,2})(?::(\\d{2}))?");
            const auto t = tzRe.match(xmlValue(xml, "timeZone"));
            if (t.hasMatch()) {
                off = -(t.captured(2).toInt() * 3600 + t.captured(3).toInt() * 60) * (t.captured(1) == "-" ? -1 : 1);
                haveOff = true;
            }
        }
        hikNow_ = QDateTime::fromString(lt.left(19), "yyyy-MM-ddTHH:mm:ss");
        hikOff_ = off;
        if (http != 200 || !haveOff || !hikNow_.isValid())
            return hikSearch(0); // время устройства неизвестно — как раньше (местное)
        if (qAbs(off) < 1800) { // пояс UTC (или почти) — разницы нет
            {
                QMutexLocker l(&g_hikMx);
                g_hikShift.insert(hikKey(dev_), 0);
            }
            return hikSearch(0);
        }
        hikProbeSearch(0);
    });
}

// Идущая сейчас запись заканчивается «сейчас»: по тому, как устройство написало её конец (местное время или UTC),
// видно, как оно понимает время. Окно 1 — от местного «сейчас», окно 2 — от UTC «сейчас», оба до завтра:
// в любом толковании одно из них захватывает текущую запись. Не пишет сейчас — не определить, остаётся «местное».
void RecordSearch::hikProbeSearch(int step)
{
    const QDateTime from = hikNow_.addSecs(-600 - (step ? hikOff_ : 0));
    const QDateTime to = hikNow_.addSecs(86400 + qAbs(hikOff_));
    const QByteArray body = hikSearchBody(QUuid::createUuid().toString(QUuid::WithoutBraces).toUpper(),
                                          channel_ * 100 + 1, from, to, 50, 0);
    request("/ISAPI/ContentMgmt/search", body, [this, step](int http, const QByteArray &b) {
        QDateTime last;
        QXmlStreamReader xml(b);
        while (!xml.atEnd()) {
            xml.readNext();
            if (xml.isStartElement() && xml.name() == QLatin1String("endTime")) {
                const QDateTime e = hikTime(xml.readElementText().trimmed());
                if (e.isValid() && (!last.isValid() || e > last))
                    last = e;
            }
        }
        bool found = false;
        int shift = 0;
        if (last.isValid()) {
            if (qAbs(last.secsTo(hikNow_)) < 900) {
                found = true;
            } else if (qAbs(last.secsTo(hikNow_.addSecs(-hikOff_))) < 900) {
                found = true;
                shift = hikOff_;
            }
        }
        if (!found && step == 0 && http == 200)
            return hikProbeSearch(1);
        if (found) {
            QMutexLocker l(&g_hikMx);
            g_hikShift.insert(hikKey(dev_), shift);
        }
        if (qEnvironmentVariableIsSet("CAMVIEWER_DEBUG"))
            fprintf(stderr, "hikvision %s: время ISAPI — %s\n", qPrintable(dev_.host),
                    !found ? "не определено (нет текущей записи), считаем местным" : shift ? "UTC" : "местное");
        hikSearch(0);
    });
}

void RecordSearch::hikCalendar()
{
    const QByteArray body = QString("<trackDailyParam version=\"2.0\" xmlns=\"http://www.hikvision.com/ver20/XMLSchema\">"
                                    "<year>%1</year><monthOfYear>%2</monthOfYear></trackDailyParam>")
                                .arg(day_.year()).arg(day_.month()).toUtf8();
    request(QString("/ISAPI/ContentMgmt/record/tracks/%1/dailyDistribution").arg(channel_), body,
            [this](int http, const QByteArray &xml) {
        if (http == 401 || http == 403)
            return finish(tr("Hikvision: нет доступа к календарю (HTTP %1)").arg(http));
        QXmlStreamReader r(xml);
        if (http != 200 || !r.readNextStartElement() || r.name() != QLatin1String("trackDailyDistribution"))
            return hikSearch(0);
        while (!r.atEnd()) {
            r.readNext();
            if (!r.isStartElement() || r.name() != QLatin1String("day"))
                continue;
            int number = 0;
            bool recorded = false;
            while (r.readNextStartElement()) {
                if (r.name() == QLatin1String("dayOfMonth"))
                    number = r.readElementText().toInt();
                else if (r.name() == QLatin1String("record")) {
                    const QString value = r.readElementText().trimmed();
                    recorded = value == "true" || value == "1";
                } else
                    r.skipCurrentElement();
            }
            const QDate date(day_.year(), day_.month(), number);
            if (recorded && date.isValid())
                segs_.push_back({QDateTime(date, QTime(0, 0)), QDateTime(date.addDays(1), QTime(0, 0))});
        }
        if (r.hasError() || segs_.isEmpty()) {
            segs_.clear();
            // Некоторые камеры возвращают пустой календарь, хотя поиск по записям работает.
            return hikSearch(0);
        }
        finish();
    });
}

void RecordSearch::hikSearch(int position, bool subStream)
{
    if (!hikChecked_ && position == 0)
        return hikProbe();
    if (searchId_.isEmpty() || position == 0)
        searchId_ = QUuid::createUuid().toString(QUuid::WithoutBraces).toUpper();
    const int shift = hikShift(dev_);
    const int track = channel_ * 100 + (subStream ? 2 : 1);
    const QDateTime start(day_, QTime(0, 0)), end(lastDay_.addDays(1), QTime(0, 0));
    const auto body = hikSearchBody(searchId_, track, start.addSecs(-shift), end.addSecs(-shift - 1), 100, position);
    request("/ISAPI/ContentMgmt/search", body, [this, position, shift, subStream, track, start, end](int http, const QByteArray &b) {
        if (http == 401 || http == 403)
            return finish(tr("Нет прав на просмотр архива (проверьте логин и пароль)"));
        if (subStream && (http == 400 || http == 404))
            return finish();
        if (http != 200)
            return finish(tr("Устройство не ответило на поиск записей (HTTP %1)").arg(http));

        QXmlStreamReader xml(b);
        if (!xml.readNextStartElement() || xml.name() != QLatin1String("CMSearchResult"))
            return finish(tr("Hikvision: устройство вернуло неизвестный ответ на поиск записей"));
        int count = 0;
        QString status, response, uri, meta;
        RecordSegment segment;
        bool item = false;
        QVector<HikUri> uris;
        while (!xml.atEnd()) {
            xml.readNext();
            if (xml.isStartElement()) {
                const auto name = xml.name();
                if (name == QLatin1String("responseStatusStrg"))
                    status = xml.readElementText().trimmed();
                else if (name == QLatin1String("responseStatus"))
                    response = xml.readElementText().trimmed();
                else if (name == QLatin1String("searchMatchItem")) {
                    item = true;
                    segment = {};
                    uri.clear();
                    meta.clear();
                } else if (item && name == QLatin1String("startTime"))
                    segment.start = hikTime(xml.readElementText().trimmed()).addSecs(shift);
                else if (item && name == QLatin1String("endTime"))
                    segment.end = hikTime(xml.readElementText().trimmed()).addSecs(shift);
                else if (item && name == QLatin1String("playbackURI"))
                    uri = xml.readElementText().trimmed();
                else if (item && name == QLatin1String("metadataDescriptor"))
                    meta += xml.readElementText().toLower();
            } else if (xml.isEndElement() && xml.name() == QLatin1String("searchMatchItem")) {
                item = false;
                ++count;
                if (!segment.start.isValid() || !segment.end.isValid() || segment.end <= segment.start ||
                    segment.end <= start || segment.start >= end)
                    continue;
                segment.kind = meta.contains("motion") || meta.contains("vmd") ? RecordSegment::Motion
                             : meta.contains("alarm") ? RecordSegment::Alarm
                             : meta.contains("manual") ? RecordSegment::Manual : RecordSegment::Continuous;
                segs_.push_back(segment);
                if (!calendarOnly_ && uri.startsWith("rtsp://", Qt::CaseInsensitive)) {
                    QUrl address(uri);
                    address.setUserInfo({});
                    files_.push_back({segment.start, segment.end, address.toString(QUrl::FullyEncoded),
                                      QUrlQuery(address).queryItemValue("size").toLongLong()});
                }
                uris.push_back({segment.start, segment.end,
                                uri.startsWith("rtsp://", Qt::CaseInsensitive) ? uri : QString(), track});
            }
        }
        if (xml.hasError())
            return finish(tr("Hikvision: ошибка разбора ответа поиска записей"));
        if (!calendarOnly_) {
            QMutexLocker lock(&g_hikMx);
            const auto key = hikUriKey(dev_, channel_, day_);
            auto *list = position == 0 ? nullptr : g_hikUris.object(key);
            if (list)
                *list += uris;
            else
                g_hikUris.insert(key, new QVector<HikUri>(std::move(uris)));
        }
        const bool more = status.compare("MORE", Qt::CaseInsensitive) == 0;
        const bool empty = status.compare("NO MATCHES", Qt::CaseInsensitive) == 0;
        if (more && count > 0 && segs_.size() < 5000)
            hikSearch(position + count, subStream);
        else if (more && lastDay_ > day_)
            finish(tr("Достигнут предел записей за период"));
        else if (segs_.isEmpty() && !subStream && (response != "false" || empty))
            hikSearch(0, true);
        else if (response == "false" && !empty && !subStream)
            finish(tr("Hikvision: устройство отклонило поиск записей"));
        else
            finish();
    });
}


// ---------------- Uniview / ONVIF Profile G ----------------
//
// 1. GetServices — адрес службы поиска (ver10/search).
// 2. FindRecordings + GetRecordingSearchResults — записи (Recording) устройства; запись канала N —
//    с токеном, оканчивающимся на N, иначе N-я по порядку.
// 3. FindEvents за сутки по этой записи + GetEventSearchResults — события RecordingHistory
//    (IsDataPresent = true/false): из них отрезки записи. Нет событий — вся запись канала (от и до) в пределах суток.
// Время ONVIF — UTC, на шкале — местное.

namespace {

const char kSearchNs[] = "http://www.onvif.org/ver10/search/wsdl";

QString onvifUtc(const QDateTime &t) { return t.toUTC().toString("yyyy-MM-ddTHH:mm:ssZ"); }

QDateTime fromOnvif(const QString &s)
{
    const QString v = s.trimmed();
    QDateTime t = QDateTime::fromString(v, Qt::ISODate);
    if (t.isValid() && t.timeSpec() == Qt::LocalTime)
        t.setTimeSpec(Qt::UTC); // без пояса — по стандарту ONVIF это UTC
    return t.isValid() ? t.toLocalTime() : t;
}

QString xmlFirst(const QByteArray &xml, const QString &name)
{
    QXmlStreamReader r(xml);
    while (!r.atEnd())
        if (r.readNext() == QXmlStreamReader::StartElement && r.name() == name)
            return r.readElementText(QXmlStreamReader::IncludeChildElements).trimmed();
    return QString();
}

} // namespace

void RecordSearch::onvifCall(const QString &url, const QString &body, std::function<void(bool, const QByteArray &)> cb)
{
    if (!onvif_)
        return;
    const int gen = generation_;
    onvif_->call(url, body, true, [this, gen, cb](bool ok, const QByteArray &xml, const QString &) {
        if (gen != generation_ || done_)
            return;
        cb(ok, xml);
    });
}

void RecordSearch::onvifSearch()
{
    onvif_ = new OnvifClient(this);
    onvif_->setTarget(dev_.host, dev_.httpPort, dev_.user, dev_.password);
    searchUrl_.clear();
    replayUrl_.clear();
    if (isTiandy(dev_) && !calendarOnly_) {
        QMutexLocker lock(&g_tiandyReplayMx);
        g_tiandyReplay.remove(tiandyReplayKey(dev_, channel_));
    }
    recToken_.clear();
    searchId_.clear();
    states_.clear();
    recFrom_ = recTo_ = QDateTime();
    const int gen = generation_;
    onvif_->syncClock([this, gen](const QByteArray &) {
        if (gen != generation_ || done_)
            return;
        onvifCall(onvif_->deviceServiceUrl(),
                  "<GetServices xmlns=\"http://www.onvif.org/ver10/device/wsdl\"><IncludeCapability>false</IncludeCapability></GetServices>",
                  [this](bool ok, const QByteArray &xml) {
                      if (!ok)
                          return finish(tr("Устройство не ответило по ONVIF (проверьте порт HTTP и пользователя ONVIF)"));
                      QXmlStreamReader r(xml);
                      QString ns, addr;
                      while (!r.atEnd()) {
                          r.readNext();
                          if (r.isStartElement() && r.name() == QLatin1String("Namespace")) {
                              ns = r.readElementText().trimmed();
                          } else if (r.isStartElement() && r.name() == QLatin1String("XAddr")) {
                              addr = r.readElementText().trimmed();
                          } else if (r.isEndElement() && r.name() == QLatin1String("Service")) {
                              if (ns.contains("ver10/search/wsdl"))
                                  searchUrl_ = onvif_->fixedUrl(addr);
                              else if (ns.contains("ver10/replay/wsdl"))
                                  replayUrl_ = onvif_->fixedUrl(addr);
                              ns.clear();
                              addr.clear();
                          }
                      }
                      if (searchUrl_.isEmpty())
                          return finish(tr("Устройство не поддерживает поиск записей по ONVIF (Profile G). "
                                           "Шкала недоступна, воспроизведение — щелчком по шкале"));
                      onvifFindRecordings();
                  });
    });
}

void RecordSearch::onvifFindRecordings()
{
    onvifCall(searchUrl_,
              QString("<FindRecordings xmlns=\"%1\"><Scope/><KeepAliveTime>PT10S</KeepAliveTime></FindRecordings>").arg(kSearchNs),
              [this](bool ok, const QByteArray &xml) {
                  searchId_ = ok ? xmlFirst(xml, "SearchToken") : QString();
                  if (searchId_.isEmpty())
                      return finish(tr("Поиск записей по ONVIF не удался"));
                  recs_.clear();
                  onvifRecordingResults(0);
              });
}

void RecordSearch::onvifRecordingResults(int round)
{
    onvifCall(searchUrl_,
              QString("<GetRecordingSearchResults xmlns=\"%1\"><SearchToken>%2</SearchToken><MinResults>1</MinResults>"
                      "<MaxResults>100</MaxResults><WaitTime>PT5S</WaitTime></GetRecordingSearchResults>")
                  .arg(kSearchNs, searchId_.toHtmlEscaped()),
              [this, round](bool ok, const QByteArray &xml) {
                  if (!ok)
                      return finish(tr("Поиск записей по ONVIF не удался"));
                  // RecordingInformation: RecordingToken, EarliestRecording, LatestRecording
                  QXmlStreamReader r(xml);
                  OnvifRec cur;
                  bool in = false;
                  QString state;
                  while (!r.atEnd()) {
                      r.readNext();
                      if (r.isStartElement()) {
                          const auto n = r.name();
                          if (n == QLatin1String("RecordingInformation")) {
                              in = true;
                              cur = OnvifRec();
                          } else if (in && n == QLatin1String("RecordingToken") && cur.token.isEmpty()) {
                              cur.token = r.readElementText().trimmed();
                          } else if (in && n == QLatin1String("SourceId")) {
                              cur.sourceId = r.readElementText().trimmed();
                          } else if (in && n == QLatin1String("EarliestRecording")) {
                              cur.from = fromOnvif(r.readElementText());
                          } else if (in && n == QLatin1String("LatestRecording")) {
                              cur.to = fromOnvif(r.readElementText());
                          } else if (n == QLatin1String("SearchState")) {
                              state = r.readElementText().trimmed();
                          }
                      } else if (r.isEndElement() && r.name() == QLatin1String("RecordingInformation")) {
                          in = false;
                          if (!cur.token.isEmpty())
                              recs_.push_back(cur);
                      }
                  }
                  if (state != "Completed" && round < 20)
                      return onvifRecordingResults(round + 1);
                  onvifEnd(searchId_);
                  searchId_.clear();
                  if (recs_.isEmpty())
                      return finish(tr("На устройстве нет записей"));
                  // Запись канала: токен оканчивается номером канала, иначе по порядку
                  static const QRegularExpression tail("(\\d+)\\D*$");
                  int pick = -1;
                  if (isTiandy(dev_)) {
                      const int idx = channel_ - dev_.firstChannel;
                      const auto source = idx >= 0 && idx < dev_.onvifUris.size()
                          ? dev_.onvifUris[idx].sourceToken : QString();
                      // The recording SourceId is a URI on some NVRs, or just a VideoSource token.
                      if (!source.isEmpty()) {
                          for (int i = 0; i < recs_.size(); ++i) {
                              const auto id = recs_[i].sourceId;
                              if (id == source || QUrl(id).path().section('/', -1) == source ||
                                  recs_[i].token == source) {
                                  if (pick >= 0)
                                      return finish(tr("TIANDY: ambiguous recording source"));
                                  pick = i;
                              }
                          }
                      }
                      // Older saved ONVIF profiles have no source token. Use numbered recording tokens
                      // only if all channels are present and numbering is a complete, unique range.
                      const bool explicitIds = std::any_of(recs_.cbegin(), recs_.cend(),
                          [](const OnvifRec &rec) { return !rec.sourceId.isEmpty(); });
                      if (pick < 0 && (source.isEmpty() || !explicitIds) &&
                          recs_.size() == dev_.channels && dev_.channels > 0) {
                          QMap<int, int> numbers;
                          for (int i = 0; i < recs_.size(); ++i) {
                              const auto m = tail.match(recs_[i].token);
                              if (!m.hasMatch() || numbers.contains(m.captured(1).toInt())) {
                                  numbers.clear();
                                  break;
                              }
                              numbers.insert(m.captured(1).toInt(), i);
                          }
                          if (numbers.size() == dev_.channels) {
                              const int first = numbers.firstKey();
                              if ((first == 0 || first == 1) &&
                                  numbers.lastKey() - first + 1 == dev_.channels)
                                  pick = numbers.value(idx + first, -1);
                          }
                      }
                      if (pick < 0)
                          return finish(tr("TIANDY: cannot map recording to channel %1; refresh ONVIF device profiles").arg(channel_));
                  } else {
                  for (int i = 0; i < recs_.size() && pick < 0; ++i) {
                      const auto m = tail.match(recs_[i].token);
                      if (m.hasMatch() && m.captured(1).toInt() == channel_)
                          pick = i;
                  }
                  if (pick < 0 && channel_ >= 1 && channel_ <= recs_.size())
                      pick = channel_ - 1;
                  }
                  if (pick < 0)
                      return finish(tr("Запись канала %1 на устройстве не найдена").arg(channel_));
                  recToken_ = recs_[pick].token;
                  recFrom_ = recs_[pick].from;
                  recTo_ = recs_[pick].to;
                  if (isTiandy(dev_) && !calendarOnly_)
                      onvifGetReplayUri();
                  else
                      onvifFindEvents();
              });
}

void RecordSearch::onvifGetReplayUri()
{
    if (replayUrl_.isEmpty())
        return finish(tr("TIANDY: recorder does not advertise ONVIF Replay service"));
    onvifCall(replayUrl_,
              QString("<GetReplayUri xmlns=\"http://www.onvif.org/ver10/replay/wsdl\">"
                      "<StreamSetup><Stream xmlns=\"http://www.onvif.org/ver10/schema\">RTP-Unicast</Stream>"
                      "<Transport xmlns=\"http://www.onvif.org/ver10/schema\"><Protocol>RTSP</Protocol></Transport>"
                      "</StreamSetup><RecordingToken>%1</RecordingToken></GetReplayUri>")
                  .arg(recToken_.toHtmlEscaped()),
              [this](bool ok, const QByteArray &xml) {
                  QUrl u(ok ? xmlFirst(xml, "Uri") : QString(), QUrl::StrictMode);
                  if (!u.isValid() || (u.scheme() != "rtsp" && u.scheme() != "rtsps") || u.host().isEmpty())
                      return finish(tr("TIANDY: GetReplayUri did not return a valid RTSP archive URL"));
                  // A recorder can advertise an internal address. Use only its configured host.
                  u.setHost(dev_.host);
                  if (u.port() < 0)
                      u.setPort(dev_.rtspPort);
                  u.setUserInfo(QString());
                  u.setFragment(QString());
                  {
                      QMutexLocker lock(&g_tiandyReplayMx);
                      g_tiandyReplay.insert(tiandyReplayKey(dev_, channel_), new QUrl(u));
                  }
                  onvifFindEvents();
              });
}

void RecordSearch::onvifFindEvents()
{
    const QDateTime from(day_, QTime(0, 0)), to(lastDay_.addDays(1), QTime(0, 0));
    onvifCall(searchUrl_,
              QString("<FindEvents xmlns=\"%1\"><StartPoint>%2</StartPoint><EndPoint>%3</EndPoint>"
                      "<Scope><IncludedRecordings xmlns=\"http://www.onvif.org/ver10/schema\">%4</IncludedRecordings></Scope>"
                      "<SearchFilter/><IncludeStartState>true</IncludeStartState><KeepAliveTime>PT10S</KeepAliveTime></FindEvents>")
                  .arg(kSearchNs, onvifUtc(from), onvifUtc(to), recToken_.toHtmlEscaped()),
              [this](bool ok, const QByteArray &xml) {
                  searchId_ = ok ? xmlFirst(xml, "SearchToken") : QString();
                  onvifEventResults(searchId_.isEmpty() ? -1 : 0); // событий нет — по границам записи
              });
}

void RecordSearch::onvifBuildSegments()
{
    const QDateTime dayStart(day_, QTime(0, 0)), dayEnd(lastDay_.addDays(1), QTime(0, 0));
    std::sort(states_.begin(), states_.end(),
              [](const QPair<QDateTime, bool> &a, const QPair<QDateTime, bool> &b) { return a.first < b.first; });
    auto add = [this](const QDateTime &a, const QDateTime &b) {
        RecordSegment s;
        s.start = a;
        s.end = b;
        segs_.push_back(s);
    };
    if (states_.isEmpty()) {
        if (lastDay_ > day_)
            return finish(tr("Устройство не прислало интервалы записей за период"));
        // Событий нет: запись канала целиком (от и до), обрежется по суткам
        if (recFrom_.isValid() && recTo_.isValid() && recTo_ > dayStart && recFrom_ < dayEnd)
            add(recFrom_, recTo_);
    } else {
        QDateTime start;
        bool first = true;
        for (const auto &st : states_) {
            if (first && !st.second && recFrom_.isValid() && recFrom_ < st.first)
                add(std::max(recFrom_, dayStart), st.first); // запись шла с прошлых суток
            first = false;
            if (st.second && !start.isValid()) {
                start = st.first;
            } else if (!st.second && start.isValid()) {
                add(start, st.first);
                start = QDateTime();
            }
        }
        if (start.isValid()) // идёт до сих пор / до конца суток
            add(start, recTo_.isValid() && recTo_ > start ? std::min(recTo_, dayEnd) : dayEnd);
    }
    finish();
}

void RecordSearch::onvifEventResults(int round)
{
    if (round < 0)
        return onvifBuildSegments();
    onvifCall(searchUrl_,
              QString("<GetEventSearchResults xmlns=\"%1\"><SearchToken>%2</SearchToken><MinResults>1</MinResults>"
                      "<MaxResults>200</MaxResults><WaitTime>PT5S</WaitTime></GetEventSearchResults>")
                  .arg(kSearchNs, searchId_.toHtmlEscaped()),
              [this, round](bool ok, const QByteArray &xml) {
                  if (!ok) {
                      onvifEnd(searchId_);
                      searchId_.clear();
                      return onvifBuildSegments();
                  }
                  // Result: Time, Event (Topic …RecordingHistory/Recording|Track/State, SimpleItem IsDataPresent)
                  QXmlStreamReader r(xml);
                  QString state, topic, time, present;
                  bool in = false;
                  while (!r.atEnd()) {
                      r.readNext();
                      if (r.isStartElement()) {
                          const auto n = r.name();
                          if (n == QLatin1String("Result")) {
                              in = true;
                              topic.clear();
                              time.clear();
                              present.clear();
                          } else if (in && n == QLatin1String("Time") && time.isEmpty()) {
                              time = r.readElementText().trimmed();
                          } else if (in && n == QLatin1String("Topic")) {
                              topic = r.readElementText().trimmed();
                          } else if (in && n == QLatin1String("SimpleItem") &&
                                     r.attributes().value("Name") == QLatin1String("IsDataPresent")) {
                              present = r.attributes().value("Value").toString();
                          } else if (n == QLatin1String("SearchState")) {
                              state = r.readElementText().trimmed();
                          }
                      } else if (r.isEndElement() && r.name() == QLatin1String("Result")) {
                          in = false;
                          if (!present.isEmpty() && topic.contains("RecordingHistory", Qt::CaseInsensitive)) {
                              const QDateTime t = fromOnvif(time);
                              if (t.isValid())
                                  states_.push_back({t, present.compare("true", Qt::CaseInsensitive) == 0});
                          }
                      }
                  }
                  if (state != "Completed" && round < 50 && states_.size() < 20000)
                      return onvifEventResults(round + 1);
                  onvifEnd(searchId_);
                  searchId_.clear();
                  if (lastDay_ > day_ && state != "Completed")
                      return finish(tr("Достигнут предел записей за период"));
                  onvifBuildSegments();
              });
}

void RecordSearch::onvifEnd(const QString &token)
{
    if (!onvif_ || token.isEmpty() || searchUrl_.isEmpty())
        return;
    onvif_->call(searchUrl_,
                 QString("<EndSearch xmlns=\"%1\"><SearchToken>%2</SearchToken></EndSearch>").arg(kSearchNs, token.toHtmlEscaped()),
                 true, [](bool, const QByteArray &, const QString &) {});
}

// ---------------- TRASSIR Server (SDK) ----------------
// Запросы блокирующие (HTTPS через FFmpeg) — в отдельном потоке, результат возвращается в поток интерфейса.

void RecordSearch::xmeyeSearch()
{
    auto stop = std::make_shared<std::atomic<bool>>(false);
    trassirStop_ = stop; // тот же флаг отмены, что у TRASSIR
    const int gen = generation_;
    const DeviceInfo dev = dev_;
    const int ch = channel_;
    const QDate day = day_, lastDay = lastDay_;
    QPointer<RecordSearch> self(this);
    std::thread([self, stop, gen, dev, ch, day, lastDay] {
        QString err;
        const auto ranges = Xmeye::recordedDay(dev, ch, day, &err, stop.get(), lastDay); // DVRIP, блокирующий
        if (stop->load())
            return;
        QMetaObject::invokeMethod(qApp, [self, gen, ranges, err] {
            if (!self || self->generation_ != gen || self->done_)
                return;
            for (const auto &r : ranges) {
                RecordSegment s;
                s.start = r.start;
                s.end = r.end;
                if (r.kind == Xmeye::Recording::Motion)
                    s.kind = RecordSegment::Motion;
                else if (r.kind == Xmeye::Recording::Alarm)
                    s.kind = RecordSegment::Alarm;
                self->segs_.push_back(s);
                if (!self->calendarOnly_)
                    self->files_.push_back({s.start, s.end, {}, 0});
            }
            self->finish(ranges.isEmpty() ? err : QString());
        });
    }).detach();
}

// CamHi: папки карты памяти /sd/<день>/record*/ по HTTP (блокирующе, в отдельном потоке)
void RecordSearch::hichipSearch()
{
    auto stop = std::make_shared<std::atomic<bool>>(false);
    trassirStop_ = stop;
    const int gen = generation_;
    const DeviceInfo dev = dev_;
    const QDate day = day_;
    QPointer<RecordSearch> self(this);
    std::thread([self, stop, gen, dev, day] {
        QString err;
        // Файл, начатый до полуночи, лежит в папке предыдущего дня
        QVector<HiChip::File> files = HiChip::recordedDay(dev, day.addDays(-1), &err, stop.get());
        files += HiChip::recordedDay(dev, day, &err, stop.get());
        if (stop->load())
            return;
        QMetaObject::invokeMethod(qApp, [self, gen, files, err] {
            if (!self || self->generation_ != gen || self->done_)
                return;
            for (const auto &f : files) {
                RecordSegment s;
                s.start = f.start;
                s.end = f.end;
                s.kind = f.alarm ? RecordSegment::Alarm : RecordSegment::Continuous;
                self->segs_.push_back(s);
                if (!self->calendarOnly_)
                    self->files_.push_back({s.start, s.end, f.path, 0});
            }
            self->finish(files.isEmpty() ? err : QString());
        });
    }).detach();
}

// Сервер ЕЦХД (2-й тип): getarchiveranges — отрезки архива (блокирующий HTTP — в отдельном потоке)
void RecordSearch::echdSearch()
{
    auto stop = std::make_shared<std::atomic<bool>>(false);
    trassirStop_ = stop;
    const int gen = generation_;
    const DeviceInfo dev = dev_;
    const int ch = channel_;
    const QDate day = day_, lastDay = lastDay_;
    QPointer<RecordSearch> self(this);
    std::thread([self, stop, gen, dev, ch, day, lastDay] {
        QString err;
        const auto ranges = Echd::recordedDay(dev, ch, day, &err, stop.get(), lastDay);
        if (stop->load())
            return;
        QMetaObject::invokeMethod(qApp, [self, gen, ranges, err] {
            if (!self || self->generation_ != gen || self->done_)
                return;
            for (const auto &r : ranges) {
                RecordSegment s;
                s.start = r.first;
                s.end = r.second;
                self->segs_.push_back(s);
            }
            self->finish(ranges.isEmpty() ? err : QString());
        });
    }).detach();
}

// EverFocus: готового списка записей нет — пробы воспроизведения раз в час с уточнением разрывов, плюс события
// Search.cgi (блокирующе, ~10 с, в отдельном потоке; прошедшие сутки запоминаются до перезапуска)
void RecordSearch::everfocusSearch()
{
    auto stop = std::make_shared<std::atomic<bool>>(false);
    trassirStop_ = stop;
    const int gen = generation_;
    const DeviceInfo dev = dev_;
    const int ch = channel_;
    const QDate day = day_;
    QPointer<RecordSearch> self(this);
    std::thread([self, stop, gen, dev, ch, day] {
        QString err;
        const QVector<Everfocus::Span> spans = Everfocus::recordedDay(dev, ch, day, &err, stop.get());
        if (stop->load())
            return;
        QMetaObject::invokeMethod(qApp, [self, gen, spans, err] {
            if (!self || self->generation_ != gen || self->done_)
                return;
            for (const auto &sp : spans) {
                RecordSegment s;
                s.start = sp.from;
                s.end = sp.to;
                s.kind = sp.kind == Everfocus::Span::Alarm    ? RecordSegment::Alarm
                         : sp.kind == Everfocus::Span::Motion ? RecordSegment::Motion
                                                              : RecordSegment::Continuous;
                self->segs_.push_back(s);
            }
            self->finish(spans.isEmpty() ? err : QString());
        });
    }).detach();
}

void RecordSearch::trassirSearch()
{
    auto stop = std::make_shared<std::atomic<bool>>(false);
    trassirStop_ = stop;
    const int gen = generation_;
    const DeviceInfo dev = dev_;
    const int ch = channel_;
    const QDate day = day_, lastDay = lastDay_;
    QPointer<RecordSearch> self(this);
    std::thread([self, stop, gen, dev, ch, day, lastDay] {
        QString err;
        const auto ranges = Trassir::recordedDay(dev, ch, day, &err, stop.get(), lastDay);
        if (stop->load())
            return;
        QMetaObject::invokeMethod(qApp, [self, gen, ranges, err] {
            if (!self || self->generation_ != gen || self->done_)
                return;
            for (const auto &r : ranges) {
                RecordSegment s;
                s.start = r.first;
                s.end = r.second;
                self->segs_.push_back(s);
            }
            self->finish(err);
        });
    }).detach();
}

// Журнал регистратора. Отображаем только время, тип и номер канала, без реквизитов и содержимого настроек.
void RecordSearch::closeLog()
{
    if (logToken_.isEmpty()) return;
    request("/cgi-bin/log.cgi?action=stopFind&token=" + logToken_, {}, nullptr);
    logToken_.clear();
}

void RecordSearch::finishLog(QString error)
{
    closeLog();
    auto callback = std::move(logCallback_);
    if (callback) callback(std::move(logs_), error);
}

void RecordSearch::readLog(const DeviceInfo &device, QDate day, LogCallback callback)
{
    cancel();
    dev_ = device;
    day_ = day;
    logs_.clear();
    logCallback_ = std::move(callback);
    searchId_ = QUuid::createUuid().toString(QUuid::WithoutBraces);
    if (isHik(dev_)) return logPage();
    if (!isDahua(dev_)) return finishLog(tr("Для этого устройства чтение журнала пока не поддерживается"));
    const auto date = day.toString("yyyy-MM-dd");
    // Ответ с токеном может прийти уже после закрытия диалога. В этом случае сразу освобождаем поиск.
    auto *op = new RecordSearch(qApp);
    op->dev_ = dev_;
    op->request("/cgi-bin/log.cgi?action=startFind&condition.StartTime=" + date +
            "%2000:00:00&condition.EndTime=" + date + "%2023:59:59", {},
            [op,owner=QPointer<RecordSearch>(this),gen=generation_](int http, const QByteArray &data) {
        op->deleteLater();
        if (http == 200)
            op->logToken_ = QRegularExpression(R"((?:^|\n)token=(\d+))").match(QString::fromUtf8(data)).captured(1);
        if (!owner || gen != owner->generation_) return;
        if (http == 401 || http == 403) return owner->finishLog(tr("Нет доступа к журналу устройства"));
        if (op->logToken_.isEmpty()) return owner->finishLog(tr("Не удалось открыть журнал Dahua (HTTP %1)").arg(http));
        owner->logToken_.swap(op->logToken_);
        owner->logPage();
    });
}

void RecordSearch::logPage()
{
    const bool hik = isHik(dev_);
    const int shift = hik ? hikShift(dev_) : 0;
    QByteArray xml;
    QString path;
    if (hik) {
        const auto start = QDateTime(day_, QTime(0,0)).addSecs(-shift);
        path = "/ISAPI/ContentMgmt/logSearch";
        xml = QString("<CMSearchDescription version=\"2.0\" xmlns=\"http://www.isapi.org/ver20/XMLSchema\">"
            "<searchID>%1</searchID><timeSpanList><timeSpan><startTime>%2</startTime><endTime>%3</endTime>"
            "</timeSpan></timeSpanList><metaId>log.std-cgi.com</metaId><searchResultPostion>%4</searchResultPostion>"
            "<maxResults>100</maxResults></CMSearchDescription>")
            .arg(searchId_, start.toString("yyyy-MM-ddTHH:mm:ssZ"), start.addDays(1).addSecs(-1).toString("yyyy-MM-ddTHH:mm:ssZ"))
            .arg(logs_.size()).toUtf8();
    } else {
        path = "/cgi-bin/log.cgi?action=doFind&token=" + logToken_ + "&count=100";
    }
    request(path, xml, [this,hik,shift](int http, const QByteArray &data) {
        if (http == 401 || http == 403) {
            // Не отправляем уже отвергнутые учётные данные повторно.
            if (http == 401) logToken_.clear();
            return finishLog(tr("Нет доступа к журналу устройства"));
        }
        if (http != 200) return finishLog(tr("Не удалось получить журнал (HTTP %1)").arg(http));
        QVector<LogEntry> page;
        bool more = false;
        const auto invalid = tr("Устройство вернуло неизвестный формат журнала");
        if (hik) {
            QXmlStreamReader reader(data);
            bool valid = false, inside = false;
            LogEntry item;
            while (!reader.atEnd()) {
                reader.readNext();
                const auto key = reader.name().toString().toLower();
                const bool record = key == "searchmatchitem" || key == "logitem" || key == "logentry";
                if (reader.isEndElement() && record && inside) {
                    if (!item.time.isValid()) return finishLog(invalid);
                    page.append(item);
                    inside = false;
                }
                if (!reader.isStartElement()) continue;
                if (record) { item = {}; inside = true; }
                else if (key == "responsestatusstrg") {
                    const auto status = reader.readElementText().trimmed().toUpper();
                    more = status == "MORE";
                    valid = more || status == "OK" || status == "NO MATCHES" || status == "NO MATCH";
                } else if (inside && (key == "starttime" || key == "time" || key == "logtime")) {
                    const auto value = reader.readElementText().trimmed();
                    item.time = hikTime(value);
                    if (!item.time.isValid()) item.time = QDateTime::fromString(value.left(15), "yyyyMMddTHHmmss");
                    if (value.endsWith('Z')) item.time = item.time.addSecs(shift);
                } else if (inside && (key == "metadescriptor" || key == "metadatadescriptor" || key == "metaid" ||
                           key == "majortype" || key == "minortype" || key == "logtype" || key == "eventtype")) {
                    const auto value = reader.readElementText().trimmed().section('/', -1);
                    if (QRegularExpression("^[\\w .:-]{1,96}$").match(value).hasMatch())
                        item.type += (item.type.isEmpty() ? "" : " / ") + value;
                } else if (inside && (key == "channelid" || key == "channelno" || key == "channel"))
                    item.channel = reader.readElementText().toInt();
            }
            if (reader.hasError() || (!valid && page.isEmpty())) return finishLog(invalid);
        } else {
            const QString text = QString::fromUtf8(data);
            const auto count = QRegularExpression(R"((?:^|\n)found=(\d+))").match(text);
            if (!count.hasMatch()) return finishLog(invalid);
            const int n = count.captured(1).toInt();
            if (n < 0 || n > 100) return finishLog(invalid);
            page.resize(n);
            auto it = QRegularExpression(R"((?:^|\n)items\[(\d+)\]\.(Time|Type|Detail\.Channel|Channel)=([^\r\n]*))").globalMatch(text);
            while (it.hasNext()) {
                const auto m = it.next();
                const int index = m.captured(1).toInt();
                if (index < 0 || index >= n) continue;
                auto &e = page[index];
                const auto value = m.captured(3).trimmed();
                if (m.captured(2) == "Time") e.time = QDateTime::fromString(value, "yyyy-MM-dd HH:mm:ss");
                else if (m.captured(2) == "Type") {
                    if (QRegularExpression("^[\\w .:-]{1,96}$").match(value).hasMatch()) e.type = value;
                } else e.channel = value.toInt();
            }
            for (const auto &e : page) if (!e.time.isValid()) return finishLog(invalid);
            more = n == 100;
        }
        if (more && page.isEmpty()) return finishLog(invalid);
        if (more && logs_.size() >= page.size() && logs_[logs_.size()-page.size()].time == page.first().time &&
            logs_.last().time == page.last().time && logs_.last().type == page.last().type)
            return finishLog(tr("Регистратор повторил страницу. Показана часть журнала"));
        logs_ += page;
        if (!more) return finishLog();
        if (logs_.size() >= 5000) return finishLog(tr("Показаны первые 5000 событий"));
        logPage();
    });
}
