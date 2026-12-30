#pragma once
// Место внутри записи при открытии RTSP-архива: метка программы «…#npt=<с>&clock=<yyyyMMddTHHmmssZ>» в конце адреса.
// Камеры Hikvision с картой памяти по starttime только выбирают файл записи и играют его с начала. Место в файле
// задаётся заголовком первого PLAY. Живая DS-2CD2432F-I «Range: npt=<с>-» не понимает — нужен «Range: clock=<время>-».
// Штатный FFmpeg шлёт только npt, поэтому в нашей сборке для Windows добавлена RTSP-опция playback_clock
// (packaging/windows/ffmpeg-rtsp-clock.patch). Без неё (системный FFmpeg на Linux) — npt: поток открывается
// с initial_pause, затем avformat_seek_file + av_read_play. Метка устройству не отправляется.

#include <QString>
#include <QStringList>
#include <QTemporaryFile>
#include <QUrlQuery>

#include <string>

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
}

namespace rtspseek {

struct Seek {
    int npt = 0;      // секунды от начала файла
    QByteArray clock; // время устройства «20261115T161544Z»
    QByteArray referer;
    bool basic = false;
    bool useClock = false;
    bool file = false;
    bool localClip = false;
    bool onvifReplay = false;
    bool any() const { return file || localClip || npt > 0 || !clock.isEmpty(); }
};

// Есть ли в FFmpeg опция playback_clock (наша сборка)
inline bool hasClockOption()
{
    static const bool has = [] {
        const auto *f = av_find_input_format("rtsp");
        if (!f || !f->priv_class)
            return false;
        const AVClass *cls = f->priv_class;
        return av_opt_find(&cls, "playback_clock", nullptr, 0, AV_OPT_SEARCH_FAKE_OBJ) != nullptr;
    }();
    return has;
}

// Убирает метку из адреса
inline Seek take(QString *url)
{
    Seek s;
    const int i = url->lastIndexOf("#npt=");
    if (i < 0)
        return s;
    const QUrlQuery q(url->mid(i + 1));
    s.npt = qMax(0, q.queryItemValue("npt").toInt());
    s.clock = q.queryItemValue("clock").toLatin1();
    s.file = q.queryItemValue("file") == "1";
    s.localClip = q.queryItemValue("localclip") == "1";
    s.basic = q.queryItemValue("basic") == "1";
    s.onvifReplay = q.queryItemValue("onvif") == "1";
    url->truncate(i);
    if (s.file && !s.localClip) {
        QUrl page(*url);
        page.setUserInfo(QString());
        const QString path = QUrlQuery(page).queryItemValue("path", QUrl::FullyDecoded);
        const QStringList parts = path.split('/');
        page.setPath("/eng/admin/adv_sdcard.cgi");
        QUrlQuery folder;
        if (parts.size() == 4)
            folder.addQueryItem("folderpath", parts[1] + "/" + parts[2]);
        folder.addQueryItem("command", "video");
        folder.addQueryItem("filesperpage", "5");
        page.setQuery(folder);
        s.referer = page.toEncoded();
    }
    return s;
}

// Перед avformat_open_input
inline void applyBasic(AVDictionary **opts, QString *url, const Seek &s)
{
    if (!s.basic)
        return;
    const QUrl parsed(*url);
    if (parsed.scheme() != "rtsp" || parsed.userName().isEmpty())
        return;
    const QByteArray credentials = (parsed.userName(QUrl::FullyDecoded) + ":" +
                                    parsed.password(QUrl::FullyDecoded)).toUtf8().toBase64();
    const AVDictionaryEntry *entry = av_dict_get(*opts, "user_agent", nullptr, 0);
    QByteArray agent = entry ? QByteArray(entry->value) : QByteArray("DNO.CAM Viewer");
    agent += "\r\nAuthorization: Basic " + credentials;
    av_dict_set(opts, "user_agent", agent.constData(), 0);
    const int authority = url->indexOf("://") + 3;
    const int at = url->indexOf('@', authority);
    if (at >= authority)
        url->remove(authority, at - authority + 1);
}

inline void prepare(AVDictionary **opts, Seek &s)
{
    if (!s.any())
        return;
    if (s.localClip) {
        av_dict_set(opts, "protocol_whitelist", "http,tcp,crypto", 0);
        av_dict_set(opts, "allowed_extensions", "ALL", 0);
        av_dict_set(opts, "extension_picky", "0", 0);
        av_dict_set(opts, "fflags", "genpts", 0);
        return;
    }
    if (s.file) {
        av_dict_set(opts, "seekable", nullptr, 0); // FFmpeg определяет поддержку HTTP Range
        av_dict_set(opts, "referer", s.referer.constData(), 0);
        return;
    }
    s.useClock = !s.clock.isEmpty() && hasClockOption();
    if (s.onvifReplay) {
        // The existing FFmpeg build exposes playback_clock. Request the ONVIF replay feature
        // via its RTSP User-Agent option, as the existing Basic-auth compatibility path does.
        const AVDictionaryEntry *entry = av_dict_get(*opts, "user_agent", nullptr, 0);
        QByteArray agent = entry ? QByteArray(entry->value) : QByteArray("DNO.CAM Viewer");
        agent += "\r\nRequire: onvif-replay";
        av_dict_set(opts, "user_agent", agent.constData(), 0);
    }
    if (s.useClock)
        av_dict_set(opts, "playback_clock", s.clock.constData(), 0); // первый PLAY — «Range: clock=…-»
    else if (s.npt > 0)
        av_dict_set(opts, "initial_pause", "1", 0);
}

// Камера отдаёт файл целиком. Индекс AVI/MP4 и перемотка читаются уже с локального диска.
inline int openFile(AVFormatContext **fmt, const QByteArray &url, AVDictionary **opts, QTemporaryFile &file)
{
    if (!file.open())
        return AVERROR(EIO);

    AVIOContext *http = nullptr;
    av_dict_set(opts, "seekable", "0", 0);
    int ret = avio_open2(&http, url.constData(), AVIO_FLAG_READ, &(*fmt)->interrupt_callback, opts);
    if (ret < 0)
        return ret;
    constexpr qint64 maxSize = 512LL * 1024 * 1024;
    const qint64 expected = avio_size(http);
    unsigned char buffer[64 * 1024];
    qint64 total = 0;
    if (expected > maxSize) {
        ret = AVERROR(EFBIG);
    } else {
        while ((ret = avio_read(http, buffer, sizeof(buffer))) > 0) {
            total += ret;
            if (total > maxSize) {
                ret = AVERROR(EFBIG);
                break;
            }
            if (file.write(reinterpret_cast<const char *>(buffer), ret) != ret) {
                ret = AVERROR(EIO);
                break;
            }
        }
    }
    avio_closep(&http);
    if (ret < 0 && ret != AVERROR_EOF && (expected <= 0 || total != expected))
        return ret;
    if (total == 0 || (expected > 0 && total != expected) || !file.flush())
        return AVERROR(EIO);
    file.close();
    return avformat_open_input(fmt, file.fileName().toUtf8().constData(), nullptr, nullptr);
}

// После avformat_open_input: без опции clock — PLAY с «Range: npt=<с>-»
inline int start(AVFormatContext *fmt, const Seek &s)
{
    if (s.onvifReplay && !s.useClock)
        return AVERROR(ENOSYS); // Never replay the wrong time without clock support.
    if ((s.file || s.localClip) && s.npt > 0) {
        const int64_t origin = fmt->start_time == AV_NOPTS_VALUE ? 0 : fmt->start_time;
        return avformat_seek_file(fmt, -1, INT64_MIN, origin + int64_t(s.npt) * AV_TIME_BASE, INT64_MAX, 0);
    }
    if (s.useClock || s.npt <= 0 || !fmt->iformat || std::string(fmt->iformat->name) != "rtsp")
        return 0;
    const int64_t ts = int64_t(s.npt) * AV_TIME_BASE;
    avformat_seek_file(fmt, -1, INT64_MIN, ts, INT64_MAX, 0);
    return av_read_play(fmt);
}

} // namespace rtspseek
