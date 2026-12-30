#include "StreamDecoder.h"
#include "RtspSeek.h"
#include "RecServer.h"
#include "AudioOutput.h"
#include "HttpAudio.h"
#include "Model.h"
#include "FFCompat.h"
#include "Trassir.h"
#include "Echd.h"
#include "FrameSource.h"
#include "StreamLog.h"
#include "D3DInterop.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/time.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QObject>
#include <QStringList>
#include <QUrl>

#include <algorithm>
#include <cstring>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <random>
#include <string>

namespace {

constexpr int64_t kIoTimeoutUs = 15 * 1000 * 1000; // нет данных 15 с — переподключение
constexpr int64_t kNoFramesUs = 10 * 1000 * 1000;  // соединение живо, а новых кадров нет 10 с — переподключение

QString avErr(int code)
{
    char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(code, buf, sizeof(buf));
    return QString::fromLocal8Bit(buf);
}

// ---------- Аппаратные устройства: небольшой пул на тип, декодеры раздаются по кругу ----------
// Одно устройство D3D11 на все потоки — узкое место: у устройства FFmpeg одна блокировка, и 100 декодеров стоят к ней
// в очереди (замер 16.11.2026: ожидание ~100 мс, на 100 потоках 704×576 — ~200 кадров/с на всех вместо ~1200).
// Пул из нескольких устройств снимает очередь; число — CAMVIEWER_HW_DEVICES (1…16), по умолчанию 2.
struct HwDevices {
    std::mutex m;
    std::map<AVHWDeviceType, std::vector<AVBufferRef *>> devices;
    std::map<AVHWDeviceType, bool> failed;
    std::map<AVHWDeviceType, unsigned> next;

    static int poolSize(AVHWDeviceType type)
    {
        if (type != AV_HWDEVICE_TYPE_D3D11VA)
            return 1;
        static const int n = [] {
            bool ok = false;
            const int v = qEnvironmentVariableIntValue("CAMVIEWER_HW_DEVICES", &ok);
            return ok ? std::clamp(v, 1, 16) : 2;
        }();
        return n;
    }

    AVBufferRef *get(AVHWDeviceType type)
    {
        std::lock_guard<std::mutex> lk(m);
        auto &pool = devices[type];
        const int want = poolSize(type);
        if (int(pool.size()) < want && !failed[type]) {
            AVBufferRef *dev = nullptr;
            if (av_hwdevice_ctx_create(&dev, type, nullptr, nullptr, 0) < 0 || !dev) {
                if (pool.empty()) {
                    failed[type] = true;
                    return nullptr;
                }
                failed[type] = true; // больше не создаём — работаем с теми, что есть
            } else {
                pool.push_back(dev);
                return av_buffer_ref(dev);
            }
        }
        if (pool.empty())
            return nullptr;
        return av_buffer_ref(pool[next[type]++ % pool.size()]);
    }
};
// Сколько мелких потоков (< 1280×720) сейчас декодирует видеокарта. Видеокарта не тянет сотню одновременных сессий
// декодера: замер 16.11.2026 (RX 580, 100 потоков 704×576 25 к/с) — D3D11VA ~500 кадров/с на всех с постоянными
// выбросами, программно — 834 кадра/с без выбросов при ЦП 34 % (Rubezh Оператор на стене тоже грузит ЦП ~48 %).
// Поэтому мелкие потоки сверх лимита декодирует процессор; крупные (развёрнутая камера, основной поток) — всегда GPU.
std::atomic<int> g_hwSmall{0};
int hwSmallLimit()
{
    static const int n = [] {
        bool ok = false;
        const int v = qEnvironmentVariableIntValue("CAMVIEWER_HW_SMALL_MAX", &ok);
        return ok ? std::clamp(v, 0, 1000) : 16;
    }();
    return n;
}
struct HwSmallSlot { // держится до конца сессии
    bool on = false;
    ~HwSmallSlot()
    {
        if (on)
            --g_hwSmall;
    }
};

HwDevices &hwDevices()
{
    static HwDevices d;
    return d;
}

const std::vector<AVHWDeviceType> &hwPreference()
{
#ifdef _WIN32
    static const std::vector<AVHWDeviceType> order = {AV_HWDEVICE_TYPE_D3D11VA, AV_HWDEVICE_TYPE_DXVA2,
                                                      AV_HWDEVICE_TYPE_CUDA};
#else
    static const std::vector<AVHWDeviceType> order = {AV_HWDEVICE_TYPE_VAAPI, AV_HWDEVICE_TYPE_CUDA,
                                                      AV_HWDEVICE_TYPE_VDPAU};
#endif
    return order;
}

enum AVPixelFormat pickFormat(AVCodecContext *ctx, const enum AVPixelFormat *fmts)
{
    const auto want = AVPixelFormat(reinterpret_cast<intptr_t>(ctx->opaque));
    for (const AVPixelFormat *p = fmts; *p != AV_PIX_FMT_NONE; ++p)
        if (*p == want)
            return *p;
    for (const AVPixelFormat *p = fmts; *p != AV_PIX_FMT_NONE; ++p) {
        const AVPixFmtDescriptor *d = av_pix_fmt_desc_get(*p);
        if (d && !(d->flags & AV_PIX_FMT_FLAG_HWACCEL))
            return *p;
    }
    return AV_PIX_FMT_NONE;
}

AVDictionary *rtspOptions(bool tcp, bool live = false)
{
    AVDictionary *o = nullptr;
    av_dict_set(&o, "rtsp_transport", tcp ? "tcp" : "udp", 0);
    av_dict_set(&o, "rtsp_flags", "prefer_tcp", 0);
    // Таймаут сокета, мкс. В FFmpeg 4.x у RTSP он называется stimeout, а timeout там — ожидание входящего
    // подключения (режим сервера), поэтому для старых версий — другое имя
#if LIBAVFORMAT_VERSION_MAJOR < 59
    av_dict_set(&o, "stimeout", "15000000", 0);
#else
    av_dict_set(&o, "timeout", "15000000", 0);
#endif
    av_dict_set(&o, "flags", "low_delay", 0);
    if (tcp) {
        // TCP доставляет пакеты по порядку — очередь переупорядочивания RTP не нужна (FFmpeg по умолчанию её для TCP
        // отключает, как и ZoneMinder). С очередью при перезапуске нумерации RTP на регистраторе (камера
        // переподключилась к NVR) все следующие пакеты считались «опоздавшими» и выбрасывались: соединение живо,
        // данные идут, а кадров нет — картинка «зависала».
        av_dict_set(&o, "fflags", "nobuffer+genpts", 0);
        av_dict_set(&o, "reorder_queue_size", "0", 0);
    } else {
        // Живой просмотр обрабатывает признак повреждения сам, чтобы дождаться нового ключевого кадра.
        av_dict_set(&o, "fflags", live ? "nobuffer+genpts" : "nobuffer+discardcorrupt+genpts", 0);
        av_dict_set(&o, "max_delay", live ? "750000" : "500000", 0);
        av_dict_set(&o, "reorder_queue_size", live ? "256" : "64", 0);
        av_dict_set(&o, "buffer_size", "4194304", 0); // приёмный буфер UDP
    }
    // Короткий анализ: кодек и параметры берутся из SDP, ждать долго не нужно
    av_dict_set(&o, "analyzeduration", "1500000", 0);
    av_dict_set(&o, "probesize", "1000000", 0);
    av_dict_set(&o, "user_agent", "DNO.CAM Viewer", 0);
    return o;
}

struct FrameDeleter {
    void operator()(AVFrame *f) const { av_frame_free(&f); }
};

bool isDisplayFormat(int fmt)
{
    return fmt == AV_PIX_FMT_NV12 || fmt == AV_PIX_FMT_YUV420P || fmt == AV_PIX_FMT_YUVJ420P;
}

QString prettyCodec(AVCodecID id)
{
    switch (id) {
    case AV_CODEC_ID_H264: return "H.264";
    case AV_CODEC_ID_HEVC: return "H.265";
    case AV_CODEC_ID_MJPEG: return "MJPEG";
    case AV_CODEC_ID_MPEG4: return "MPEG-4";
    default: return QString::fromLatin1(avcodec_get_name(id)).toUpper();
    }
}

} // namespace

// Перевод декодированного звука в нужный формат (16 бит, заданные число каналов и частота)
struct StreamDecoder::Resampler {
    int outCh, outRate;
    SwrContext *swr = nullptr;
    int rate = 0, fmt = -1, ch = 0;
    QByteArray buf;
    ~Resampler() { swr_free(&swr); }
    // Возврат: число отсчётов (на канал) в buf
    int convert(const AVFrame *f)
    {
        const int c = ff::channels(f);
        if (swr && (f->sample_rate != rate || f->format != fmt || c != ch))
            swr_free(&swr); // параметры звука поменялись на ходу
        if (!swr) {
            swr = ff::makeSwr(outCh, AV_SAMPLE_FMT_S16, outRate, f);
            rate = f->sample_rate;
            fmt = f->format;
            ch = c;
        }
        if (!swr || f->sample_rate <= 0)
            return 0;
        const int maxOut = int(av_rescale_rnd(f->nb_samples, outRate, f->sample_rate, AV_ROUND_UP)) + 256;
        buf.resize(maxOut * 2 * outCh);
        uint8_t *outPtr = reinterpret_cast<uint8_t *>(buf.data());
        const int n = swr_convert(swr, &outPtr, maxOut, const_cast<const uint8_t **>(f->extended_data), f->nb_samples);
        return std::max(0, n);
    }
};

int decoderInterruptCb(void *opaque)
{
    auto *d = static_cast<StreamDecoder *>(opaque);
    const int64_t now = av_gettime_relative();
    // Сторож «нет новых кадров» прерывает и ожидание данных (иначе ждали бы тайм-аут сокета 15 с)
    return d->stop_.load() || now > d->deadline_.load() ||
           (d->watch_.load() && now - d->lastFrameUs_.load() > kNoFramesUs);
}

StreamDecoder::StreamDecoder(const Options &opt) : opt_(opt)
{
    thread_ = std::thread([this] { run(); });
}

StreamDecoder::~StreamDecoder()
{
    stop_ = true;
    if (thread_.joinable())
        thread_.join();
    for (AVPacket *p : sideQ_)
        av_packet_free(&p);
    avcodec_parameters_free(&sidePar_);
}

FramePtr StreamDecoder::latest(uint64_t *seq) const
{
    std::lock_guard<std::mutex> lk(m_);
    if (seq)
        *seq = seq_.load();
    return frame_;
}

std::shared_ptr<D3DFrameOut> StreamDecoder::gpuOut() const
{
    std::lock_guard<std::mutex> lk(m_);
    return gpuOut_;
}

FramePtr StreamDecoder::toCpu(const AVFrame *f)
{
    if (!f || f->format != AV_PIX_FMT_D3D11)
        return FramePtr();
    AVFrame *o = av_frame_alloc();
    if (av_hwframe_transfer_data(o, f, 0) < 0) {
        av_frame_free(&o);
        return FramePtr();
    }
    av_frame_copy_props(o, f);
    return FramePtr(o, FrameDeleter());
}

FramePtr StreamDecoder::latestCpu(uint64_t *seq) const
{
    FramePtr f = latest(seq);
    if (f && f->format == AV_PIX_FMT_D3D11)
        return toCpu(f.get());
    return f;
}

QString StreamDecoder::statusText() const
{
    std::lock_guard<std::mutex> lk(m_);
    return status_;
}

QString StreamDecoder::codecInfo() const
{
    std::lock_guard<std::mutex> lk(m_);
    return codecInfo_;
}

QString StreamDecoder::recordingFile() const
{
    std::lock_guard<std::mutex> lk(m_);
    return recFile_;
}

void StreamDecoder::startRecording(const QString &basePath)
{
    {
        std::lock_guard<std::mutex> lk(m_);
        recBase_ = basePath;
        recFile_.clear();
    }
    recPart_ = 0;
    recStartedMs_ = QDateTime::currentMSecsSinceEpoch();
    recWanted_ = true;
}

void StreamDecoder::stopRecording()
{
    recWanted_ = false; // файл закроет поток приёма на следующем пакете / при выходе
}

void StreamDecoder::run()
{
    // Паузы между попытками со случайным разбросом: каналы, отвалившиеся одновременно (затор в сети),
    // переподключаются вразнобой, а не все в одну секунду
    std::mt19937 rng(std::random_device{}() ^ uint32_t(reinterpret_cast<uintptr_t>(this)));
    auto jitter = [&rng](int ms, double spread) {
        std::uniform_real_distribution<double> d(1.0 - spread, 1.0 + spread);
        return int(ms * d(rng));
    };
    int backoffMs = 1000;
    int noVideoTries = 0; // подряд «на канале нет видео»
    while (!stop_) {
        state_ = int(State::Connecting);
        noVideo_ = false;
        const bool hadFrames = session();
        closeRecorder();
        kbps_ = 0;
        fps_ = 0;
        if (stop_)
            break;
        state_ = int(State::Error);
        if (archiveAccessDenied_)
            break;
        if (!hadFrames && !opt_.fastUrl.isEmpty()) {
            // Прошивка без выгрузки: один раз пробуем RTSP с той же начальной позиции.
            opt_.fastUrl.clear();
            continue;
        }
        int waitMs;
        if (hadFrames) {
            failures_ = 0;
            if (opt_.playback) {
                // Архив закончился (или оборвался) — не начинаем заново с того же места
                state_ = int(State::Ended);
                std::lock_guard<std::mutex> lk(m_);
                status_ = QObject::tr("Конец записи");
                break;
            }
            ++drops_;
            waitMs = jitter(1000, 0.5); // обрыв работавшего потока — быстро, 0.5…1.5 с
            backoffMs = 1000;
        } else {
            ++failures_;
            // Камеры на канале нет — после 5 попыток больше не стучимся (снова — «Переподключить» в меню плитки)
            noVideoTries = noVideo_ ? noVideoTries + 1 : 0;
            if (noVideoTries >= 5) {
                {
                    std::lock_guard<std::mutex> lk(m_);
                    status_ = QObject::tr("Нет видео на канале — подключение остановлено.\n"
                                          "Повторить: правая кнопка → «Переподключить»");
                }
                StreamLog::write(QString("%1: на канале нет видео, после %2 попыток подключение остановлено")
                                     .arg(maskedUrl(opt_.url)).arg(noVideoTries));
                break;
            }
            if (failures_ <= 3 || failures_ % 10 == 0) // в журнал — первые неудачи и затем каждая десятая
                StreamLog::write(QString("%1: не подключено (попытка %2) — %3").arg(maskedUrl(opt_.url)).arg(failures_.load()).arg(statusText()));
            waitMs = jitter(backoffMs, 0.3);
            backoffMs = std::min(backoffMs * 2, 10000);
        }
        for (int waited = 0; waited < waitMs && !stop_; waited += 50)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    closeRecorder();
}

// ---------------- Запись без перекодирования ----------------

namespace {

std::atomic<int> g_finalizers{0};

// Фрагментированный MP4 (пишется во время записи, чтобы файл не терялся при сбое) не имеет общего
// индекса — многие плееры не могут по нему перематывать. После остановки перепаковываем его
// без перекодирования в обычный MP4 с индексом в начале. При ошибке исходный файл остаётся.
bool remuxToIndexedMp4(const QString &file)
{
    const QString tmp = file + ".tmp.mp4";
    const QByteArray inPath = file.toUtf8(), outPath = tmp.toUtf8();
    AVFormatContext *in = nullptr, *out = nullptr;
    bool ok = false;
    if (avformat_open_input(&in, inPath.constData(), nullptr, nullptr) < 0)
        return false;
    if (avformat_find_stream_info(in, nullptr) >= 0 &&
        avformat_alloc_output_context2(&out, nullptr, "mp4", outPath.constData()) >= 0 && out) {
        bool streamsOk = true;
        for (unsigned i = 0; i < in->nb_streams; ++i) {
            AVStream *s = avformat_new_stream(out, nullptr);
            if (!s || avcodec_parameters_copy(s->codecpar, in->streams[i]->codecpar) < 0) {
                streamsOk = false;
                break;
            }
            s->codecpar->codec_tag = in->streams[i]->codecpar->codec_tag;
            s->time_base = in->streams[i]->time_base;
        }
        AVDictionary *mo = nullptr;
        av_dict_set(&mo, "movflags", "+faststart", 0);
        if (streamsOk && avio_open(&out->pb, outPath.constData(), AVIO_FLAG_WRITE) >= 0) {
            if (avformat_write_header(out, &mo) >= 0) {
                AVPacket *pkt = av_packet_alloc();
                ok = true;
                while (av_read_frame(in, pkt) >= 0) {
                    const AVRational itb = in->streams[pkt->stream_index]->time_base;
                    av_packet_rescale_ts(pkt, itb, out->streams[pkt->stream_index]->time_base);
                    pkt->pos = -1;
                    if (av_interleaved_write_frame(out, pkt) < 0) {
                        ok = false;
                        break;
                    }
                }
                av_packet_free(&pkt);
                if (av_write_trailer(out) < 0)
                    ok = false;
            }
            avio_closep(&out->pb);
        }
        av_dict_free(&mo);
    }
    if (out)
        avformat_free_context(out);
    avformat_close_input(&in);
    if (ok) {
        QFile::remove(file);
        ok = QFile::rename(tmp, file);
    }
    if (!ok)
        QFile::remove(tmp);
    return ok;
}

} // namespace

void StreamDecoder::waitFinalizers(int timeoutMs)
{
    for (int waited = 0; g_finalizers.load() > 0 && waited < timeoutMs; waited += 50)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
}

void StreamDecoder::closeRecorder()
{
    if (!recCtx_)
        return;
    av_write_trailer(recCtx_);
    const bool fragmented = QString(recCtx_->oformat->name).contains("mp4");
    const QString file = QString::fromUtf8(recCtx_->url);
    if (!(recCtx_->oformat->flags & AVFMT_NOFILE))
        avio_closep(&recCtx_->pb);
    if (fragmented) {
        ++g_finalizers;
        std::thread([file] {
            remuxToIndexedMp4(file);
            --g_finalizers;
        }).detach();
    }
    avformat_free_context(recCtx_);
    recCtx_ = nullptr;
    recV_ = recA_ = -1;
    recSideA_ = false;
    recStartUs_ = INT64_MIN;
    recLastDts_[0] = recLastDts_[1] = INT64_MIN;
}

void StreamDecoder::recordPacket(AVFormatContext *in, const AVPacket *pkt, int vidx, int aidx)
{
    if (!recWanted_) {
        closeRecorder();
        return;
    }
    const bool isVideo = pkt->stream_index == vidx;
    const bool isAudio = aidx >= 0 && pkt->stream_index == aidx;
    if (!isVideo && !isAudio)
        return;

    if (!recCtx_) {
        // Файл начинается с ключевого кадра
        if (!isVideo || !(pkt->flags & AV_PKT_FLAG_KEY))
            return;
        const AVCodecParameters *vp = in->streams[vidx]->codecpar;
        const AVCodecParameters *ap = aidx >= 0 ? in->streams[aidx]->codecpar : nullptr;
        // MJPEG-камера: звук идёт отдельным потоком HTTP. Ещё подключается — файл начнём чуть позже (до 4 с),
        // иначе весь кусок записи остался бы без звука
        if (!ap && sideState_ == 1) {
            const int64_t now = av_gettime_relative();
            if (recWaitUs_ == 0)
                recWaitUs_ = now;
            if (now - recWaitUs_ < 4000000)
                return;
        }
        recWaitUs_ = 0;
        AVCodecParameters *sidePar = nullptr;
        if (!ap) {
            std::lock_guard<std::mutex> lk(sideM_);
            if (sidePar_) {
                sidePar = avcodec_parameters_alloc();
                avcodec_parameters_copy(sidePar, sidePar_);
                ap = sidePar;
            }
        }
        // MP4 (фрагментированный — читается, даже если запись прервана), если кодеки подходят; иначе MKV
        const bool mp4 = (vp->codec_id == AV_CODEC_ID_H264 || vp->codec_id == AV_CODEC_ID_HEVC) &&
                         (!ap || ap->codec_id == AV_CODEC_ID_AAC);
        QString base;
        {
            std::lock_guard<std::mutex> lk(m_);
            base = recBase_;
        }
        const QString file = base + (recPart_ > 0 ? QString("_часть%1").arg(recPart_ + 1) : QString()) +
                             (mp4 ? ".mp4" : ".mkv");
        QDir().mkpath(QFileInfo(file).absolutePath());
        const QByteArray path = file.toUtf8();
        bool opened = false;
        // Вторая попытка — без звука: звук этого кодека в контейнер не пишется
        for (int attempt = 0; attempt < 2 && !opened; ++attempt) {
            const bool withAudio = ap && ap->codec_id != AV_CODEC_ID_NONE && attempt == 0;
            if (attempt == 1 && !(ap && ap->codec_id != AV_CODEC_ID_NONE))
                break;
            if (avformat_alloc_output_context2(&recCtx_, nullptr, mp4 ? "mp4" : "matroska", path.constData()) < 0 ||
                !recCtx_)
                break;
            AVStream *vs = avformat_new_stream(recCtx_, nullptr);
            avcodec_parameters_copy(vs->codecpar, vp);
            vs->codecpar->codec_tag = 0;
            if (mp4 && vp->codec_id == AV_CODEC_ID_HEVC)
                vs->codecpar->codec_tag = MKTAG('h', 'v', 'c', '1'); // воспроизводится в Windows / QuickTime
            vs->time_base = AVRational{1, 90000};
            recV_ = 0;
            recA_ = -1;
            if (withAudio) {
                AVStream *as = avformat_new_stream(recCtx_, nullptr);
                avcodec_parameters_copy(as->codecpar, ap);
                as->codecpar->codec_tag = 0;
                as->time_base = AVRational{1, ap->sample_rate > 0 ? ap->sample_rate : 8000};
                recA_ = 1;
            }
            recSideA_ = withAudio && sidePar;
            AVDictionary *mo = nullptr;
            if (mp4)
                av_dict_set(&mo, "movflags", "frag_keyframe+empty_moov+default_base_moof", 0);
            if (avio_open(&recCtx_->pb, path.constData(), AVIO_FLAG_WRITE) >= 0 && avformat_write_header(recCtx_, &mo) >= 0) {
                opened = true;
            } else {
                if (recCtx_->pb)
                    avio_closep(&recCtx_->pb);
                avformat_free_context(recCtx_);
                recCtx_ = nullptr;
                QFile::remove(file);
            }
            av_dict_free(&mo);
        }
        avcodec_parameters_free(&sidePar);
        if (!opened) {
            if (recCtx_) {
                avformat_free_context(recCtx_);
                recCtx_ = nullptr;
            }
            recV_ = recA_ = -1;
            recSideA_ = false;
            recWanted_ = false;
            std::lock_guard<std::mutex> lk(m_);
            status_ = QObject::tr("Не удалось начать запись в %1").arg(file);
            return;
        }
        {
            std::lock_guard<std::mutex> lk(m_);
            recFile_ = file;
        }
        ++recPart_;
        const int64_t ts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
        recStartUs_ = av_rescale_q(ts, in->streams[vidx]->time_base, AV_TIME_BASE_Q);
    }

    const int outIdx = isVideo ? recV_ : (recSideA_ ? -1 : recA_);
    if (outIdx < 0)
        return;
    const AVRational inTb = in->streams[pkt->stream_index]->time_base;
    const AVRational outTb = recCtx_->streams[outIdx]->time_base;
    int64_t pts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
    int64_t dts = pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pts;
    if (pts == AV_NOPTS_VALUE)
        return;
    const int64_t ptsUs = av_rescale_q(pts, inTb, AV_TIME_BASE_Q) - recStartUs_;
    const int64_t dtsUs = av_rescale_q(dts, inTb, AV_TIME_BASE_Q) - recStartUs_;
    if (ptsUs < 0 || dtsUs < 0)
        return; // звук до начала записи
    AVPacket *out = av_packet_clone(pkt);
    out->stream_index = outIdx;
    out->pts = av_rescale_q(ptsUs, AV_TIME_BASE_Q, outTb);
    out->dts = av_rescale_q(dtsUs, AV_TIME_BASE_Q, outTb);
    if (recLastDts_[outIdx] != INT64_MIN && out->dts <= recLastDts_[outIdx]) {
        out->dts = recLastDts_[outIdx] + 1;
        if (out->pts < out->dts)
            out->pts = out->dts;
    }
    recLastDts_[outIdx] = out->dts;
    out->duration = av_rescale_q(pkt->duration, inTb, outTb);
    out->pos = -1;
    if (av_interleaved_write_frame(recCtx_, out) < 0) {
        // Ошибка записи (диск заполнен и т.п.) — останавливаем
        recWanted_ = false;
    }
    av_packet_free(&out);
}

// ---------------- Сессия: подключение и приём ----------------
//
// Два потока выполнения на сессию:
//  - приём (этот поток): только читает сеть, пишет файл записи и кладёт пакеты в очередь — сеть выбирается
//    без задержек, буфер TCP у камеры не переполняется, keep-alive RTSP уходят вовремя;
//  - декодирование: берёт пакеты из очереди. Если декодер не успевает (пик нагрузки, пачка кадров после
//    затора в сети), очередь не растёт бесконечно: накопленное видео выбрасывается до следующего ключевого
//    кадра — картинка на мгновение «перепрыгивает», но соединение не рвётся.

namespace {

// Отставание меряем по реальному времени (сколько пакет пролежал в очереди), а не по меткам времени пакетов:
// FFmpeg пересчитывает метки RTSP после первого отчёта RTCP — скачок принимался за отставание, видео выбрасывалось
// до следующего ключевого кадра и картинка «зависала» на 10–15 с.
constexpr int64_t kMaxLagUs = 4000000;              // самый старый видеопакет ждёт больше 4 с — декодер не догоняет
constexpr int kMaxQueuedVideo = 600;
constexpr int64_t kMaxQueuedBytes = 96 * 1024 * 1024;

struct PacketQueue {
    std::mutex m;
    std::condition_variable cv;
    std::deque<AVPacket *> q; // nullptr — сбросить декодер (после выброса пакетов)
    int video = 0;
    int64_t bytes = 0;
    bool closed = false;
    std::deque<int64_t> arrivals; // время прихода видеопакетов в очереди (в том же порядке)

    ~PacketQueue()
    {
        for (auto *p : q)
            av_packet_free(&p);
    }
};

// Ограничение одновременных подключений: при заторе в сети отваливается много каналов сразу, и если все
// разом начнут переподключаться (тем более к одному регистратору) — сеть и регистратор добиваются окончательно.
class ConnectGate {
public:
    static ConnectGate &instance()
    {
        static ConnectGate g;
        return g;
    }
    bool enter(const std::string &host, const std::atomic<bool> &stop)
    {
        std::unique_lock<std::mutex> lk(m_);
        while (!stop.load()) {
            if (total_ < kTotal && perHost_[host] < kPerHost) {
                ++total_;
                ++perHost_[host];
                return true;
            }
            cv_.wait_for(lk, std::chrono::milliseconds(100));
        }
        return false;
    }
    void leave(const std::string &host)
    {
        std::lock_guard<std::mutex> lk(m_);
        --total_;
        if (--perHost_[host] <= 0)
            perHost_.erase(host);
        cv_.notify_all();
    }

private:
    static constexpr int kTotal = 48;   // всего рукопожатий RTSP одновременно
    static constexpr int kPerHost = 16; // к одному устройству (регистратор на 16 каналов — сразу весь)
    std::mutex m_;
    std::condition_variable cv_;
    int total_ = 0;
    std::map<std::string, int> perHost_;
};

std::string hostOf(const QString &url)
{
    const QUrl u(url);
    return (u.host() + ":" + QString::number(u.port(554))).toStdString();
}

} // namespace

bool StreamDecoder::session()
{
    AVFormatContext *fmt = avformat_alloc_context();
    fmt->interrupt_callback.callback = decoderInterruptCb;
    fmt->interrupt_callback.opaque = this;

    AVCodecContext *dec = nullptr;
    AVCodecContext *adec = nullptr;
    AVBufferRef *hwDev = nullptr;
    AVPacket *pkt = av_packet_alloc();
    QString hwName;
    std::atomic<bool> gotFrames{false};

    auto setStatus = [this](const QString &s) {
        std::lock_guard<std::mutex> lk(m_);
        status_ = s;
    };
    std::unique_ptr<FrameSource> xm; // архив XMeye / CamHi: свой протокол вместо RTSP
    AVIOContext *xmIo = nullptr;
    auto cleanup = [&] {
        av_packet_free(&pkt);
        avcodec_free_context(&dec);
        avcodec_free_context(&adec);
        av_buffer_unref(&hwDev);
        avformat_close_input(&fmt);
        if (fmt)
            avformat_free_context(fmt);
        if (xmIo) { // свой AVIOContext FFmpeg не освобождает
            av_freep(&xmIo->buffer);
            avio_context_free(&xmIo);
        }
        xm.reset();
    };

    // ---- Очередь на подключение ----
    const std::string host = hostOf(opt_.url);
    {
        std::lock_guard<std::mutex> lk(m_);
        if (status_.isEmpty())
            status_ = QObject::tr("Ожидание очереди подключения…");
    }
    if (!ConnectGate::instance().enter(host, stop_)) {
        cleanup();
        return false;
    }
    struct GateHold {
        std::string host;
        bool held = true;
        void release()
        {
            if (held)
                ConnectGate::instance().leave(host);
            held = false;
        }
        ~GateHold() { release(); }
    } gate{host};

    // TRASSIR Server (токен через SDK) и сервер ЕЦХД 2-го типа (getliveurl / getarchiveurl): адрес RTSP — по запросу
    // Dahua/RVi: читаем выгрузку по мере поступления, без ожидания конца файла.
    QString openUrl = opt_.fastUrl.isEmpty() ? opt_.url : opt_.fastUrl;
    Trassir::Resolved trassir;
    if (Trassir::isPseudo(opt_.url)) {
        const bool echd = Echd::isPseudo(opt_.url);
        setStatus(echd ? QObject::tr("Запрос потока у сервера ЕЦХД…") : QObject::tr("Получение потока TRASSIR…"));
        trassir = Trassir::resolve(opt_.url, &stop_, opt_.playbackSpeed);
        if (trassir.rtsp.isEmpty()) {
            setStatus(!trassir.error.isEmpty() ? trassir.error
                      : echd             ? QObject::tr("Сервер ЕЦХД: поток не получен")
                                         : QObject::tr("TRASSIR: поток не получен"));
            cleanup();
            return false;
        }
        openUrl = trassir.rtsp;
    }

    rtspseek::Seek seek = rtspseek::take(&openUrl); // архив Hikvision: место внутри файла записи
    const bool live = !opt_.playback;
    AVDictionary *opts = rtspOptions(opt_.tcp, live);
    // У Xiaomi открытие RTSP ждёт, пока встроенный компонент согласует облачное соединение.
    const bool xiaomi = live && openUrl.startsWith("rtsp://127.0.0.1:8554/dnocam-xiaomi-");
    const int64_t openTimeout = seek.localClip ? 60000000 : (xiaomi ? 35000000 : kIoTimeoutUs);
    if (xiaomi || seek.localClip) {
#if LIBAVFORMAT_VERSION_MAJOR < 59
        av_dict_set_int(&opts, "stimeout", openTimeout, 0);
#else
        av_dict_set_int(&opts, "timeout", openTimeout, 0);
#endif
    }
    rtspseek::prepare(&opts, seek);
    if (!live && opt_.playbackSpeed > 1) {
        // При анализе архива сохраняем первые пакеты, включая ключевой кадр.
        av_dict_set(&opts, "fflags", "genpts", 0);
        if (!opt_.fastUrl.isEmpty())
            av_dict_set(&opts, "seekable", "0", 0);
        if (openUrl.startsWith("rtsp://", Qt::CaseInsensitive) && trassir.playUrl.isEmpty()) {
            // В поставляемых FFmpeg 6/7 пользовательская строка идёт в заголовки RTSP.
            // Множитель задаётся целым числом, без данных из адреса камеры.
            const QByteArray agent = "DNO.CAM Viewer\r\nScale: " + QByteArray::number(opt_.playbackSpeed) + ".0";
            av_dict_set(&opts, "user_agent", agent.constData(), 0);
        }
    }
    if (RecServer::isPlayUrl(openUrl)) { // архив службы записи: вход по токену программы
        const QByteArray h = RecServer::authHeaders();
        if (!h.isEmpty())
            av_dict_set(&opts, "headers", h.constData(), 0);
    }
    deadline_ = av_gettime_relative() + openTimeout;
    rtspseek::applyBasic(&opts, &openUrl, seek);
    const QByteArray url = openUrl.toUtf8();
    QTemporaryFile archiveFile;
    int ret;
    Options::Reader reader;
    if (opt_.remote) {
        gate.release();
        QString error;
        reader = opt_.remote(stop_, error);
        if (!reader) {
            av_dict_free(&opts);
            setStatus(error);
            cleanup();
            return false;
        }
        deadline_ = av_gettime_relative() + kIoTimeoutUs;
        auto *buf = static_cast<uint8_t *>(av_malloc(32768));
        if (buf)
            xmIo = avio_alloc_context(buf, 32768, 0, &reader, [](void *ctx, uint8_t *dst, int n) {
                int count = (*static_cast<Options::Reader *>(ctx))(dst, n);
                return count > 0 ? count : AVERROR_EOF;
            }, nullptr, nullptr);
        if (!xmIo) {
            av_free(buf);
            av_dict_free(&opts);
            setStatus(QObject::tr("Недостаточно памяти"));
            cleanup();
            return false;
        }
        fmt->pb = xmIo;
        fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
        av_dict_set(&opts, "fflags", "genpts", 0);
        av_dict_set(&opts, "format_whitelist", "matroska,webm,mov,mp4,m4a,3gp,3g2,mj2", 0);
        ret = avformat_open_input(&fmt, "", nullptr, &opts);
    } else if (FrameSource::isPseudo(opt_.url)) {
        // XMeye (DVRIP) / CamHi (файлы карты по HTTP) / EverFocus (Live.cgi) → кадры H.264/H.265 → FFmpeg через свой AVIOContext
        const QString who = FrameSource::title(opt_.url);
        const bool live = FrameSource::isLive(opt_.url);
        setStatus(live ? QObject::tr("Подключение к %1…").arg(who) : QObject::tr("Подключение к архиву %1…").arg(who));
        xm = FrameSource::create(opt_.url);
        QString err;
        if (!xm->start(opt_.url, &stop_, &err) || !xm->waitHeader(15000, &stop_)) {
            av_dict_free(&opts);
            if (err.isEmpty())
                err = xm->lastError();
            setStatus(!err.isEmpty() ? err
                      : live         ? QObject::tr("%1: нет видео").arg(who)
                                     : QObject::tr("%1: нет видео с этого момента").arg(who));
            cleanup();
            return false;
        }
        const int ioSize = 1 << 16;
        xmIo = avio_alloc_context(static_cast<unsigned char *>(av_malloc(ioSize)), ioSize, 0, xm.get(),
                                  &FrameSource::readCb, nullptr, nullptr);
        fmt->pb = xmIo;
        fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
        av_dict_free(&opts);
        av_dict_set(&opts, "framerate", QByteArray::number(xm->fps()).constData(), 0);
#if LIBAVFORMAT_VERSION_MAJOR >= 59
        const AVInputFormat *ifmt = av_find_input_format(xm->codec().toLatin1().constData());
#else
        AVInputFormat *ifmt = av_find_input_format(xm->codec().toLatin1().constData());
#endif
        ret = avformat_open_input(&fmt, "", ifmt, &opts);
    } else if (seek.file) {
        setStatus(seek.localClip ? QObject::tr("Загрузка записи Xiaomi…") : QObject::tr("Загрузка записи D-Link…"));
        gate.release();
        deadline_ = av_gettime_relative() + 60000000;
        ret = rtspseek::openFile(&fmt, url, &opts, archiveFile);
        deadline_ = av_gettime_relative() + kIoTimeoutUs;
    } else {
        ret = avformat_open_input(&fmt, url.constData(), nullptr, &opts);
    }
    av_dict_free(&opts);
    if (ret >= 0 && seek.any() && (ret = rtspseek::start(fmt, seek)) < 0)
        avformat_close_input(&fmt);
    gate.release(); // рукопожатие RTSP закончено — место в очереди другим (анализ потока идёт уже без очереди)
    if (ret >= 0 && !trassir.playUrl.isEmpty()) {
        Trassir::afterOpen(trassir, &stop_); // архив TRASSIR: «play» — после открытия потока
        deadline_ = av_gettime_relative() + kIoTimeoutUs;
    }
    if (ret < 0) {
        if (opt_.playback && !seek.localClip && (ret == AVERROR_HTTP_UNAUTHORIZED || ret == AVERROR_HTTP_FORBIDDEN || ret == AVERROR(EACCES))) {
            archiveAccessDenied_ = true;
            setStatus(QObject::tr("RTSP-воспроизведение отклонено. Проверьте доступ к архиву через экспорт."));
        } else if (ret == AVERROR_INVALIDDATA) {
            setStatus(QObject::tr("Нет видео на канале (камера не подключена или канал выключен)"));
            noVideo_ = true;
        }
        else if (seek.localClip)
            setStatus(QObject::tr("Xiaomi не передала запись с выбранного времени"));
        else if (xiaomi && (ret == AVERROR_HTTP_NOT_FOUND || ret == AVERROR(ETIMEDOUT) || ret == AVERROR_EXIT))
            setStatus(QObject::tr("Xiaomi не передала видео. Проверьте, доступна ли камера в Mi Home."));
        else if (ret == AVERROR(ETIMEDOUT) || ret == AVERROR_EXIT)
            setStatus(QObject::tr("Нет ответа от устройства"));
        else if (ret == AVERROR_HTTP_UNAUTHORIZED || ret == AVERROR(EACCES))
            setStatus(QObject::tr("Неверный логин или пароль"));
        else
            setStatus(QObject::tr("Нет подключения: %1").arg(avErr(ret)));
        if (seek.file && fmt)
            avformat_free_context(fmt);
        fmt = nullptr;
        cleanup();
        return false;
    }

    // MJPEG по HTTP (старые камеры TRENDnet, D-Link…): своих меток времени в потоке нет, FFmpeg считает их по 25 к/с —
    // запись шла бы быстрее или медленнее. Берём часы компьютера (мс).
    const bool httpMjpeg = fmt->iformat && std::strcmp(fmt->iformat->name, "mpjpeg") == 0;
    if (httpMjpeg) {
        fmt->use_wallclock_as_timestamps = 1;
        for (unsigned i = 0; i < fmt->nb_streams; ++i)
            fmt->streams[i]->time_base = AVRational{1, 1000};
    }

    deadline_ = av_gettime_relative() + kIoTimeoutUs;
    if ((ret = avformat_find_stream_info(fmt, nullptr)) < 0) {
        setStatus(QObject::tr("Ошибка анализа потока: %1").arg(avErr(ret)));
        cleanup();
        return false;
    }

    // Декодер ищем отдельно: тип аргумента av_find_best_stream различается в FFmpeg 4 и 5+
    const int vidx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    const AVCodec *codec = vidx >= 0 ? ff::nativePreviewDecoder(fmt->streams[vidx]->codecpar->codec_id) : nullptr;
    if (vidx < 0) {
        setStatus(QObject::tr("В потоке нет видео или кодек не поддерживается"));
        noVideo_ = true;
        cleanup();
        return false;
    }
    int aidx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, vidx, nullptr, 0);
    
    for (unsigned i = 0; i < fmt->nb_streams; ++i)
        if (int(i) != vidx && int(i) != aidx)
            fmt->streams[i]->discard = AVDISCARD_ALL;
    hasAudio_ = aidx >= 0;
    ++session_;

    // Звук старых камер MJPEG (TRENDnet и т. п.) — отдельный поток HTTP: ищем и играем рядом с видео
    struct SideAudio {
        std::atomic<bool> quit{false};
        std::thread t;
        ~SideAudio()
        {
            quit = true;
            if (t.joinable())
                t.join();
        }
    } sideAudio;
    sideState_ = 0;
    if (!opt_.playback && HttpAudio::applies(fmt, opt_.url, aidx)) {
        sideState_ = 1;
        sideAudio.t = std::thread([this, &sideAudio] { httpAudio(opt_.url, sideAudio.quit); });
    }

    // ---- Видеодекодер ----
    HwSmallSlot hwSmall;
    const bool restricted = ff::isPreviewVideo(fmt->streams[vidx]->codecpar->codec_id) && !codec;
    if (restricted) {
        dec=ff::openPreviewDecoder(fmt->streams[vidx]->codecpar,fmt->streams[vidx]->time_base,opt_.hwDecode && !forceSoftware_,2);
        if(!dec){
#ifdef __linux__
            setStatus(QObject::tr("Нет доступного аппаратного декодера H.264/H.265. Нужен поддерживаемый драйвер или внешний FFmpeg 6.x (DNO_CAM_EXTERNAL_FFMPEG). Запись и экспорт исходного потока могут работать без декодирования."));
#else
            setStatus(QObject::tr("DNO.CAM: no compatible H.264/HEVC decoder. Install a supported system codec or choose an authorized external FFmpeg runtime."));
#endif
            cleanup();return false;
        }
        hwName=QString::fromLatin1(dec->codec->name);
    } else {
        if(!codec){setStatus(QObject::tr("Decoder unavailable in this runtime"));cleanup();return false;}
    dec = avcodec_alloc_context3(codec);
    avcodec_parameters_to_context(dec, fmt->streams[vidx]->codecpar);
    dec->pkt_timebase=fmt->streams[vidx]->time_base;
    dec->flags |= AV_CODEC_FLAG_LOW_DELAY;
    dec->flags2 |= AV_CODEC_FLAG2_FAST;

    bool useHw = opt_.hwDecode && !forceSoftware_;
    const AVCodecParameters *vpar0 = fmt->streams[vidx]->codecpar;
    const bool small = qint64(vpar0->width) * vpar0->height < 1280LL * 720;
    {
        if (useHw && small) {
            if (g_hwSmall.fetch_add(1) < hwSmallLimit())
                hwSmall.on = true;
            else {
                --g_hwSmall;
                useHw = false;
            }
        }
    }
    if (useHw) {
        for (AVHWDeviceType type : hwPreference()) {
            AVPixelFormat hwFmt = AV_PIX_FMT_NONE;
            for (int i = 0;; ++i) {
                const AVCodecHWConfig *cfg = avcodec_get_hw_config(codec, i);
                if (!cfg)
                    break;
                if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) && cfg->device_type == type) {
                    hwFmt = cfg->pix_fmt;
                    break;
                }
            }
            if (hwFmt == AV_PIX_FMT_NONE)
                continue;
            hwDev = hwDevices().get(type);
            if (!hwDev)
                continue;
            dec->hw_device_ctx = av_buffer_ref(hwDev);
            dec->opaque = reinterpret_cast<void *>(intptr_t(hwFmt));
            dec->get_format = pickFormat;
            // Zero-copy: последний кадр держится вне декодера (и плиткой на время вывода) — запас поверхностей
            if (type == AV_HWDEVICE_TYPE_D3D11VA)
                dec->extra_hw_frames = 2;
            hwName = QString::fromLatin1(av_hwdevice_get_type_name(type)).toUpper();
            break;
        }
    }
    if (hwName.isEmpty()) {
        if (hwSmall.on) { // устройство не нашлось — место в лимите не занимаем
            --g_hwSmall;
            hwSmall.on = false;
        }
        // Мелкий кадр — один поток: на стене из сотни таких потоков потоки срезов только мешают друг другу
        dec->thread_count = small ? 1 : (opt_.lowRes ? 2 : 0);
        dec->thread_type = FF_THREAD_SLICE;
    }
    if ((ret = avcodec_open2(dec, codec, nullptr)) < 0) {
        setStatus(QObject::tr("Не удалось открыть декодер %1: %2").arg(codec->name).arg(avErr(ret)));
        if (!hwName.isEmpty())
            forceSoftware_ = true;
        cleanup();
        return false;
    }

    }
    if (aidx >= 0) adec=ff::openPreviewDecoder(fmt->streams[aidx]->codecpar,fmt->streams[aidx]->time_base);
    const bool audioUnavailable = aidx >= 0 && !adec;
    if(audioUnavailable) StreamLog::write(QStringLiteral("DNO.CAM: audio decoder unavailable (%1); original compressed audio remains available for remux.").arg(avcodec_get_name(fmt->streams[aidx]->codecpar->codec_id)));

    const AVPixelFormat hwPixFmt = restricted ? AV_PIX_FMT_NONE : AVPixelFormat(reinterpret_cast<intptr_t>(dec->opaque));
    const QString codecName = prettyCodec(dec->codec_id);
    auto updateInfo = [&](int w, int h) {
        std::lock_guard<std::mutex> lk(m_);
        codecInfo_ = QString("%1 %2×%3").arg(codecName).arg(w).arg(h);
        status_ = QString("%1 %2x%3 %4").arg(codecName).arg(w).arg(h).arg(hwName.isEmpty() ? "CPU" : hwName) + (audioUnavailable ? QObject::tr(" · audio decoder unavailable") : QString());
    };
    updateInfo(dec->width, dec->height);
    StreamLog::write(QString("%1: подключено — %2 %3x%4 %5 [rtsp %6]")
                         .arg(maskedUrl(opt_.url), codecName)
                         .arg(dec->width)
                         .arg(dec->height)
                         .arg(hwName.isEmpty() ? "CPU" : hwName)
                         .arg(reinterpret_cast<quintptr>(fmt), 0, 16));

    // ================= Поток декодирования =================
    PacketQueue queue;
    std::atomic<bool> decodeFailed{false};
    std::atomic<int> framesDecoded{0};
    lastFrameUs_ = av_gettime_relative(); // время последнего показанного кадра (сторож)
    watch_ = false;
    std::thread decoder([&] {
        AVFrame *frm = av_frame_alloc();
        AVFrame *afrm = av_frame_alloc();
        SwsContext *sws = nullptr;
        SwrContext *swr = nullptr;
        int consecutiveErrors = 0;
        int64_t lastShowUs = 0; // время последнего показанного кадра — для ограничения темпа (setMaxFps)
        bool needKey = true; // декодирование начинаем с ключевого кадра
        for (;;) {
            AVPacket *p = nullptr;
            {
                std::unique_lock<std::mutex> lk(queue.m);
                queue.cv.wait(lk, [&] { return queue.closed || !queue.q.empty(); });
                if (queue.q.empty())
                    break; // закрыта и пуста
                p = queue.q.front();
                queue.q.pop_front();
                if (p) {
                    queue.bytes -= p->size;
                    if (p->stream_index == vidx) {
                        --queue.video;
                        if (!queue.arrivals.empty())
                            queue.arrivals.pop_front();
                    }
                }
            }
            if (!p) { // пакеты выброшены — начинаем с ключевого кадра
                avcodec_flush_buffers(dec);
                needKey = true;
                continue;
            }
            // ---- Звук ----
            if (p->stream_index == aidx) {
                if (adec && audioOn_ && avcodec_send_packet(adec, p) >= 0) {
                    while (avcodec_receive_frame(adec, afrm) >= 0) {
                        if (!swr)
                            swr = ff::makeSwr(2, AV_SAMPLE_FMT_S16, AudioOutput::kRate, afrm);
                        if (swr) {
                            const int maxOut = int(av_rescale_rnd(afrm->nb_samples, AudioOutput::kRate,
                                                                  afrm->sample_rate, AV_ROUND_UP)) + 256;
                            QByteArray buf(maxOut * 4, Qt::Uninitialized);
                            uint8_t *outPtr = reinterpret_cast<uint8_t *>(buf.data());
                            const int n = swr_convert(swr, &outPtr, maxOut,
                                                      const_cast<const uint8_t **>(afrm->extended_data), afrm->nb_samples);
                            if (n > 0)
                                AudioOutput::instance().push(this, buf.constData(), n * 4);
                        }
                        av_frame_unref(afrm);
                    }
                }
                av_packet_free(&p);
                continue;
            }
            // ---- Видео ----
            if (needKey && !(p->flags & AV_PKT_FLAG_KEY)) {
                av_packet_free(&p);
                continue;
            }
            needKey = false;
            int r = avcodec_send_packet(dec, p);
            av_packet_free(&p);
            if (r < 0 && r != AVERROR(EAGAIN)) {
                if (++consecutiveErrors > 100) {
                    if (!hwName.isEmpty())
                        forceSoftware_ = true;
                    setStatus(QObject::tr("Ошибки декодирования: %1").arg(avErr(r)));
                    decodeFailed = true;
                    break;
                }
                if (live && r == AVERROR_INVALIDDATA) {
                    avcodec_flush_buffers(dec);
                    needKey = true;
                }
                continue;
            }
            while ((r = avcodec_receive_frame(dec, frm)) >= 0) {
                consecutiveErrors = 0;
                if (live && ((frm->flags & AV_FRAME_FLAG_CORRUPT) || frm->decode_error_flags)) {
                    av_frame_unref(frm);
                    avcodec_flush_buffers(dec);
                    needKey = true;
                    break;
                }
                // Темп показа ограничен (мелкая плитка на стене): кадр декодирован, но из GPU не тащим и не выдаём —
                // экономим av_hwframe_transfer_data и загрузку текстуры. Запись и звук идут отдельными ветками, их не трогает.
                const int mf = maxFps_.load(std::memory_order_relaxed);
                if (mf > 0 && lastShowUs != 0 && av_gettime_relative() - lastShowUs < 1000000 / mf) {
                    av_frame_unref(frm);
                    continue;
                }
                lastShowUs = av_gettime_relative();
                AVFrame *out = av_frame_alloc();
                const int gw = gpuW_.load(std::memory_order_relaxed), gh = gpuH_.load(std::memory_order_relaxed);
                if (frm->format == AV_PIX_FMT_D3D11 && gw > 0 && gh > 0 && !gpuBroken_) {
                    // zero-copy: кадр остаётся в видеопамяти; текстура для плитки — здесь же, в потоке декодера
                    // (интерфейс не берёт общую блокировку устройства)
                    std::shared_ptr<D3DFrameOut> go;
                    {
                        std::lock_guard<std::mutex> lk(m_);
                        if (!gpuOut_)
                            gpuOut_ = std::make_shared<D3DFrameOut>();
                        go = gpuOut_;
                    }
                    if (!go->process(frm, gw, gh)) {
                        gpuBroken_ = true;
                        StreamLog::write(QStringLiteral("%1: zero-copy выключен для потока — %2")
                                             .arg(maskedUrl(opt_.url), go->error()));
                        std::lock_guard<std::mutex> lk(m_);
                        gpuOut_.reset();
                    }
                    av_frame_move_ref(out, frm); // сам кадр — для снимков и веба (latestCpu)
                } else if (frm->format == hwPixFmt && !hwName.isEmpty()) {
                    if (av_hwframe_transfer_data(out, frm, 0) < 0) {
                        av_frame_free(&out);
                        av_frame_unref(frm);
                        continue;
                    }
                    av_frame_copy_props(out, frm);
                    av_frame_unref(frm);
                } else {
                    av_frame_move_ref(out, frm);
                }
                if (out->format != AV_PIX_FMT_D3D11 && !isDisplayFormat(out->format)) {
                    sws = sws_getCachedContext(sws, out->width, out->height, AVPixelFormat(out->format), out->width,
                                               out->height, AV_PIX_FMT_YUV420P, SWS_FAST_BILINEAR, nullptr, nullptr,
                                               nullptr);
                    AVFrame *conv = av_frame_alloc();
                    conv->format = AV_PIX_FMT_YUV420P;
                    conv->width = out->width;
                    conv->height = out->height;
                    if (!sws || av_frame_get_buffer(conv, 32) < 0) {
                        av_frame_free(&conv);
                        av_frame_free(&out);
                        continue;
                    }
                    sws_scale(sws, out->data, out->linesize, 0, out->height, conv->data, conv->linesize);
                    av_frame_copy_props(conv, out);
                    av_frame_free(&out);
                    out = conv;
                }
                const int w = out->width, h = out->height;
                {
                    std::lock_guard<std::mutex> lk(m_);
                    frame_ = FramePtr(out, FrameDeleter());
                    seq_.fetch_add(1, std::memory_order_release);
                }
                if (!gotFrames.exchange(true)) {
                    state_ = int(State::Playing);
                    updateInfo(w, h);
                }
                ++framesDecoded;
                lastFrameUs_ = av_gettime_relative();
            }
            if (live && r == AVERROR_INVALIDDATA) {
                avcodec_flush_buffers(dec);
                needKey = true;
            }
        }
        sws_freeContext(sws);
        swr_free(&swr);
        av_frame_free(&frm);
        av_frame_free(&afrm);
    });

    auto push = [&](AVPacket *src, bool video, bool &dropUntilKey) {
        std::lock_guard<std::mutex> lk(queue.m);
        if (video) {
            if (live && (src->flags & AV_PKT_FLAG_CORRUPT)) {
                if (!dropUntilKey) {
                    queue.q.push_back(nullptr);
                    queue.cv.notify_one();
                }
                dropUntilKey = true;
                return;
            }
            if (dropUntilKey) {
                if (!(src->flags & AV_PKT_FLAG_KEY))
                    return;
                dropUntilKey = false;
            }
            const int64_t nowUs = av_gettime_relative();
            bool lagging = (!queue.arrivals.empty() && nowUs - queue.arrivals.front() > kMaxLagUs) ||
                           queue.video >= kMaxQueuedVideo || queue.bytes >= kMaxQueuedBytes;
            if (lagging) {
                // Декодер отстал. Если новый пакет — ключевой, всё накопленное видео не нужно.
                // Иначе продолжаем с последнего ключевого кадра в очереди: всё видео до него выбрасываем.
                auto keep = queue.q.end();
                if (!(src->flags & AV_PKT_FLAG_KEY))
                    for (auto it = queue.q.end(); it != queue.q.begin();) {
                        --it;
                        if (*it && (*it)->stream_index == vidx && ((*it)->flags & AV_PKT_FLAG_KEY)) {
                            keep = it;
                            break;
                        }
                    }
                // Ключевой кадр уже первый в очереди (длинная группа кадров) — выбрасывать нечего
                bool anyBefore = keep == queue.q.end();
                for (auto it = queue.q.begin(); !anyBefore && it != keep; ++it)
                    anyBefore = *it && (*it)->stream_index == vidx;
                if (!anyBefore && queue.video < kMaxQueuedVideo && queue.bytes < kMaxQueuedBytes)
                    lagging = false;
            }
            if (lagging) {
                auto keep = queue.q.end();
                if (!(src->flags & AV_PKT_FLAG_KEY))
                    for (auto it = queue.q.end(); it != queue.q.begin();) {
                        --it;
                        if (*it && (*it)->stream_index == vidx && ((*it)->flags & AV_PKT_FLAG_KEY)) {
                            keep = it;
                            break;
                        }
                    }
                const bool haveKey = keep != queue.q.end() || (src->flags & AV_PKT_FLAG_KEY);
                std::deque<AVPacket *> rest;
                bool marked = false;
                for (auto it = queue.q.begin(); it != queue.q.end(); ++it) {
                    AVPacket *q = *it;
                    const bool isVideo = q && q->stream_index == vidx;
                    if (it == keep && !marked) {
                        rest.push_back(nullptr); // сброс декодера перед ключевым кадром
                        marked = true;
                    }
                    if (isVideo && (keep == queue.q.end() || it < keep)) {
                        queue.bytes -= q->size;
                        --queue.video;
                        if (!queue.arrivals.empty())
                            queue.arrivals.pop_front(); // выбрасываются всегда самые старые видеопакеты
                        av_packet_free(&q);
                        continue;
                    }
                    rest.push_back(q);
                }
                if (!marked)
                    rest.push_back(nullptr);
                queue.q.swap(rest);
                ++lagDrops_;
                if (!haveKey) { // ключевого кадра нет — ждём следующий
                    dropUntilKey = true;
                    queue.cv.notify_one();
                    return;
                }
            }
            ++queue.video;
            queue.arrivals.push_back(av_gettime_relative());
        }
        AVPacket *p = av_packet_alloc();
        av_packet_ref(p, src);
        queue.bytes += p->size;
        queue.q.push_back(p);
        queue.cv.notify_one();
    };

    // ---- Звук декодируется сразу в потоке приёма, а не в очереди видео: пока декодер занят тяжёлым кадром,
    // звук не должен копиться и приходить пачками (с регистраторов, например Uniarch, это давало треск) ----
    AVFrame *raf = av_frame_alloc();
    Resampler toSpeaker{2, AudioOutput::kRate}, toWeb{1, kPcmRate};
    auto decodeAudio = [&](const AVPacket *ap) {
        if (avcodec_send_packet(adec, ap) < 0)
            return;
        while (avcodec_receive_frame(adec, raf) >= 0) {
            deliverAudio(raf, toSpeaker, toWeb);
            av_frame_unref(raf);
        }
    };

    // ================= Приём =================
    int64_t bytesInWindow = 0;
    int64_t windowStart = av_gettime_relative();
    bool wasViewing = false;
    bool dropUntilKey = false;
    int64_t firstPtsUs = AV_NOPTS_VALUE; // архив: темп и позиция
    int64_t wallStartUs = 0;
    int64_t synthFrames = 0; // архив без меток времени: счёт кадров

    bool viewedSince = false; // сторож считает время только пока поток смотрят
    const int64_t sessionStartUs = av_gettime_relative();
    int64_t videoPackets = 0;
    while (!stop_ && !decodeFailed) {
        deadline_ = av_gettime_relative() + kIoTimeoutUs;
        // Сторож: соединение живо, пакеты идут, а кадров нет 10 с (регистратор/камера перестали отдавать картинку,
        // ключевые кадры редкие) — переподключаемся: при новом подключении устройство сразу шлёт ключевой кадр
        if (viewers_.load() > 0 && !opt_.playback) {
            if (!viewedSince) {
                viewedSince = true;
                lastFrameUs_ = av_gettime_relative();
            }
            watch_ = gotFrames.load();
            // Видео приходит, а ни одного кадра так и не получено (не декодируется: H.265 на видеокарте, испорченный поток)
            if (!gotFrames.load() && videoPackets > 0 && av_gettime_relative() - sessionStartUs > 20000000) {
                setStatus(QObject::tr("Видео приходит (%1), но кадр не получен — переподключение%2")
                              .arg(codecInfo(), hwName.isEmpty() ? QString() : QObject::tr(" без аппаратного декодирования")));
                if (!hwName.isEmpty())
                    forceSoftware_ = true;
                ++stalls_;
                break;
            }
            if (watch_ && av_gettime_relative() - lastFrameUs_.load() > kNoFramesUs) {
                setStatus(QObject::tr("Нет новых кадров — переподключение"));
                ++stalls_;
                break;
            }
        } else {
            viewedSince = false;
            watch_ = false;
        }
        ret = av_read_frame(fmt, pkt);
        if (ret < 0 && watch_ && av_gettime_relative() - lastFrameUs_.load() > kNoFramesUs && !stop_) {
            setStatus(QObject::tr("Нет новых кадров — переподключение"));
            ++stalls_;
            break;
        }
        if (ret == AVERROR(EAGAIN))
            continue;
        if (ret < 0) {
            setStatus(stop_ ? QString() : QObject::tr("Обрыв потока: %1").arg(avErr(ret)));
            break;
        }

        // Повреждённые UDP-пакеты не передаём в запись и браузер, как и при discardcorrupt.
        if (live && !opt_.tcp && (pkt->flags & AV_PKT_FLAG_CORRUPT)) {
            if (pkt->stream_index == vidx && viewers_.load() > 0)
                push(pkt, true, dropUntilKey);
            av_packet_unref(pkt);
            continue;
        }

        // Запись — до декодирования, пакет как есть
        if (recWanted_ || recCtx_)
            recordPacket(fmt, pkt, vidx, aidx);
        if (sideAudio.t.joinable())
            recordSideAudio();
        if (hasSinks_.load(std::memory_order_relaxed) && (pkt->stream_index == vidx || pkt->stream_index == aidx)) {
            std::lock_guard<std::mutex> lk(sinkM_);
            const int sess = session_.load();
            for (auto &s : sinks_)
                s.second(fmt, pkt, vidx, aidx, sess);
        }

        if (pkt->stream_index == aidx) {
            if (adec && (audioOn_ || hasPcm_))
                decodeAudio(pkt);
            av_packet_unref(pkt);
            continue;
        }
        if (pkt->stream_index != vidx) {
            av_packet_unref(pkt);
            continue;
        }
        bytesInWindow += pkt->size;
        ++videoPackets;

        // Архив: позиция в секундах записи, ожидание с учётом скорости просмотра
        if (opt_.playback) {
            const int64_t ts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
            // Поток без меток времени (архив XMeye — «голый» H.264): время по счёту кадров и их частоте
            int64_t synthUs = AV_NOPTS_VALUE;
            if (ts == AV_NOPTS_VALUE) {
                AVRational fr = fmt->streams[vidx]->avg_frame_rate;
                if (fr.num <= 0 || fr.den <= 0)
                    fr = fmt->streams[vidx]->r_frame_rate;
                const double fps = fr.num > 0 && fr.den > 0 ? std::clamp(av_q2d(fr), 1.0, 120.0) : 25.0;
                synthUs = int64_t(synthFrames++ * 1e6 / fps);
            }
            if (ts != AV_NOPTS_VALUE || synthUs != AV_NOPTS_VALUE) {
                const int64_t us = ts != AV_NOPTS_VALUE ? av_rescale_q(ts, fmt->streams[vidx]->time_base, AV_TIME_BASE_Q) : synthUs;
                const int64_t now = av_gettime_relative();
                if (firstPtsUs == AV_NOPTS_VALUE) {
                    firstPtsUs = us;
                    wallStartUs = now;
                }
                const int64_t rel = us - firstPtsUs;
                const int64_t due = rel / opt_.playbackSpeed;
                int64_t ahead = due - (now - wallStartUs);
                if (ahead > 3000000 || ahead < -3000000) { // скачок времени (пропуск в архиве) — подстраиваемся
                    wallStartUs = now - due;
                    ahead = 0;
                }
                while (ahead > 15000 && !stop_) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(std::min<int64_t>(ahead / 1000, 20)));
                    ahead = due - (av_gettime_relative() - wallStartUs);
                }
                pos_ = rel / 1e6;
                deadline_ = av_gettime_relative() + kIoTimeoutUs;
            }
        }

        const bool viewing = viewers_.load() > 0;
        if (viewing && !wasViewing) {
            // Смотреть начали только что — декодер начнёт с ключевого кадра
            std::lock_guard<std::mutex> lk(queue.m);
            queue.q.push_back(nullptr);
            queue.cv.notify_one();
        }
        wasViewing = viewing;
        if (viewing) {
            push(pkt, true, dropUntilKey);
        } else if (!gotFrames.exchange(true)) {
            // Поток нужен только для записи/звука — видео не декодируем
            state_ = int(State::Playing);
        }
        av_packet_unref(pkt);

        const int64_t now = av_gettime_relative();
        if (now - windowStart >= 2000000) {
            const double secs = double(now - windowStart) / 1e6;
            fps_ = framesDecoded.exchange(0) / secs;
            kbps_ = int(bytesInWindow * 8 / 1000 / secs);
            bytesInWindow = 0;
            windowStart = now;
        }
    }

    {
        std::lock_guard<std::mutex> lk(queue.m);
        queue.closed = true;
        for (auto *p : queue.q)
            av_packet_free(&p);
        queue.q.clear();
        queue.cv.notify_all();
    }
    decoder.join();
    av_frame_free(&raf);
    watch_ = false;
    StreamLog::write(QString("%1: сессия завершена — %2; кадров: %3; выбросов при отставании: %4")
                         .arg(maskedUrl(opt_.url), stop_ ? QString("остановлено программой") : statusText())
                         .arg(seq_.load())
                         .arg(lagDrops_.load()));
    cleanup();
    return gotFrames.load();
}

// ---------------- Звук: колонки, веб-интерфейс, MJPEG-камеры по HTTP ----------------

void StreamDecoder::deliverAudio(const AVFrame *f, Resampler &speaker, Resampler &web)
{
    if (audioOn_) {
        const int n = speaker.convert(f);
        if (n > 0)
            AudioOutput::instance().push(this, speaker.buf.constData(), n * 4);
    }
    if (hasPcm_) {
        const int n = web.convert(f);
        if (n > 0) {
            std::lock_guard<std::mutex> lk(pcmM_);
            for (auto &s : pcm_)
                s.second(reinterpret_cast<const int16_t *>(web.buf.constData()), n);
        }
    }
}

int StreamDecoder::addPcmSink(PcmSink sink)
{
    std::lock_guard<std::mutex> lk(pcmM_);
    const int id = nextPcm_++;
    pcm_[id] = std::move(sink);
    hasPcm_ = true;
    return id;
}

void StreamDecoder::removePcmSink(int id)
{
    std::lock_guard<std::mutex> lk(pcmM_);
    pcm_.erase(id);
    hasPcm_ = !pcm_.empty();
}

void StreamDecoder::recordSideAudio()
{
    std::deque<AVPacket *> q;
    {
        std::lock_guard<std::mutex> lk(sideM_);
        q.swap(sideQ_);
    }
    for (AVPacket *p : q) {
        if (recCtx_ && recSideA_ && recA_ >= 0 && recStartUs_ != INT64_MIN && p->pts - recStartUs_ >= 0) {
            const AVRational tb = recCtx_->streams[recA_]->time_base;
            AVPacket *out = av_packet_clone(p);
            out->stream_index = recA_;
            out->pts = out->dts = av_rescale_q(p->pts - recStartUs_, AV_TIME_BASE_Q, tb);
            if (recLastDts_[recA_] != INT64_MIN && out->dts <= recLastDts_[recA_])
                out->pts = out->dts = recLastDts_[recA_] + 1;
            recLastDts_[recA_] = out->dts;
            out->duration = av_rescale_q(p->duration, AV_TIME_BASE_Q, tb);
            out->pos = -1;
            if (av_interleaved_write_frame(recCtx_, out) < 0)
                recWanted_ = false;
            av_packet_free(&out);
        }
        av_packet_free(&p);
    }
}

// Отдельное подключение к звуку держится, пока он нужен: включён на плитке, идёт запись или слушает веб-интерфейс
void StreamDecoder::httpAudio(const QString &videoUrl, const std::atomic<bool> &quit)
{
    bool fresh = false;
    QString report;
    const QString path = HttpAudio::find(videoUrl, quit, &fresh, &report);
    if (fresh)
        StreamLog::write(QString("%1: звук по HTTP — %2")
                             .arg(maskedUrl(videoUrl), path.isEmpty() ? "не найден (" + report + ")" : path));
    if (path.isEmpty() || quit || stop_) {
        sideState_ = 0;
        return;
    }
    hasAudio_ = true;
    const std::function<bool()> wanted = [this] { return !stop_ && (audioOn_ || recWanted_ || hasPcm_); };
    AVCodecContext *dec = nullptr;
    AVFrame *frm = av_frame_alloc();
    Resampler toSpeaker{2, AudioOutput::kRate}, toWeb{1, kPcmRate};
    while (!quit && !stop_) {
        if (!wanted()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            continue;
        }
        int64_t samples = 0;
        const int64_t t0 = av_gettime_relative();
        QString codec;
        const bool ok = HttpAudio::play(
            videoUrl, path, quit, wanted,
            [&](const AVCodecParameters *par) {
                avcodec_free_context(&dec);
                codec = QString("%1 %2 Гц").arg(avcodec_get_name(par->codec_id)).arg(par->sample_rate);
                dec = ff::openPreviewDecoder(par, AVRational{1, par->sample_rate>0?par->sample_rate:48000});
                std::lock_guard<std::mutex> lk(sideM_);
                avcodec_parameters_free(&sidePar_);
                sidePar_ = avcodec_parameters_alloc();
                avcodec_parameters_copy(sidePar_, par);
                sideState_ = 2;
            },
            [&](AVPacket *p) {
                if (recWanted_) {
                    std::lock_guard<std::mutex> lk(sideM_);
                    if (sideQ_.size() < 1000)
                        sideQ_.push_back(av_packet_clone(p));
                }
                if (dec && (audioOn_ || hasPcm_) && avcodec_send_packet(dec, p) >= 0)
                    while (avcodec_receive_frame(dec, frm) >= 0) {
                        samples += frm->nb_samples;
                        deliverAudio(frm, toSpeaker, toWeb);
                        av_frame_unref(frm);
                    }
            });
        if (ok && dec)
            // Звука принято заметно больше или меньше, чем прошло времени, — неверно угадана частота
            StreamLog::write(QString("%1: звук по HTTP (%2) — принято %3 с звука за %4 с")
                                 .arg(maskedUrl(videoUrl), codec)
                                 .arg(double(samples) / std::max(1, dec->sample_rate), 0, 'f', 1)
                                 .arg(double(av_gettime_relative() - t0) / 1e6, 0, 'f', 1));
        avcodec_free_context(&dec);
        // Обрыв, а звук ещё нужен — пауза перед повтором
        for (int i = 0; i < 20 && !quit && wanted(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    av_frame_free(&frm);
    sideState_ = 0;
}

// ---------------- Проверка подключения ----------------
namespace {
struct ProbeCtx {
    int64_t deadline;
};
int probeInterrupt(void *p) { return av_gettime_relative() > static_cast<ProbeCtx *>(p)->deadline; }
} // namespace

QString StreamDecoder::probe(const QString &url, bool tcp, int timeoutMs)
{
    if (FrameSource::isLive(url)) { // EverFocus: кодек и размер — из заголовков пакетов
        std::unique_ptr<FrameSource> src = FrameSource::create(url);
        QString err;
        if (!src->start(url, nullptr, &err) || !src->waitHeader(timeoutMs, nullptr))
            return QObject::tr("Ошибка: %1").arg(err.isEmpty() ? src->lastError() : err);
        const QSize s = src->frameSize();
        return QObject::tr("OK: %1 %2x%3, без звука").arg(src->codec() == "hevc" ? "H.265" : "H.264").arg(s.width()).arg(s.height());
    }
    QString realUrl = url;
    Trassir::Resolved trassir;
    if (Trassir::isPseudo(url)) {
        trassir = Trassir::resolve(url);
        if (trassir.rtsp.isEmpty())
            return QObject::tr("Ошибка: %1").arg(trassir.error);
        realUrl = trassir.rtsp;
    }
    ProbeCtx ctx{av_gettime_relative() + int64_t(timeoutMs) * 1000};
    AVFormatContext *fmt = avformat_alloc_context();
    fmt->interrupt_callback.callback = probeInterrupt;
    fmt->interrupt_callback.opaque = &ctx;
    AVDictionary *opts = rtspOptions(tcp);
    const QByteArray u = realUrl.toUtf8();
    int ret = avformat_open_input(&fmt, u.constData(), nullptr, &opts);
    av_dict_free(&opts);
    if (ret >= 0)
        Trassir::afterOpen(trassir);
    if (ret < 0)
        return QObject::tr("Ошибка: %1").arg(avErr(ret));
    QString result;
    if ((ret = avformat_find_stream_info(fmt, nullptr)) < 0) {
        result = QObject::tr("Ошибка анализа: %1").arg(avErr(ret));
    } else {
        const int v = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        const int a = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
        if (v < 0) {
            result = QObject::tr("Видео не найдено");
        } else {
            const AVCodecParameters *p = fmt->streams[v]->codecpar;
            const AVRational fr = fmt->streams[v]->avg_frame_rate;
            result = QObject::tr("OK: %1 %2x%3%4%5")
                         .arg(prettyCodec(p->codec_id))
                         .arg(p->width)
                         .arg(p->height)
                         .arg(fr.den ? QString(", %1 к/с").arg(av_q2d(fr), 0, 'f', 0) : QString())
                         .arg(a >= 0 ? QObject::tr(", звук %1").arg(avcodec_get_name(fmt->streams[a]->codecpar->codec_id))
                                     : QObject::tr(", без звука"));
        }
    }
    avformat_close_input(&fmt);
    return result;
}

StreamDecoder::Measure StreamDecoder::measure(const QString &url, bool tcp, int readMs, int timeoutMs)
{
    Measure m;
    if (FrameSource::isPseudo(url)) { // свой протокол (TCP), выбирать транспорт не из чего
        m.error = QObject::tr("не RTSP");
        return m;
    }
    QString realUrl = url;
    Trassir::Resolved trassir;
    if (Trassir::isPseudo(url)) {
        trassir = Trassir::resolve(url);
        if (trassir.rtsp.isEmpty()) {
            m.error = trassir.error;
            return m;
        }
        realUrl = trassir.rtsp;
    }
    ProbeCtx ctx{av_gettime_relative() + int64_t(timeoutMs) * 1000};
    AVFormatContext *fmt = avformat_alloc_context();
    fmt->interrupt_callback.callback = probeInterrupt;
    fmt->interrupt_callback.opaque = &ctx;
    AVDictionary *opts = rtspOptions(tcp);
    const QByteArray u = realUrl.toUtf8();
    int ret = avformat_open_input(&fmt, u.constData(), nullptr, &opts);
    av_dict_free(&opts);
    if (ret < 0) {
        m.error = avErr(ret);
        return m;
    }
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        m.error = QObject::tr("ошибка анализа потока");
        avformat_close_input(&fmt);
        return m;
    }
    const int v = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (v < 0) {
        m.error = QObject::tr("нет видео");
        avformat_close_input(&fmt);
        return m;
    }
    AVPacket *pkt = av_packet_alloc();
    const int64_t start = av_gettime_relative();
    ctx.deadline = start + int64_t(readMs) * 1000 + 3000000;
    int frames = 0;
    int64_t bytes = 0;
    while (av_gettime_relative() - start < int64_t(readMs) * 1000) {
        if (av_read_frame(fmt, pkt) < 0)
            break;
        if (pkt->stream_index == v) {
            ++frames;
            bytes += pkt->size;
            if (pkt->flags & AV_PKT_FLAG_CORRUPT)
                ++m.corrupt;
        }
        av_packet_unref(pkt);
    }
    const double secs = std::max(0.001, (av_gettime_relative() - start) / 1e6);
    av_packet_free(&pkt);
    avformat_close_input(&fmt);
    m.fps = frames / secs;
    m.kbps = int(bytes * 8 / 1000 / secs);
    m.ok = frames > 0;
    if (!m.ok)
        m.error = QObject::tr("нет кадров");
    return m;
}

QString StreamDecoder::hwSummary()
{
    for (AVHWDeviceType t : hwPreference()) {
        AVBufferRef *d = hwDevices().get(t);
        if (d) {
            av_buffer_unref(&d);
            return QString::fromLatin1(av_hwdevice_get_type_name(t)).toUpper();
        }
    }
#ifdef __linux__
    if(!ff::nativePreviewDecoder(AV_CODEC_ID_H264)||!ff::nativePreviewDecoder(AV_CODEC_ID_HEVC))
        return QObject::tr("нет обнаруженного GPU; H.264/H.265 CPU требуют внешнего FFmpeg");
#endif
    return QObject::tr("нет (только CPU)");
}

int StreamDecoder::addSink(PacketSink sink)
{
    std::lock_guard<std::mutex> lk(sinkM_);
    const int id = nextSink_++;
    sinks_[id] = std::move(sink);
    hasSinks_ = true;
    return id;
}

void StreamDecoder::removeSink(int id)
{
    std::lock_guard<std::mutex> lk(sinkM_);
    sinks_.erase(id);
    hasSinks_ = !sinks_.empty();
}
