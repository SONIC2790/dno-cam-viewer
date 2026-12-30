#include "Model.h"
#include "Echd.h"
#include "Everfocus.h"
#include "Trassir.h"

#include <QDateTime>
#include <QJsonArray>
#include <QStandardPaths>
#include <QObject>
#include <QUrl>

#include <algorithm>

// =================== Профили производителей ===================

const QVector<VendorProfile> &VendorProfile::all()
{
    static const QVector<VendorProfile> list = {
        {"dahua", "Dahua", "Imou, Amcrest, RVi (новые серии), Tantos, ЛАЙН/Ltv (часть), EZ-IP, Lorex", 37777, 554,
         "/cam/realmonitor?channel={ch}&subtype=0", "/cam/realmonitor?channel={ch}&subtype=1", false,
         "Порт 37777 — закрытый протокол Dahua (SmartPSS). Видео берётся по RTSP 554 с тем же логином."},
        {"hikvision", "Hikvision", "HiWatch, Ezviz, Ltv (часть), Prestel, Hikvision-OEM", 8000, 554,
         "/Streaming/Channels/{ch}01", "/Streaming/Channels/{ch}02", false,
         "Порт 8000 — выгрузка через Hikvision SDK. Для просмотра используется RTSP 554."},
        {"hikvision_old", "Hikvision (старые прошивки)", "", 8000, 554,
         "/h264/ch{ch}/main/av_stream", "/h264/ch{ch}/sub/av_stream", false, ""},
        {"xiongmai", "Xiongmai / XMeye", "Optimus IP-E/IP-H, Novicam (часть), Tantos (часть), Polyvision PVC-IP2M, Falcon Eye",
         34567, 554, "/user={user}&password={pass}&channel={ch}&stream=0.sdp?",
         "/user={user}&password={pass}&channel={ch}&stream=1.sdp?", true,
         "Порт 34567 — протокол XMeye/CMS. Видео — по RTSP 554."},
        {"rvi", "RVi (собственная прошивка)", "RVi-1NCT/1NCE и др.", 80, 554, "/ch{ch2}/0", "/ch{ch2}/1", false,
         "Новые RVi на базе Dahua — выбирайте профиль Dahua."},
        {"trassir", "TRASSIR / DSSL (камеры)", "TR-D, TR-W", 80, 554, "/live/main", "/live/sub", false, ""},
        {"echd", "Сервер ЕЦХД (2-й тип интеграции)",
         "Rubezh Video Operator, TRASSIR, Macroscop, SecurOS, «Интеллект», Netris, Sentinel, «Орион Видео»", 80, 554, "", "",
         false,
         "API ЕЦХД (регламент ДИТ, прил. 3, разд. 9): getcameras / getliveurl / getarchiveranges / getarchiveurl на порту "
         "HTTP сервера. Живое видео и архив — по адресам RTSP, которые выдаёт сервер."},
        {"trassir_server", "TRASSIR Server (видеосервер)", "TRASSIR NVR, TRASSIR Server", 8080, 555, "", "", false,
         "Через SDK: включите SDK на сервере, укажите порт SDK (HTTP, по умолчанию 8080) и порт видео (RTSP, 555). "
         "Пользователю нужен вход с мобильных/веб."},
        {"everfocus", "EverFocus Paragon264", "EPARA264-16X4 / 32X4 и подобные", 37777, 554, "", "", false,
         "Видео — по HTTP веб-интерфейса (Live.cgi), порт — «Порт» (обычно 37777). Только основной поток; регистратор "
         "отдаёт не больше двух потоков сразу (все камеры программы идут одним). Шкала архива строится ~25 с на сутки."},
        {"activecam", "ActiveCam", "AC-D", 80, 554, "/streaming/video0", "/streaming/video1", false, ""},
        {"beward", "Beward (серия BD)", "", 80, 554, "/h264", "/h264_2", false, ""},
        {"beward_b", "Beward (серия B / N)", "", 80, 554, "/av0_0", "/av0_1", false, ""},
        {"polyvision", "Polyvision", "PVC-IP, PDL, PNL", 80, 554, "/live/main", "/live/sub", false,
         "Модели PVC-IP2M на базе XMeye — профиль Xiongmai."},
        {"optimus_p", "Optimus IP-P", "", 80, 554, "/1", "/2", false, ""},
        {"satvision", "Satvision", "SVI, SVN", 80, 554, "/live/ch00_0", "/live/ch00_1", false, ""},
        {"tiandy", "TIANDY (NVR / IPC)", "TC-R, TC-C", 80, 554, "/{ch}/1", "/{ch}/2", false,
         "Prefer ONVIF discovery; recorder archive via ONVIF Profile G Replay."},
        {"uniview", "Uniview (UNV)", "Uniarch, Prama, Ltv (часть)", 80, 554, "/unicast/c{ch}/s0/live",
         "/unicast/c{ch}/s1/live", false, ""},
        {"milesight", "Milesight", "", 80, 554, "/main", "/sub", false, ""},
        {"tvt", "TVT", "Provision, Optimus (часть)", 80, 554, "/profile1", "/profile2", false, ""},
        {"reolink", "Reolink", "", 80, 554, "/h264Preview_{ch2}_main", "/h264Preview_{ch2}_sub", false, ""},
        {"tplink", "TP-Link VIGI / Tapo (камеры)", "", 80, 554, "/stream1", "/stream2", false, ""},
        {"tplink_nvr", "TP-Link VIGI (регистратор)", "VIGI NVR", 80, 554, "/live/{ch}/1/avm", "/live/{ch}/2/avm", false,
         "Архив: поиск записей по ONVIF, воспроизведение по RTSP (replay). Время на регистраторе — включите летнее время, если нужно."},
        {"tvt_nvr", "TVT (регистратор)", "Provision-ISR, Speco, Optimus (часть)", 80, 554, "/chID={ch}&streamType=main",
         "/chID={ch}&streamType=sub", false, ""},
        {"milesight_nvr", "Milesight (регистратор)", "", 80, 554, "/ch_1{ch0z}", "/ch_4{ch0z}", false,
         "Доп. поток у части прошивок недоступен — тогда выберите ONVIF."},
        {"hanwha", "Hanwha Vision / Wisenet (камеры)", "Samsung", 80, 554, "/profile2/media.smp", "/profile3/media.smp", false,
         "Номера профилей зависят от настроек камеры; надёжнее — ONVIF."},
        {"hanwha_nvr", "Hanwha Vision / Wisenet (регистратор)", "Samsung NVR", 80, 554, "/LiveChannel/{ch0}/media.smp/profile=1",
         "/LiveChannel/{ch0}/media.smp/profile=3", false, "Порт RTSP — последний «Device Port» регистратора."},
        {"raysharp", "Raysharp", "Swann, Annke, Zosi, Night Owl, Lorex (часть)", 80, 554, "/ch{ch2}/0", "/ch{ch2}/1", false, ""},
        {"pelco", "Pelco Sarix", "", 80, 554, "/stream1", "/stream2", false, ""},
        {"axis", "Axis", "", 80, 554, "/axis-media/media.amp?camera={ch}",
         "/axis-media/media.amp?camera={ch}&resolution=640x360", false, ""},
        {"vivotek", "Vivotek", "", 80, 554, "/live1s1.sdp", "/live1s2.sdp", false, ""},
        {"bosch", "Bosch", "", 80, 554, "/rtsp_tunnel?inst=1", "/rtsp_tunnel?inst=2", false, ""},
        {"grandstream", "Grandstream", "", 80, 554, "/0", "/4", false, ""},
        {"foscam", "Foscam", "", 88, 88, "/videoMain", "/videoSub", false, ""},
        {"vstarcam", "VStarcam", "", 80, 10554, "/tcp/av0_0", "/tcp/av0_1", false, ""},
        {"hichip", "HiChip / CamHi (Hisilicon)", "BOAVISION, камеры с приложением CamHi / CamHi Pro, INSTAR (серия 720p)",
         80, 554, "/11", "/12", false,
         "PTZ — по ONVIF: у таких камер ONVIF обычно на порту 8080 (укажите его как порт HTTP или нажмите «Определить»). "
         "Архив карты памяти — по HTTP через веб-интерфейс камеры (служебный порт, обычно 80)."},
        {"dlink_942l", "D-Link DCS-942L", "", 80, 554, "/play1.sdp", "/play2.sdp", false,
         "Архив видео с карты памяти через порт HTTP."},
        {"trendnet", "TRENDnet (старые, MJPEG по HTTP)", "TV-IP110, TV-IP121W, TV-IP422 и подобные", 80, 80,
         "/cgi/mjpg/mjpg.cgi", "", false,
         "Старые камеры без RTSP: видео MJPEG по HTTP (порт HTTP). Если не показывает — профиль «Другая» с адресом "
         "http://IP/video.cgi или http://IP/mjpeg.cgi.", true},
        {"onvif", "ONVIF (автоопределение)", "любые камеры с ONVIF", 80, 554, "", "", false,
         "Адреса потоков запрашиваются у устройства по ONVIF — самый совместимый вариант."},
        {"xiaomi", "Xiaomi / Mi Home", "", 8554, 8554, "", "", false,
         "Камеры добавляются из аккаунта Xiaomi."},
        {"custom", "Другая (адрес RTSP / HTTP вручную)", "", 80, 554, "", "", false,
         "Укажите полный адрес: rtsp://… или http://… (MJPEG); в адресе можно использовать {ch} для номера канала."},
    };
    return list;
}

const VendorProfile &VendorProfile::byKey(const QString &key)
{
    for (const auto &p : all())
        if (p.key == key)
            return p;
    return all().first();
}

QString VendorProfile::guessByPort(int port)
{
    switch (port) {
    case 37777: return "dahua";
    case 8000: return "hikvision";
    case 34567: return "xiongmai";
    case 6036: return "tvt";
    default: return QString();
    }
}

// =================== Каналы и адреса ===================

QString channelId(const QString &deviceId, int channel) { return deviceId + "/" + QString::number(channel); }

bool parseChannelId(const QString &id, QString *deviceId, int *channel)
{
    const int slash = id.lastIndexOf('/');
    if (slash <= 0)
        return false;
    bool ok = false;
    const int ch = id.mid(slash + 1).toInt(&ok);
    if (!ok)
        return false;
    *deviceId = id.left(slash);
    *channel = ch;
    return true;
}

QString channelTitle(const DeviceInfo &d, int channel)
{
    const QString alias = d.channelAliases.value(channel).trimmed();
    if (!alias.isEmpty())
        return alias;
    return d.channelNames.value(channel).trimmed();
}

QString channelName(const DeviceInfo &d, int channel)
{
    const QString t = channelTitle(d, channel);
    if (!t.isEmpty())
        return t;
    if (d.channels <= 1)
        return d.name;
    return QObject::tr("%1 — Канал %2").arg(d.name).arg(channel);
}

static QString applyTemplate(QString t, int ch, const QString &user, const QString &pass)
{
    t.replace("{ch2}", QString("%1").arg(ch, 2, 10, QChar('0')));
    t.replace("{ch0z}", QString("%1").arg(ch - 1, 2, 10, QChar('0'))); // с нуля, две цифры (Milesight NVR: ch_100)
    t.replace("{ch0}", QString::number(ch - 1));
    t.replace("{ch}", QString::number(ch));
    t.replace("{user}", user);
    t.replace("{pass}", pass);
    return t;
}

static QString withCredentials(const QString &url, const QString &user, const QString &pass)
{
    if (user.isEmpty())
        return url;
    QUrl u(url, QUrl::TolerantMode);
    if (!u.isValid() || !u.userName().isEmpty())
        return url;
    u.setUserName(user);
    u.setPassword(pass);
    return u.toString(QUrl::FullyEncoded);
}

QString buildStreamUrl(const DeviceInfo &d, int channel, bool mainStream)
{
    QString url;
    const int idx = channel - d.firstChannel;
    const bool tiandyOnvif = d.vendor == "tiandy" && idx >= 0 && idx < d.onvifUris.size() &&
                            !d.onvifUris[idx].main.isEmpty();
    if (d.vendor == "onvif" || tiandyOnvif) {
        if (idx >= 0 && idx < d.onvifUris.size())
            url = mainStream || d.onvifUris[idx].sub.isEmpty() ? d.onvifUris[idx].main : d.onvifUris[idx].sub;
    } else if (d.vendor == "echd") {
        return Echd::liveUrl(d, channel, mainStream); // псевдоадрес: адрес RTSP — по запросу getliveurl при подключении
    } else if (d.vendor == "trassir_server") {
        return Trassir::liveUrl(d, channel, mainStream); // псевдоадрес: токен потока — при подключении
    } else if (d.vendor == "everfocus") {
        // Свой поток Live.cgi (FrameSource); доп. потока нет — тот же адрес, makeChannel его отбросит
        return Everfocus::liveUrl(d, channel);
    } else if (d.vendor == "custom" || d.vendor == "xiaomi") {
        const QString t = (mainStream || d.customSub.isEmpty()) ? d.customMain : d.customSub;
        url = applyTemplate(t, channel, d.user, d.password);
    } else {
        const VendorProfile &p = VendorProfile::byKey(d.vendor);
        const QString path = (mainStream || p.subPath.isEmpty()) ? p.mainPath : p.subPath;
        if (p.httpStream)
            url = QString("http://%1:%2%3").arg(d.host).arg(d.httpPort > 0 ? d.httpPort : 80)
                      .arg(applyTemplate(path, channel, d.user, d.password));
        else
            url = QString("rtsp://%1:%2%3").arg(d.host).arg(d.rtspPort).arg(applyTemplate(path, channel, d.user, d.password));
    }
    if (url.isEmpty())
        return url;
    return withCredentials(url, d.user, d.password);
}

CameraInfo makeChannel(const DeviceInfo &d, int channel)
{
    CameraInfo c;
    c.id = channelId(d.id, channel);
    c.deviceId = d.id;
    c.channel = channel;
    c.name = channelName(d, channel);
    c.mainUrl = buildStreamUrl(d, channel, true);
    c.subUrl = buildStreamUrl(d, channel, false);
    if (c.subUrl == c.mainUrl)
        c.subUrl.clear();
    c.tcp = d.tcp;
    return c;
}

QString buildStreamUrl(const CameraInfo &cam, bool mainStream)
{
    return (mainStream || cam.subUrl.isEmpty()) ? cam.mainUrl : cam.subUrl;
}

QString maskedUrl(const QString &url)
{
    QUrl u(url, QUrl::TolerantMode);
    if (!u.password().isEmpty())
        u.setPassword("***");
    QString s = u.toString();
    // Пароль в пути (XMeye)
    const int p = s.indexOf("password=");
    if (p >= 0) {
        int e = s.indexOf('&', p);
        if (e < 0)
            e = s.size();
        s.replace(p + 9, e - p - 9, "***");
    }
    return s;
}

// =================== Раскладки ===================

LayoutTemplate LayoutTemplate::grid(const QString &name, int cols, int rows)
{
    LayoutTemplate t;
    t.name = name;
    t.cols = cols;
    t.rows = rows;
    for (int r = 0; r < rows; ++r)
        for (int c = 0; c < cols; ++c)
            t.cells.push_back(QRect(c, r, 1, 1));
    return t;
}

static LayoutTemplate bigPlusSmall(const QString &name, int n, int big)
{
    LayoutTemplate t;
    t.name = name;
    t.cols = n;
    t.rows = n;
    t.cells.push_back(QRect(0, 0, big, big));
    for (int r = 0; r < n; ++r)
        for (int c = 0; c < n; ++c)
            if (!(r < big && c < big))
                t.cells.push_back(QRect(c, r, 1, 1));
    return t;
}

static LayoutTemplate centerPlus12()
{
    LayoutTemplate t;
    t.name = "1+12";
    t.cols = 4;
    t.rows = 4;
    t.cells.push_back(QRect(1, 1, 2, 2));
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            if (!(r >= 1 && r <= 2 && c >= 1 && c <= 2))
                t.cells.push_back(QRect(c, r, 1, 1));
    return t;
}

// 2 больших сверху + 8 маленьких снизу (сетка 4x4)
static LayoutTemplate twoPlus8()
{
    LayoutTemplate t;
    t.name = "2+8";
    t.cols = 4;
    t.rows = 4;
    t.cells.push_back(QRect(0, 0, 2, 2));
    t.cells.push_back(QRect(2, 0, 2, 2));
    for (int r = 2; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            t.cells.push_back(QRect(c, r, 1, 1));
    return t;
}

const QVector<LayoutTemplate> &LayoutTemplate::presets()
{
    static const QVector<LayoutTemplate> list = {
        grid("1x1", 1, 1),   grid("2x2", 2, 2),   bigPlusSmall("1+5", 3, 2), bigPlusSmall("1+7", 4, 3),
        grid("3x3", 3, 3),   twoPlus8(),          centerPlus12(),            grid("4x4", 4, 4),
        grid("5x5", 5, 5),   grid("8x4", 8, 4),   grid("6x6", 6, 6),         grid("7x7", 7, 7),
        grid("8x8", 8, 8),   grid("10x10", 10, 10),
    };
    return list;
}

LayoutTemplate LayoutTemplate::byName(const QString &name)
{
    for (const auto &t : presets())
        if (t.name == name)
            return t;
    const auto parts = name.split('x');
    if (parts.size() == 2) {
        bool ok1 = false, ok2 = false;
        const int c = parts[0].toInt(&ok1), r = parts[1].toInt(&ok2);
        if (ok1 && ok2 && c > 0 && r > 0 && c <= 16 && r <= 16)
            return grid(name, c, r);
    }
    return grid("4x4", 4, 4);
}

// ---------- Запись по расписанию ----------

namespace {
bool dayOn(int days, const QDate &d) { return days & (1 << (d.dayOfWeek() - 1)); }
} // namespace

bool RecordTask::activeAt(const QDateTime &t) const
{
    if (!enabled || cameras.isEmpty())
        return false;
    const int m = t.time().hour() * 60 + t.time().minute();
    const QDate d = t.date();
    if (fromMin == toMin || (fromMin == 0 && toMin >= 24 * 60)) // круглосуточно
        return dayOn(days, d);
    if (fromMin < toMin)
        return dayOn(days, d) && m >= fromMin && m < toMin;
    // через полночь: вечер — по сегодняшнему дню, утро — по вчерашнему
    return (m >= fromMin && dayOn(days, d)) || (m < toMin && dayOn(days, d.addDays(-1)));
}

int RecordTask::secondsLeft(const QDateTime &t) const
{
    const int s = t.time().msecsSinceStartOfDay() / 1000;
    const int day = 24 * 3600;
    if (fromMin == toMin || (fromMin == 0 && toMin >= 24 * 60))
        return day - s; // до полуночи (дальше — новый день, новый файл)
    if (fromMin < toMin)
        return std::max(0, toMin * 60 - s);
    return s >= fromMin * 60 ? day - s + toMin * 60 : std::max(0, toMin * 60 - s);
}

QJsonObject RecordTask::toJson() const
{
    QJsonArray cams;
    for (const auto &c : cameras)
        cams.append(c);
    return QJsonObject{{"id", id}, {"name", name}, {"enabled", enabled}, {"cameras", cams},
                       {"mainStream", mainStream}, {"days", days}, {"from", fromMin}, {"to", toMin},
                       {"quality", quality}, {"segmentMin", segmentMin}, {"keepDays", keepDays},
                       {"mode", mode}, {"preSec", preSec}, {"postSec", postSec}, {"sensitivity", sensitivity}};
}

RecordTask RecordTask::fromJson(const QJsonObject &o)
{
    RecordTask t;
    t.id = o["id"].toString();
    t.name = o["name"].toString();
    t.enabled = o["enabled"].toBool(true);
    for (const auto &c : o["cameras"].toArray())
        t.cameras.push_back(c.toString());
    t.mainStream = o["mainStream"].toBool(true);
    t.days = o["days"].toInt(0x7f);
    t.fromMin = std::clamp(o["from"].toInt(0), 0, 24 * 60);
    t.toMin = std::clamp(o["to"].toInt(24 * 60), 0, 24 * 60);
    t.quality = std::clamp(o["quality"].toInt(0), 0, 3);
    t.segmentMin = std::clamp(o["segmentMin"].toInt(15), 5, 120);
    t.keepDays = std::max(0, o["keepDays"].toInt(0));
    t.mode = std::clamp(o["mode"].toInt(Continuous), 0, 3);
    t.preSec = std::clamp(o["preSec"].toInt(5), 0, 30);
    t.postSec = std::clamp(o["postSec"].toInt(15), 1, 600);
    t.sensitivity = std::clamp(o["sensitivity"].toInt(5), 1, 10);
    return t;
}

QString configDir()
{
    const QString env = qEnvironmentVariable("CAMVIEWER_CONFIG_DIR");
    return env.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation) : env;
}
