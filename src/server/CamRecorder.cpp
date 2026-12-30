#include "CamRecorder.h"
#include "../HttpAudio.h"
#include "../FFCompat.h"
#include "Storage.h"
#include "../Model.h"
#include "../Trassir.h"
#include "../Echd.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/time.h>
#include <libswscale/swscale.h>
}

#include <QDateTime>
#include <QFile>
#include <QObject>

#include <chrono>
#include <algorithm>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <deque>

namespace {
constexpr int64_t kIoUs = 20000000; // 20 с без данных — обрыв
constexpr qint64 kBufCap = 64LL * 1024 * 1024;

qint64 nowMs() { return QDateTime::currentMSecsSinceEpoch(); }

QString avErr(int e)
{
    char buf[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(e, buf, sizeof buf);
    return QString::fromLocal8Bit(buf);
}

AVDictionary *inputOptions(bool tcp, bool isRtsp)
{
    AVDictionary *o = nullptr;
    if (isRtsp) {
        av_dict_set(&o, "rtsp_transport", tcp ? "tcp" : "udp", 0);
        av_dict_set(&o, "rtsp_flags", "prefer_tcp", 0);
        if (!tcp)
            av_dict_set(&o, "buffer_size", "4194304", 0);
    }
#if LIBAVFORMAT_VERSION_MAJOR < 59
    av_dict_set(&o, "stimeout", "15000000", 0);
#else
    av_dict_set(&o, "timeout", "15000000", 0);
#endif
    av_dict_set(&o, "analyzeduration", "2000000", 0);
    av_dict_set(&o, "probesize", "2000000", 0);
    av_dict_set(&o, "user_agent", "DNO.CAM Recorder", 0);
    return o;
}

void sleepMs(const std::atomic<bool> &stop, int ms)
{
    for (int i = 0; i < ms / 100 && !stop; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

struct BufPkt {
    AVPacket *p;
    qint64 wall;
    bool key;
};

// Открыть вход: псевдоадрес TRASSIR / сервера ЕЦХД → настоящий RTSP
int openInput(AVFormatContext **fmt, const QString &url, bool tcp, const std::atomic<bool> *stop, QString *err)
{
    QString real = url;
    if (Trassir::isPseudo(url)) {
        const Trassir::Resolved r = Trassir::resolve(url, stop);
        if (r.rtsp.isEmpty()) {
            *err = !r.error.isEmpty() ? r.error
                   : Echd::isPseudo(url) ? QObject::tr("Сервер ЕЦХД: поток не получен")
                                         : QObject::tr("TRASSIR: поток не получен");
            return AVERROR(EINVAL);
        }
        real = r.rtsp;
    }
    AVDictionary *opts = inputOptions(tcp, real.startsWith("rtsp", Qt::CaseInsensitive));
    const QByteArray u = real.toUtf8();
    const int ret = avformat_open_input(fmt, u.constData(), nullptr, &opts);
    av_dict_free(&opts);
    // MJPEG по HTTP (старые камеры TRENDnet, D-Link…): своих меток времени в потоке нет, FFmpeg считает их по 25 к/с —
    // запись шла бы быстрее или медленнее. Берём часы компьютера (мс).
    if (ret >= 0 && (*fmt)->iformat && std::strcmp((*fmt)->iformat->name, "mpjpeg") == 0) {
        (*fmt)->use_wallclock_as_timestamps = 1;
        for (unsigned i = 0; i < (*fmt)->nb_streams; ++i)
            (*fmt)->streams[i]->time_base = AVRational{1, 1000};
    }

    if (ret < 0) {
        if (ret == AVERROR_HTTP_UNAUTHORIZED || ret == AVERROR(EACCES))
            *err = QObject::tr("Неверный логин или пароль");
        else if (ret == AVERROR(ETIMEDOUT) || ret == AVERROR_EXIT)
            *err = QObject::tr("Нет ответа от камеры");
        else
            *err = QObject::tr("Нет подключения: %1").arg(avErr(ret));
    }
    return ret;
}
} // namespace

int recorderInterruptCb(void *o)
{
    auto *r = static_cast<CamRecorder *>(o);
    const int64_t d = r->deadline_.load();
    return r->stop_.load() || (d && av_gettime_relative() > d) ? 1 : 0;
}

int detectorInterruptCb(void *o)
{
    auto *r = static_cast<MotionDetector *>(o);
    const int64_t d = r->deadline_.load();
    return r->stop_.load() || (d && av_gettime_relative() > d) ? 1 : 0;
}

// ======================== CamRecorder ========================

CamRecorder::CamRecorder(const Config &cfg, Storage *storage) : cfg_(cfg), storage_(storage)
{
    st_.state = "connecting";
    thread_ = std::thread([this] { run(); });
}

CamRecorder::~CamRecorder()
{
    stop_ = true;
    if (thread_.joinable())
        thread_.join();
}

void CamRecorder::hold(qint64 untilMs, char kind)
{
    holdKind_ = kind;
    holdUntil_ = untilMs;
}

CamRecorder::Status CamRecorder::status() const
{
    std::lock_guard<std::mutex> lk(m_);
    return st_;
}

void CamRecorder::setState(const QString &state, const QString &error)
{
    std::lock_guard<std::mutex> lk(m_);
    st_.state = state;
    if (state == "connecting" || state == "stopped")
        st_.kbps = 0;
    if (!error.isNull())
        st_.error = error;
    if (state != "recording") {
        st_.file.clear();
        st_.sinceMs = 0;
    }
}

void CamRecorder::run()
{
    int fails = 0;
    while (!stop_) {
        const bool streamed = session();
        if (stop_)
            break;
        fails = streamed ? 0 : fails + 1;
        sleepMs(stop_, streamed ? 2000 : std::min(60000, 5000 * std::min(fails, 12)));
    }
    setState("stopped", QString());
}

bool CamRecorder::session()
{
    setState("connecting");
    AVFormatContext *in = avformat_alloc_context();
    in->interrupt_callback.callback = recorderInterruptCb;
    in->interrupt_callback.opaque = this;
    deadline_ = av_gettime_relative() + kIoUs;
    QString err;
    if (openInput(&in, cfg_.url, cfg_.tcp, &stop_, &err) < 0) {
        // avformat_open_input освобождает контекст при ошибке
        if (!stop_) {
            setState("error", err);
            RecLog::write(QString("%1: %2").arg(cfg_.name, err));
        }
        return false;
    }
    // ---- Звук MJPEG-камеры (TRENDnet и т. п.): отдельный поток HTTP, пакеты — в общий цикл записи.
    // Запускаем сразу: анализ видео MJPEG идёт ~3 с, и начало записи осталось бы без звука ----
    struct Side {
        std::mutex m;
        AVCodecParameters *par = nullptr;
        std::deque<AVPacket *> q; // время пакетов — мкс по часам av_gettime (как у видео MJPEG)
        std::atomic<bool> quit{false};
        std::atomic<bool> done{false}; // поток звука закончил (звука нет)
        std::thread t;
        ~Side()
        {
            quit = true;
            if (t.joinable())
                t.join();
            for (AVPacket *p : q)
                av_packet_free(&p);
            avcodec_parameters_free(&par);
        }
    } side;
    const int kSide = int(in->nb_streams); // номер «потока» для пакетов звука HTTP
    if (HttpAudio::applies(in, cfg_.url, -1)) // у MJPEG своей звуковой дорожки нет
        side.t = std::thread([this, &side, kSide] {
            bool fresh = false;
            QString report;
            const QString path = HttpAudio::find(cfg_.url, side.quit, &fresh, &report);
            if (fresh)
                RecLog::write(QString("%1: звук по HTTP — %2").arg(cfg_.name, path.isEmpty() ? "не найден (" + report + ")" : path));
            if (path.isEmpty()) {
                side.done = true;
                return;
            }
            const std::function<bool()> keep = [this] { return !stop_.load(); };
            while (!side.quit && !stop_) {
                HttpAudio::play(
                    cfg_.url, path, side.quit, keep,
                    [&side](const AVCodecParameters *par) {
                        std::lock_guard<std::mutex> lk(side.m);
                        avcodec_parameters_free(&side.par);
                        side.par = avcodec_parameters_alloc();
                        avcodec_parameters_copy(side.par, par);
                    },
                    [&side, kSide](AVPacket *p) {
                        std::lock_guard<std::mutex> lk(side.m);
                        if (side.q.size() < 2000) {
                            AVPacket *c = av_packet_clone(p);
                            c->stream_index = kSide; // иначе совпал бы с номером дорожки видео
                            side.q.push_back(c);
                        }
                    });
                sleepMs(side.quit, 2000);
            }
            side.done = true;
        });
    // Звук HTTP ещё подключается — первый файл начнём чуть позже (до 5 с), иначе кусок остался бы без звука
    const qint64 sessionWall = nowMs();
    auto sideReady = [&](qint64 wall) {
        if (!side.t.joinable() || side.done || wall - sessionWall > 5000)
            return true;
        std::lock_guard<std::mutex> lk(side.m);
        return side.par != nullptr;
    };

    deadline_ = av_gettime_relative() + kIoUs;
    if (avformat_find_stream_info(in, nullptr) < 0) {
        avformat_close_input(&in);
        setState("error", QObject::tr("Ошибка анализа потока"));
        return false;
    }
    const int vidx = av_find_best_stream(in, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    const int aidx = vidx >= 0 ? av_find_best_stream(in, AVMEDIA_TYPE_AUDIO, -1, vidx, nullptr, 0) : -1;
    if (vidx < 0) {
        avformat_close_input(&in);
        setState("error", QObject::tr("В потоке нет видео (камера не подключена к каналу?)"));
        return false;
    }
    {
        const AVCodecParameters *vp = in->streams[vidx]->codecpar;
        std::lock_guard<std::mutex> lk(m_);
        st_.codec = QString("%1 %2×%3").arg(QString::fromLatin1(avcodec_get_name(vp->codec_id)).toUpper())
                        .arg(vp->width).arg(vp->height);
        st_.error.clear();
    }
    setState("idle");

    // ---- Файл ----
    struct Writer {
        AVFormatContext *oc = nullptr;
        QString path, vol;
        qint64 startWall = 0;
        int64_t baseUs = INT64_MIN;
        int64_t lastDts[2] = {INT64_MIN, INT64_MIN};
        int64_t lastInDtsUs = INT64_MIN;
        int outV = -1, outA = -1;
        qint64 lastFlushMs = 0;
        bool rotate = false;
    } w;

    auto closeFile = [&] {
        if (!w.oc)
            return;
        av_write_trailer(w.oc);
        avio_closep(&w.oc->pb);
        avformat_free_context(w.oc);
        w.oc = nullptr;
        storage_->setActive(w.path, false);
        w = Writer();
        setState("idle");
    };

    auto openFile = [&](qint64 firstWall, char kind) -> bool {
        QString vol, e;
        const QDateTime t = QDateTime::fromMSecsSinceEpoch(firstWall);
        const QString dir = storage_->openDir(cfg_.camKey, t, &vol, &e);
        if (dir.isEmpty()) {
            setState("error", e);
            return false;
        }
        const QString base = dir + "/" + t.toString("HH-mm-ss") + "_" + QChar(kind);
        QString path = base + ".mkv";
        for (int n = 2; QFile::exists(path); ++n)
            path = base + QString("-%1.mkv").arg(n);
        const QByteArray p = path.toUtf8();
        AVCodecParameters *apar = nullptr; // параметры звука (своя дорожка или поток HTTP)
        if (aidx >= 0) {
            apar = avcodec_parameters_alloc();
            avcodec_parameters_copy(apar, in->streams[aidx]->codecpar);
        } else {
            std::lock_guard<std::mutex> lk(side.m);
            if (side.par) {
                apar = avcodec_parameters_alloc();
                avcodec_parameters_copy(apar, side.par);
            }
        }
        struct ParFree {
            AVCodecParameters **p;
            ~ParFree() { avcodec_parameters_free(p); }
        } parFree{&apar};
        for (int attempt = 0; attempt < 2; ++attempt) {
            const bool withAudio = apar && attempt == 0;
            AVFormatContext *oc = nullptr;
            if (avformat_alloc_output_context2(&oc, nullptr, "matroska", p.constData()) < 0 || !oc)
                break;
            AVStream *vs = avformat_new_stream(oc, nullptr);
            avcodec_parameters_copy(vs->codecpar, in->streams[vidx]->codecpar);
            vs->codecpar->codec_tag = 0;
            vs->time_base = AVRational{1, 1000};
            int outA = -1;
            if (withAudio) {
                AVStream *as = avformat_new_stream(oc, nullptr);
                avcodec_parameters_copy(as->codecpar, apar);
                as->codecpar->codec_tag = 0;
                as->time_base = AVRational{1, 1000};
                outA = 1;
            }
            AVDictionary *mo = nullptr;
            av_dict_set(&mo, "cluster_time_limit", "2000", 0); // после сбоя теряется не больше ~2 с
            int ret = avio_open(&oc->pb, p.constData(), AVIO_FLAG_WRITE);
            if (ret >= 0)
                ret = avformat_write_header(oc, &mo);
            av_dict_free(&mo);
            if (ret < 0) {
                if (oc->pb)
                    avio_closep(&oc->pb);
                avformat_free_context(oc);
                QFile::remove(path);
                if (withAudio)
                    continue; // звук этого кодека в Matroska не пишется — без звука
                storage_->reportWriteError(vol, avErr(ret));
                setState("error", QObject::tr("Не удалось начать запись: %1").arg(avErr(ret)));
                return false;
            }
            w = Writer();
            w.oc = oc;
            w.path = path;
            w.vol = vol;
            w.startWall = firstWall;
            w.outV = 0;
            w.outA = outA;
            w.lastFlushMs = nowMs();
            storage_->setActive(path, true);
            {
                std::lock_guard<std::mutex> lk(m_);
                st_.state = "recording";
                st_.error.clear();
                st_.file = path;
                st_.sinceMs = firstWall;
            }
            return true;
        }
        setState("error", QObject::tr("Не удалось создать файл"));
        return false;
    };

    auto writePkt = [&](const AVPacket *pkt) -> bool {
        const bool video = pkt->stream_index == vidx;
        const int idx = video ? w.outV : w.outA;
        if (idx < 0)
            return true;
        const AVRational itb = pkt->stream_index == kSide ? AV_TIME_BASE_Q : in->streams[pkt->stream_index]->time_base;
        int64_t pts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
        int64_t dts = pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pts;
        if (pts == AV_NOPTS_VALUE)
            return true;
        const int64_t dUs = av_rescale_q(dts, itb, AV_TIME_BASE_Q);
        if (w.baseUs == INT64_MIN) {
            if (!video)
                return true; // файл начинается с ключевого кадра
            w.baseUs = av_rescale_q(pts, itb, AV_TIME_BASE_Q);
        }
        if (video) { // скачок времени потока (камера перезапустилась) — новый файл
            if (w.lastInDtsUs != INT64_MIN && (dUs < w.lastInDtsUs - 5000000 || dUs > w.lastInDtsUs + 60000000))
                w.rotate = true;
            w.lastInDtsUs = dUs;
        }
        const int64_t ptsUs = av_rescale_q(pts, itb, AV_TIME_BASE_Q) - w.baseUs;
        const int64_t dtsUs = dUs - w.baseUs;
        if (!video && dtsUs < 0)
            return true;
        const AVRational otb = w.oc->streams[idx]->time_base;
        AVPacket *out = av_packet_clone(pkt);
        out->stream_index = idx;
        out->pts = av_rescale_q(ptsUs, AV_TIME_BASE_Q, otb);
        out->dts = av_rescale_q(dtsUs, AV_TIME_BASE_Q, otb);
        if (w.lastDts[idx] != INT64_MIN && out->dts <= w.lastDts[idx]) {
            out->dts = w.lastDts[idx] + 1;
            if (out->pts < out->dts)
                out->pts = out->dts;
        }
        w.lastDts[idx] = out->dts;
        out->duration = av_rescale_q(pkt->duration, itb, otb);
        out->pos = -1;
        const int ret = av_interleaved_write_frame(w.oc, out);
        av_packet_free(&out);
        if (ret < 0) {
            const QString e = avErr(ret);
            storage_->reportWriteError(w.vol, e);
            RecLog::write(QString("%1: ошибка записи файла %2: %3").arg(cfg_.name, w.path, e));
            return false;
        }
        const qint64 now = nowMs();
        if (now - w.lastFlushMs > 2000) {
            avio_flush(w.oc->pb);
            w.lastFlushMs = now;
            if (w.oc->pb->error < 0) {
                storage_->reportWriteError(w.vol, avErr(w.oc->pb->error));
                return false;
            }
        }
        if (video)
            ++videoPackets_;
        return true;
    };

    // ---- Буфер предзаписи: с ключевого кадра, не короче preSec ----
    std::deque<BufPkt> buf;
    qint64 bufBytes = 0;
    auto popFront = [&] {
        bufBytes -= buf.front().p->size;
        av_packet_free(&buf.front().p);
        buf.pop_front();
    };
    auto clearBuf = [&] {
        while (!buf.empty())
            popFront();
    };
    auto trimForKey = [&](qint64 wall) {
        if (cfg_.preSec <= 0) {
            clearBuf();
            return;
        }
        const qint64 limit = wall - qint64(cfg_.preSec) * 1000;
        for (;;) {
            size_t k2 = 0;
            for (size_t i = 1; i < buf.size(); ++i)
                if (buf[i].key) {
                    k2 = i;
                    break;
                }
            if (k2 == 0)
                break;
            if (buf[k2].wall > limit && bufBytes < kBufCap)
                break;
            while (k2-- > 0)
                popFront();
        }
    };

    AVPacket *pkt = av_packet_alloc();
    bool streamed = false;
    qint64 rateBytes = 0, rateFrom = av_gettime_relative() / 1000, retryAfter = 0;
    const qint64 segMs = qint64(std::max(60, cfg_.segmentSec)) * 1000;
    // Обработка одного пакета (видео, звук потока или звук HTTP): запись или буфер предзаписи
    auto process = [&](AVPacket *pkt) {
        const bool video = pkt->stream_index == vidx;
        if (!video && pkt->stream_index != aidx && pkt->stream_index != kSide) {
            av_packet_unref(pkt);
            return;
        }
        streamed = true;
        const qint64 wall = nowMs();
        // Первые пакеты после подключения RTSP бывают без времени (до синхронизации) — записать их нельзя,
        // и кусок с такого ключевого кадра начался бы с P-кадров
        if (pkt->pts == AV_NOPTS_VALUE && pkt->dts == AV_NOPTS_VALUE) {
            av_packet_unref(pkt);
            return;
        }
        const bool key = video && (pkt->flags & AV_PKT_FLAG_KEY);
        rateBytes += pkt->size;
        const qint64 rateNow = av_gettime_relative() / 1000;
        if (rateNow - rateFrom >= 2000) {
            std::lock_guard<std::mutex> lk(m_);
            st_.kbps = int(rateBytes * 8 / (rateNow - rateFrom)); // бит/мс = кбит/с
            rateBytes = 0;
            rateFrom = rateNow;
        }
        const bool want = cfg_.continuous || wall < holdUntil_.load();
        const char kind = cfg_.continuous ? 'c' : holdKind_.load();

        if (w.oc) {
            if (!want) {
                closeFile();
            } else if (key && (w.rotate || wall - w.startWall >= segMs ||
                               QDateTime::fromMSecsSinceEpoch(wall).date() != QDateTime::fromMSecsSinceEpoch(w.startWall).date())) {
                closeFile();
                if (!openFile(wall, kind))
                    retryAfter = wall + 10000;
            }
            if (w.oc) {
                if (!writePkt(pkt)) {
                    closeFile();
                    setState("error", QObject::tr("Ошибка записи на диск"));
                    retryAfter = wall + 3000;
                }
                av_packet_unref(pkt);
                return;
            }
        }

        // Не пишем — копим буфер (с ключевого кадра)
        if (key)
            trimForKey(wall);
        else if (buf.empty()) {
            av_packet_unref(pkt);
            return;
        }
        BufPkt b{av_packet_alloc(), wall, key};
        av_packet_move_ref(b.p, pkt);
        bufBytes += b.p->size;
        buf.push_back(b);

        if (want && !buf.empty() && buf.front().key && wall >= retryAfter && sideReady(wall)) {
            if (openFile(buf.front().wall, kind)) {
                bool ok = true;
                for (const auto &x : buf)
                    if (ok && !writePkt(x.p))
                        ok = false;
                clearBuf();
                if (!ok) {
                    closeFile();
                    setState("error", QObject::tr("Ошибка записи на диск"));
                    retryAfter = wall + 3000;
                }
            } else {
                retryAfter = wall + 10000;
            }
        }
    };
    while (!stop_) {
        deadline_ = av_gettime_relative() + kIoUs;
        const int ret = av_read_frame(in, pkt);
        if (ret < 0) {
            if (!stop_) {
                const QString e = ret == AVERROR_EOF ? QObject::tr("Камера закрыла поток") : QObject::tr("Поток прервался: %1").arg(avErr(ret));
                RecLog::write(QString("%1: %2").arg(cfg_.name, e));
                std::lock_guard<std::mutex> lk(m_);
                st_.error = e;
            }
            break;
        }
        process(pkt);
        // Звук MJPEG-камеры, накопившийся за время чтения кадра
        if (side.t.joinable()) {
            std::deque<AVPacket *> sq;
            {
                std::lock_guard<std::mutex> lk(side.m);
                sq.swap(side.q);
            }
            for (AVPacket *p : sq) {
                process(p);
                av_packet_free(&p);
            }
        }
    }
    av_packet_free(&pkt);
    clearBuf();
    closeFile();
    avformat_close_input(&in);
    if (!stop_)
        setState("connecting");
    return streamed;
}

// ======================== MotionDetector ========================

namespace {
constexpr int kW = 64, kH = 36;     // уменьшенный кадр
constexpr int kCellW = 8, kCellH = 6; // ячейки 8×6 → сетка 8×6
} // namespace

MotionDetector::MotionDetector(const QString &url, bool tcp, int sensitivity, std::function<void(bool)> cb)
    : url_(url), tcp_(tcp), sens_(std::clamp(sensitivity, 1, 10)), cb_(std::move(cb))
{
    thread_ = std::thread([this] { run(); });
}

MotionDetector::~MotionDetector()
{
    stop_ = true;
    if (thread_.joinable())
        thread_.join();
}

QString MotionDetector::error() const
{
    std::lock_guard<std::mutex> lk(m_);
    return error_;
}

void MotionDetector::run()
{
    int fails = 0;
    while (!stop_) {
        const bool ok = session();
        if (motion_) {
            motion_ = false;
            cb_(false);
        }
        if (stop_)
            break;
        fails = ok ? 0 : fails + 1;
        sleepMs(stop_, ok ? 2000 : std::min(60000, 5000 * std::min(fails, 12)));
    }
}

bool MotionDetector::session()
{
    AVFormatContext *in = avformat_alloc_context();
    in->interrupt_callback.callback = detectorInterruptCb;
    in->interrupt_callback.opaque = this;
    deadline_ = av_gettime_relative() + kIoUs;
    QString err;
    if (openInput(&in, url_, tcp_, &stop_, &err) < 0) {
        std::lock_guard<std::mutex> lk(m_);
        error_ = err;
        return false;
    }
    deadline_ = av_gettime_relative() + kIoUs;
    AVCodecContext *dec = nullptr;
    SwsContext *sws = nullptr;
    AVPacket *pkt = av_packet_alloc();
    AVFrame *fr = av_frame_alloc();
    auto cleanup = [&] {
        sws_freeContext(sws);
        av_frame_free(&fr);
        av_packet_free(&pkt);
        avcodec_free_context(&dec);
        avformat_close_input(&in);
    };
    int vidx = -1;
    if (avformat_find_stream_info(in, nullptr) >= 0)
        vidx = av_find_best_stream(in, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if(vidx>=0) dec=ff::openPreviewDecoder(in->streams[vidx]->codecpar,in->streams[vidx]->time_base);
    if(!dec){std::lock_guard<std::mutex> lk(m_);error_=QObject::tr("Motion analysis: decoder unavailable in Codec Preview");cleanup();return false;}
    {
        std::lock_guard<std::mutex> lk(m_);
        error_.clear();
    }
    for (int i = 0; i < in->nb_streams; ++i)
        if (i != vidx)
            in->streams[i]->discard = AVDISCARD_ALL;

    const int pixThresh = 42 - 3 * sens_;              // 39 … 12 уровней яркости
    const double cellFrac = 0.32 - 0.03 * sens_;       // доля изменившихся точек в ячейке: 0,29 … 0,02
    const int cellPix = kCellW * kCellH;
    const int cols = kW / kCellW, rows = kH / kCellH, cells = cols * rows;
    uint8_t prev[kW * kH], cur[kW * kH];
    bool havePrev = false;
    int hits = 0, quiet = 0;
    qint64 lastAn = 0;
    bool streamed = false;

    while (!stop_) {
        deadline_ = av_gettime_relative() + kIoUs;
        if (av_read_frame(in, pkt) < 0)
            break;
        if (pkt->stream_index != vidx) {
            av_packet_unref(pkt);
            continue;
        }
        streamed = true;
        const int sr = avcodec_send_packet(dec, pkt);
        av_packet_unref(pkt);
        if (sr < 0 && sr != AVERROR(EAGAIN))
            continue;
        while (avcodec_receive_frame(dec, fr) == 0) {
            const qint64 now = nowMs();
            if (now - lastAn < 250 || fr->width <= 0 || fr->height <= 0) {
                av_frame_unref(fr);
                continue;
            }
            lastAn = now;
            sws = sws_getCachedContext(sws, fr->width, fr->height, AVPixelFormat(fr->format), kW, kH, AV_PIX_FMT_GRAY8,
                                       SWS_AREA, nullptr, nullptr, nullptr);
            if (!sws) {
                av_frame_unref(fr);
                continue;
            }
            uint8_t *dst[4] = {cur, nullptr, nullptr, nullptr};
            int dstStride[4] = {kW, 0, 0, 0};
            sws_scale(sws, fr->data, fr->linesize, 0, fr->height, dst, dstStride);
            av_frame_unref(fr);
            if (havePrev) {
                int active = 0;
                for (int cy = 0; cy < rows; ++cy)
                    for (int cx = 0; cx < cols; ++cx) {
                        int changed = 0;
                        for (int y = cy * kCellH; y < (cy + 1) * kCellH; ++y)
                            for (int x = cx * kCellW; x < (cx + 1) * kCellW; ++x)
                                changed += std::abs(int(cur[y * kW + x]) - int(prev[y * kW + x])) > pixThresh ? 1 : 0;
                        if (changed >= cellFrac * cellPix)
                            ++active;
                    }
                // почти весь кадр сразу — смена освещения / ИК-подсветки, а не движение
                const bool m = active >= 1 && active <= cells * 8 / 10;
                if (m) {
                    ++hits;
                    quiet = 0;
                } else {
                    ++quiet;
                    hits = 0;
                }
                if (!motion_ && hits >= 2) {
                    motion_ = true;
                    cb_(true);
                } else if (motion_ && quiet >= 8) {
                    motion_ = false;
                    cb_(false);
                }
            }
            std::memcpy(prev, cur, sizeof prev);
            havePrev = true;
        }
    }
    cleanup();
    return streamed;
}
