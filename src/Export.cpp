#include "Export.h"
#include "HikSdk.h"
#include <QTemporaryDir>
#include <QUrlQuery>
#include "RtspSeek.h"
#include "FFCompat.h"
#include "FrameSource.h"
#include "Trassir.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/opt.h>
#include <libavutil/time.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>
#include <QRandomGenerator>

#include <algorithm>
#include <memory>
#include <cmath>
#include <cstring>
#include <future>
#include <vector>

int exportInterruptCb(void *o)
{
    auto *j = static_cast<ExportJob *>(o);
    return j->cancel_.load() || j->finish_.load() ? 1 : 0;
}

namespace {

class DahuaPrefetch {
public:
    explicit DahuaPrefetch(const std::atomic<bool> &cancel) : cancel_(cancel) {}
    ~DahuaPrefetch() { discard(); }

    void start(qint64 second, const QByteArray &url, const QByteArray &alternate, const QString &path)
    {
        discard();
        second_ = second;
        file_ = path;
        stopped_ = false;
        transfer_ = std::async(std::launch::async, [this, url, alternate, path] {
            const int result = fetch(url, path);
            if (result != AVERROR_EOF || alternate.isEmpty() || cancel_ || stopped_)
                return result;
            return fetch(alternate, path);
        });
    }

    qint64 second() const { return second_; }
    int take()
    {
        if (!transfer_.valid())
            return AVERROR_EOF;
        const int result = transfer_.get();
        if (result == 0)
            file_.clear(); // открытый файл удалит владелец временной папки
        return result;
    }

private:
    int fetch(const QByteArray &url, const QString &path)
    {
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly))
            return AVERROR(EIO);
        AVIOContext *io = nullptr;
        AVDictionary *opts = nullptr;
        av_dict_set(&opts, "rw_timeout", "12000000", 0);
        av_dict_set(&opts, "seekable", "0", 0);
        const AVIOInterruptCB cb{[](void *arg) -> int {
            const auto *self = static_cast<const DahuaPrefetch *>(arg);
            return self->cancel_ || self->stopped_;
        }, this};
        const int opened = avio_open2(&io, url.constData(), AVIO_FLAG_READ, &cb, &opts);
        av_dict_free(&opts);
        if (opened < 0)
            return opened;
        QByteArray buf(65536, 0);
        int ret = 0;
        while (!cancel_ && !stopped_ && file.size() < 2LL * 1024 * 1024 * 1024) {
            ret = avio_read(io, reinterpret_cast<unsigned char *>(buf.data()), buf.size());
            if (ret <= 0)
                break;
            if (file.write(buf.constData(), ret) != ret) {
                ret = 0;
                break;
            }
        }
        avio_closep(&io);
        if (cancel_ || stopped_)
            return AVERROR_EXIT;
        if (file.size() == 0)
            return AVERROR_EOF;
        // На XVR длина HTTP может отличаться от фактической. Метки проверяет демультиплексор.
        return ret < 0 && file.flush() ? 0 : AVERROR(EIO);
    }

    void discard()
    {
        stopped_ = true;
        if (transfer_.valid())
            transfer_.wait();
        if (!file_.isEmpty())
            QFile::remove(file_);
        file_.clear();
    }

    const std::atomic<bool> &cancel_;
    std::atomic<bool> stopped_{false};
    std::future<int> transfer_;
    QString file_;
    qint64 second_ = -1;
};

QString avErrStr(int e)
{
    char buf[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(e, buf, sizeof buf);
    return QString::fromLocal8Bit(buf);
}

// Порядок выбора кодера H.264: видеокарты, затем программный OpenH264, затем Media Foundation
const char *const kH264Encoders[] = {"h264_nvenc", "h264_qsv", "h264_amf", "libx264", "libopenh264", "h264_mf", "h264_vaapi"};

AVPixelFormat pickPixFmt(const AVCodec *c)
{
    const void *cfg = nullptr;
    int n = 0;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
    if (avcodec_get_supported_config(nullptr, c, AV_CODEC_CONFIG_PIX_FORMAT, 0, &cfg, &n) < 0 || !cfg || n <= 0)
        return AV_PIX_FMT_YUV420P;
#else
    // FFmpeg 5.1–7.0 (дистрибутивы Linux): список форматов — в самом кодеке
    cfg = c->pix_fmts;
    if (!cfg)
        return AV_PIX_FMT_YUV420P;
    while (c->pix_fmts[n] != AV_PIX_FMT_NONE)
        ++n;
    if (n == 0)
        return AV_PIX_FMT_YUV420P;
#endif
    const auto *fmts = static_cast<const AVPixelFormat *>(cfg);
    for (int i = 0; i < n; ++i)
        if (fmts[i] == AV_PIX_FMT_YUV420P)
            return AV_PIX_FMT_YUV420P;
    for (int i = 0; i < n; ++i)
        if (fmts[i] == AV_PIX_FMT_NV12)
            return AV_PIX_FMT_NV12;
    return fmts[0];
}

struct Target {
    int height;
    int64_t bitrate;
};

Target targetFor(ExportQuality q, int srcH)
{
    switch (q) {
    case ExportQuality::Good:
        return {srcH, srcH >= 1500 ? 6000000 : srcH >= 1000 ? 3000000 : srcH >= 700 ? 1500000 : 800000};
    case ExportQuality::Strong:
        return {std::min(srcH, 720), srcH >= 700 ? 800000 : 600000};
    case ExportQuality::Max:
        return {std::min(srcH, 480), 350000};
    default:
        return {srcH, 0};
    }
}

} // namespace

ExportJob::ExportJob(const ExportRequest &req, QObject *parent) : QObject(parent), req_(req) {}

ExportJob::~ExportJob()
{
    if (!finish_)
        cancel_ = true;
    if (thread_.joinable())
        thread_.join();
}

void ExportJob::start()
{
    if (running_)
        return;
    running_ = true;
    cancel_ = false;
    thread_ = std::thread([this] {
        // Запись службы остаётся доступной во время записи. Архив публикуем только целиком.
        QTemporaryFile temp(req_.outFile + ".XXXXXX." + QFileInfo(req_.outFile).suffix());
        QString err;
        if (req_.live) {
            err = run(req_.outFile);
        } else if (!temp.open()) {
            err = temp.errorString();
        } else {
            temp.close();
            bool useNetwork = true;
            const auto trySdk = [&] {
                lastReportMs_ = 0;
                QTemporaryDir dir(QDir::tempPath() + "/dnocam-hik-XXXXXX");
                const qint64 start = QDateTime::currentMSecsSinceEpoch();
                const bool dahuaSdk = req_.hikDevice.scheme() == "dahua";
                const QString method = dahuaSdk ? QObject::tr("Dahua NetSDK · порт %1").arg(req_.hikDevice.port(37777))
                                                : QObject::tr("Hikvision SDK · порт %1").arg(req_.hikDevice.port(8000));
                report(0, method);
                const auto result = HikSdk::download(req_.hikDevice, req_.hikChannel, req_.hikFrom, req_.hikTo,
                    dir.path(), cancel_, [&](int percent, qint64 bytes) {
                        const double sec = std::max(0.001, (QDateTime::currentMSecsSinceEpoch() - start) / 1000.0);
                        rate_ = bytes / sec / 1e6;
                        report(0.9 * percent / 100, method + QObject::tr(" · %1% · %2 МБ/с")
                            .arg(percent).arg(bytes / sec / 1e6, 0, 'f', 2));
                    });
                rate_ = 0;
                if (result == HikSdk::Result::Denied) {
                    err = QObject::tr("%1 · вход или доступ к архиву отклонён").arg(method);
                    useNetwork = false;
                } else if (result == HikSdk::Result::Success) {
                    retrySource_ = false;
                    err = run(temp.fileName(), false, dir.filePath(dahuaSdk ? "source.dav" : "source.mp4"), start);
                    useNetwork = !err.isEmpty() && retrySource_;
                }
                if (useNetwork && req_.url.isEmpty()) {
                    err = QObject::tr("%1 · не удалось получить выбранную запись").arg(method);
                    useNetwork = false;
                }
            };
            const bool canUseSdk = req_.accelerate && req_.hikChannel > 0;
            bool sdkPending = canUseSdk && req_.sdkAfterDirect;
            if (canUseSdk && !sdkPending)
                trySdk();
            if (useNetwork && !cancel_ && req_.nativeDownload.valid()) {
                const auto &request = req_.nativeDownload;
                const auto method = request.xml.isEmpty() ? tr("DNO.CAM SDK · Dahua") : tr("DNO.CAM SDK · ISAPI");
                QTemporaryDir dir(QDir::tempPath() + "/dnocam-archive-XXXXXX");
                const auto start = QDateTime::currentMSecsSinceEpoch();
                report(0, method);
                const auto file = dir.filePath(request.xml.isEmpty() ? "source.dav" : "source.mp4");
                auto result = DnoArchiveSdk::Result::WriteError;
                for (int attempt = 0; dir.isValid() && attempt < 2 && !cancel_; ++attempt) {
                    const auto began = QDateTime::currentMSecsSinceEpoch();
                    qint64 received = 0;
                    result = DnoArchiveSdk::download(request, file, cancel_, [&](qint64 bytes, qint64 total) {
                        received = bytes;
                        const auto ms = QDateTime::currentMSecsSinceEpoch() - began;
                        if (ms < 250 || began + ms - lastReportMs_ < 250) return;
                        const double fraction = total > 0 ? std::min(1.0, double(bytes) / total) : 0;
                        const double rate = bytes / (ms * 1000.0);
                        rate_ = rate;
                        QString text = method + tr(" · %1 МБ").arg(bytes / 1e6, 0, 'f', 1);
                        if (total > 0) text += tr(" из %1").arg(total / 1e6, 0, 'f', 1);
                        text += tr(" · %1 МБ/с").arg(rate, 0, 'f', 2);
                        if (fraction > 0) {
                            const auto left = qint64(ms * (1.0 / fraction - 1) / 1000);
                            text += tr(" · ~×%1 · осталось ~%2:%3:%4")
                                .arg(req_.durationSec * fraction * 1000 / ms, 0, 'f', 1)
                                .arg(left / 3600, 2, 10, QChar('0')).arg(left / 60 % 60, 2, 10, QChar('0'))
                                .arg(left % 60, 2, 10, QChar('0'));
                        }
                        report(0.9 * fraction, text);
                    });
                    rate_ = 0;
                    if (result != DnoArchiveSdk::Result::Unavailable || !received || attempt) break;
                    lastReportMs_ = 0;
                    report(0, method + tr(" · неполная передача, повтор"));
                    for (int i = 0; i < 10 && !cancel_; ++i)
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
                if (result == DnoArchiveSdk::Result::Success) {
                    nativeInput_ = true;
                    retrySource_ = false;
                    err = run(temp.fileName(), false, file, start);
                    nativeInput_ = false;
                    useNetwork = !err.isEmpty() && retrySource_;
                } else if (result == DnoArchiveSdk::Result::Denied) {
                    err = method + tr(" · вход или доступ к архиву отклонён");
                    useNetwork = false;
                } else {
                    err = method + (result == DnoArchiveSdk::Result::WriteError
                        ? tr(" · ошибка записи временного файла") : tr(" · файл не получен полностью"));
                }
                if (req_.nativeOnly)
                    useNetwork = false;
                if (useNetwork && sdkPending && !cancel_ && (req_.url.isEmpty() || req_.url.startsWith("rtsp://"))) {
                    sdkPending = false;
                    trySdk();
                }
            }
            // Прямая выгрузка, резервный SDK (если задан), затем воспроизведение.
            bool fastRtsp = req_.accelerate;
            // Запрос DNO.CAM по имени уже был первой попыткой.
            bool retriedIsapi = req_.nativeDownload.valid() && req_.namedIsapiFile;
            while (useNetwork && !cancel_) {
                retrySource_ = false;
                lastReportMs_ = 0;
                rate_ = 0;
                err = run(temp.fileName(), fastRtsp);
                if (err.isEmpty() || cancel_ || !retrySource_)
                    break;
                if (req_.namedIsapiFile && !retriedIsapi) {
                    retriedIsapi = true;
                    lastReportMs_ = 0;
                    report(0, QObject::tr("ISAPI · %1 · повтор запроса").arg(err));
                    const int delay = QRandomGenerator::global()->bounded(300, 1000);
                    for (int ms = 0; ms < delay && !cancel_; ms += 50)
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    continue;
                }
                if (sdkPending) {
                    sdkPending = false;
                    const QString directError = err;
                    trySdk();
                    if (!useNetwork || err.isEmpty() || cancel_)
                        break;
                    err = directError;
                }
                if (!req_.fallbackUrl.isEmpty()) {
                    if (req_.namedIsapiFile)
                        fallbackNote_ = QObject::tr("После ISAPI (%1)").arg(err);
                    req_.namedIsapiFile = false;
                    req_.url = req_.fallbackUrl;
                    req_.fallbackUrl.clear();
                    req_.format.clear();
                    req_.downloads.clear();
                } else if (fastRtsp && req_.url.startsWith("rtsp://")) {
                    fastRtsp = false;
                } else {
                    break;
                }
            }
            if (cancel_)
                err = QObject::tr("Отменено");
            if (req_.analyze) {
                if (err.isEmpty()) err = req_.analyze(temp.fileName(), cancel_);
                if (cancel_) err = tr("Отменено");
            } else if (keepPartial_ && !cancel_) {
                const QFileInfo target(req_.outFile);
                const auto partial = target.absolutePath() + "/" + target.completeBaseName()
                                     + QObject::tr("_часть_") + QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss_zzz")
                                     + "." + target.suffix();
                if (temp.rename(partial)) {
                    temp.setAutoRemove(false);
                    err += QObject::tr(". Сохранена часть: %1").arg(QDir::toNativeSeparators(partial));
                } else {
                    temp.setAutoRemove(false);
                    err += QObject::tr(". Часть осталась в %1").arg(temp.fileName());
                }
            } else if (err.isEmpty()) {
                if (temp.rename(req_.outFile))
                    temp.setAutoRemove(false);
                else
                    err = temp.errorString();
            }
        }
        const bool ok = err.isEmpty();
        if (!ok && req_.live)
            QFile::remove(req_.outFile); // недоделанный файл не оставляем
        running_ = false;
        const QString msg = ok ? req_.outFile : err;
        QMetaObject::invokeMethod(this, [this, ok, msg] { emit finished(ok, msg); }, Qt::QueuedConnection);
    });
}

void ExportJob::report(double fraction, const QString &info)
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (now - lastReportMs_ < 250 && fraction < 1.0)
        return;
    lastReportMs_ = now;
    const QString text = fallbackNote_.isEmpty() ? info : fallbackNote_ + " · " + info;
    QMetaObject::invokeMethod(this, [this, fraction, text] { emit progress(fraction, text); }, Qt::QueuedConnection);
}

QString ExportJob::encoderSummary()
{
    QStringList names;
    for (const char *n : kH264Encoders)
        if (avcodec_find_encoder_by_name(n))
            names << n;
    return names.join(", ");
}

QString ExportJob::run(const QString &path, bool fastRtsp, const QString &sdkFile, qint64 sdkStart)
{
    const bool sdk = !sdkFile.isEmpty();
    const QString &input = sdk ? sdkFile : req_.url;
    const QVector<QPair<int, QByteArray>> empty;
    const auto &parts = sdk ? empty : req_.downloads;
    const bool wholeIsapi = nativeInput_ ? req_.nativeDownload.wholeRecording
                                         : !sdk && req_.namedIsapiFile && parts.size() == 1;
    AVFormatContext *in = avformat_alloc_context();
    in->interrupt_callback.callback = exportInterruptCb;
    in->interrupt_callback.opaque = this;
    AVFormatContext *out = nullptr;
    AVCodecContext *vdec = nullptr, *venc = nullptr, *adec = nullptr, *aenc = nullptr;
    SwsContext *sws = nullptr;
    SwrContext *swr = nullptr;
    AVAudioFifo *fifo = nullptr;
    AVPacket *pkt = av_packet_alloc();
    AVPacket *opkt = av_packet_alloc();
    AVFrame *frm = av_frame_alloc();
    AVFrame *sfrm = av_frame_alloc(); // после масштабирования
    AVFrame *afrm = av_frame_alloc();
    QString err;
    bool headerWritten = false;
    std::unique_ptr<FrameSource> xm; // архив XMeye (DVRIP) / CamHi (файлы карты по HTTP) вместо RTSP
    AVIOContext *xmIo = nullptr;

    auto cleanup = [&] {
        sws_freeContext(sws);
        swr_free(&swr);
        if (fifo)
            av_audio_fifo_free(fifo);
        av_frame_free(&frm);
        av_frame_free(&sfrm);
        av_frame_free(&afrm);
        av_packet_free(&pkt);
        av_packet_free(&opkt);
        avcodec_free_context(&vdec);
        avcodec_free_context(&venc);
        avcodec_free_context(&adec);
        avcodec_free_context(&aenc);
        if (in)
            avformat_close_input(&in);
        if (out) {
            if (!(out->oformat->flags & AVFMT_NOFILE) && out->pb)
                avio_closep(&out->pb);
            avformat_free_context(out);
        }
        if (xmIo) { // свой AVIOContext FFmpeg не освобождает
            av_freep(&xmIo->buffer);
            avio_context_free(&xmIo);
        }
        xm.reset();
    };

    // ---- Источник ----
    const bool rawXm = input.startsWith("xmeye://");
    const bool directXm = rawXm && input.endsWith("&download=1");
    const bool rtsp = input.startsWith("rtsp://");
    const bool unpaced = rtsp && fastRtsp && !req_.live && req_.tcp;
    const QString method = nativeInput_ ? QStringLiteral("DNO.CAM SDK")
                         : sdk ? (req_.hikDevice.scheme() == "dahua" ? QStringLiteral("Dahua NetSDK") : QStringLiteral("Hikvision SDK"))
                         : directXm ? QObject::tr("DVRIP · скачивание")
                         : rawXm ? QStringLiteral("DVRIP")
                         : !parts.isEmpty() ? QStringLiteral("ISAPI")
                         : req_.format == "dhav" ? QStringLiteral("Dahua HTTP")
                         : rtsp ? QStringLiteral("RTSP")
                         : FrameSource::isPseudo(input) ? FrameSource::title(input)
                         : Trassir::isPseudo(input) ? QStringLiteral("RTSP")
                         : QStringLiteral("HTTP");
    const qint64 wallStart = sdk ? sdkStart : QDateTime::currentMSecsSinceEpoch();
    report(sdk ? 0.9 : 0, sdk ? QObject::tr("%1 · сохранение файла").arg(method) : QObject::tr("Подключение · %1").arg(method));
    AVDictionary *io = nullptr;
    if (input.startsWith("rtsp", Qt::CaseInsensitive)) {
        // Без Scale: не разрешаем регистратору прореживать видео или отключать звук.
        if (unpaced)
            av_dict_set(&io, "user_agent", "DNO.CAM Viewer\r\nRate-Control: no", 0);
        av_dict_set(&io, "rtsp_transport", req_.tcp ? "tcp" : "udp", 0);
#if LIBAVFORMAT_VERSION_MAJOR < 59 // в FFmpeg 4.x таймаут сокета RTSP называется stimeout
        av_dict_set(&io, "stimeout", "20000000", 0);
#else
        av_dict_set(&io, "timeout", "20000000", 0);
#endif
    } else if (!sdk) {
        if (!parts.isEmpty()) {
            av_dict_set(&io, "post_data", parts.first().second.toHex().constData(), 0);
            av_dict_set(&io, "content_type", "application/xml", 0);
        }
        av_dict_set(&io, "rw_timeout", "30000000", 0);
        av_dict_set(&io, "seekable", "0", 0);
        if (!req_.headers.isEmpty())
            av_dict_set(&io, "headers", req_.headers.constData(), 0);
    }
    // Живой поток (служба записи со сжатием): анализ как у просмотра. С 5 МБ / 3 с поток Rubezh (ЕЦХД) разбирался ~70 с
    // и всё равно без размера кадра. Размер, если анализ его не дал, берётся из первого декодированного кадра (ниже).
    av_dict_set(&io, "probesize", req_.live ? "1000000" : "5000000", 0);
    av_dict_set(&io, "analyzeduration", req_.live ? "1500000" : "3000000", 0);
    // Тип (const или нет) зависит от версии FFmpeg — берём тот, что возвращает сама функция
    decltype(av_find_input_format("")) ifmt =
        req_.format.isEmpty() ? nullptr : av_find_input_format(req_.format.toLatin1().constData());
    QString srcUrl = input;
    Trassir::Resolved resolved; // TRASSIR Server и сервер ЕЦХД: настоящий адрес RTSP — по запросу к серверу
    if (Trassir::isPseudo(srcUrl)) {
        resolved = Trassir::resolve(srcUrl, &cancel_);
        if (resolved.rtsp.isEmpty()) {
            av_dict_free(&io);
            avformat_free_context(in);
            in = nullptr;
            cleanup();
            return cancel_ ? QObject::tr("Отменено")
                           : (resolved.error.isEmpty() ? QObject::tr("Сервер не выдал адрес записи") : resolved.error);
        }
        srcUrl = resolved.rtsp;
    }
    rtspseek::Seek seek = rtspseek::take(&srcUrl); // архив Hikvision: место внутри файла записи
    rtspseek::prepare(&io, seek);
    rtspseek::applyBasic(&io, &srcUrl, seek);
    QByteArray url = srcUrl.toUtf8();
    ExportRequest::Reader reader;
    if (req_.remote) {
        QString error;
        reader = req_.remote(cancel_, error);
        const int n = 65536;
        auto *buf = reader ? static_cast<uint8_t *>(av_malloc(n)) : nullptr;
        if (buf) xmIo = avio_alloc_context(buf,n,0,&reader,[](void *ctx,uint8_t *dst,int size) {
            int bytes = (*static_cast<ExportRequest::Reader *>(ctx))(dst,size);
            return bytes > 0 ? bytes : AVERROR_EOF;
        },nullptr,nullptr);
        if (!xmIo) {
            av_free(buf);
            av_dict_free(&io);
            avformat_free_context(in);
            in = nullptr;
            cleanup();
            return error.isEmpty() ? QObject::tr("Не удалось открыть поток сервера") : error;
        }
        in->pb = xmIo;
        in->flags |= AVFMT_FLAG_CUSTOM_IO;
        av_dict_set(&io,"format_whitelist","matroska,webm,mov,mp4,m4a,3gp,3g2,mj2",0);
        url.clear();
    } else if (FrameSource::isPseudo(input)) {
        xm = FrameSource::create(input);
        QString xerr;
        const bool started = xm->start(input, &cancel_, &xerr);
        if (!started || !xm->waitHeader(directXm ? 5000 : 15000, &cancel_)) {
            retrySource_ = started && directXm;
            av_dict_free(&io);
            avformat_free_context(in);
            in = nullptr;
            cleanup();
            return cancel_ ? QObject::tr("Отменено")
                           : (xerr.isEmpty() ? QObject::tr("%1: нет записи с этого момента").arg(FrameSource::title(input)) : xerr);
        }
        const int ioSize = 1 << 16;
        xmIo = avio_alloc_context(static_cast<unsigned char *>(av_malloc(ioSize)), ioSize, 0, xm.get(),
                                  &FrameSource::readCb, nullptr, nullptr);
        in->pb = xmIo;
        in->flags |= AVFMT_FLAG_CUSTOM_IO;
        av_dict_free(&io);
        av_dict_set(&io, "framerate", QByteArray::number(xm->fps()).constData(), 0);
        ifmt = av_find_input_format(xm->codec().toLatin1().constData());
        url.clear();
    }
    QTemporaryFile archiveFile;
    int ret = seek.file ? rtspseek::openFile(&in, url, &io, archiveFile)
                        : avformat_open_input(&in, url.constData(), ifmt, &io);
    av_dict_free(&io);
    if (ret >= 0 && seek.any() && (ret = rtspseek::start(in, seek)) < 0)
        avformat_close_input(&in);
    if (ret >= 0 && !resolved.playUrl.isEmpty())
        Trassir::afterOpen(resolved, &cancel_); // архив TRASSIR: «play» — после открытия потока
    if (ret < 0) {
        retrySource_ = ret != AVERROR_HTTP_UNAUTHORIZED && ret != AVERROR_HTTP_FORBIDDEN
                       && ret != AVERROR(EACCES) && (wholeIsapi || sdk || unpaced || !req_.fallbackUrl.isEmpty());
        if (seek.file && in)
            avformat_free_context(in);
        in = nullptr;
        cleanup();
        return cancel_ ? QObject::tr("Отменено") : QObject::tr("Не удалось получить запись: %1").arg(avErrStr(ret));
    }
    retrySource_ = wholeIsapi || sdk || unpaced || !req_.fallbackUrl.isEmpty();
    const int64_t contentLength = wholeIsapi && in->pb ? avio_size(in->pb) : -1;
    if ((ret = avformat_find_stream_info(in, nullptr)) < 0) {
        cleanup();
        return QObject::tr("Не удалось разобрать запись: %1").arg(avErrStr(ret));
    }
    const int vidx = av_find_best_stream(in, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vidx < 0) {
        cleanup();
        return QObject::tr("В записи нет видео (нет записей за этот период?)");
    }
    int aidx = req_.audio ? av_find_best_stream(in, AVMEDIA_TYPE_AUDIO, -1, vidx, nullptr, 0) : -1;
    const AVCodecParameters *vpar = in->streams[vidx]->codecpar;
    const AVRational vtb = in->streams[vidx]->time_base;

    retrySource_ = false;
    // ---- Файл ----
    const QByteArray outPath = path.toUtf8();
    if (avformat_alloc_output_context2(&out, nullptr, nullptr, outPath.constData()) < 0 || !out) {
        cleanup();
        return QObject::tr("Неподдерживаемый формат файла");
    }
    const bool mp4 = QString(out->oformat->name).contains("mp4");
    // MJPEG (старые камеры по HTTP) и прочее в MP4 формально кладётся, но плееры Windows такой файл не открывают
    // (чёрный экран) — в MP4 «Оригинал» для них сжимается в H.264 с исходным разрешением
    const bool mp4Codec = vpar->codec_id == AV_CODEC_ID_H264 || vpar->codec_id == AV_CODEC_ID_HEVC ||
                          vpar->codec_id == AV_CODEC_ID_MPEG4;
    const bool copyVideo = req_.quality == ExportQuality::Original && (!mp4 || mp4Codec);
    const ExportQuality quality =
        req_.quality == ExportQuality::Original && !copyVideo ? ExportQuality::Good : req_.quality;

    // ---- Видео ----
    AVStream *ovs = avformat_new_stream(out, nullptr);
    QString encName;
    if (copyVideo) {
        avcodec_parameters_copy(ovs->codecpar, vpar);
        ovs->codecpar->codec_tag = 0;
        if (mp4 && vpar->codec_id == AV_CODEC_ID_HEVC)
            ovs->codecpar->codec_tag = MKTAG('h', 'v', 'c', '1');
        ovs->time_base = vtb;
        encName = QObject::tr("без перекодирования");
    } else {
        vdec = ff::openPreviewDecoder(vpar,vtb,false,0);
        if(!vdec){cleanup();return QObject::tr("No compatible video decoder in Codec Preview. Use Original quality remux or install a supported runtime.");}
        int srcW = vpar->width, srcH = vpar->height;
        if (srcW <= 0 || srcH <= 0) {
            // Анализ потока не узнал размер кадра (живой Rubezh: 0×0) — декодировать до первого кадра. Эти несколько
            // пакетов в файл не попадут (для живой записи — доля секунды до первого ключевого кадра).
            report(0, QObject::tr("Определение размера кадра…"));
            const int64_t until = av_gettime_relative() + 20000000;
            while (srcW <= 0 && !cancel_ && !finish_ && av_gettime_relative() < until) {
                if ((ret = av_read_frame(in, pkt)) < 0)
                    break;
                if (pkt->stream_index == vidx && avcodec_send_packet(vdec, pkt) >= 0) {
                    while (avcodec_receive_frame(vdec, frm) >= 0) {
                        if (frm->width > 0 && frm->height > 0) {
                            srcW = frm->width;
                            srcH = frm->height;
                        }
                        av_frame_unref(frm);
                    }
                }
                av_packet_unref(pkt);
            }
            if (srcW <= 0 || srcH <= 0) {
                cleanup();
                return cancel_ ? QObject::tr("Отменено") : QObject::tr("Не удалось определить размер кадра видео");
            }
        }
        const double sar = vpar->sample_aspect_ratio.num > 0 && vpar->sample_aspect_ratio.den > 0
                               ? av_q2d(vpar->sample_aspect_ratio)
                               : 1.0;
        const Target tg = targetFor(quality, srcH);
        const int outH = (tg.height / 2) * 2;
        const int outW = int(std::lround(double(outH) * srcW * sar / srcH / 2.0)) * 2;
        AVRational fr = av_guess_frame_rate(in, in->streams[vidx], nullptr);
        if (fr.num <= 0 || fr.den <= 0 || av_q2d(fr) > 120)
            fr = AVRational{25, 1};

        // Каждый кодер — в своём варианте: h264_mf сначала программный (кодер Windows), затем аппаратный MFT видеокарты
        struct Try { const char *name; bool mfHw; };
        std::vector<Try> tries;
        for (const char *name : kH264Encoders) {
            tries.push_back({name, false});
            if (QByteArray(name) == "h264_mf")
                tries.push_back({name, true});
        }
        QStringList encErrors; // причина отказа каждого кодера — в текст ошибки (журнал службы)
        for (const Try &att : tries) {
            const char *name = att.name;
            const AVCodec *ec = avcodec_find_encoder_by_name(name);
            if (!ec)
                continue;
            AVCodecContext *c = avcodec_alloc_context3(ec);
            c->width = outW;
            c->height = outH;
            c->sample_aspect_ratio = AVRational{1, 1};
            c->time_base = AVRational{1, 1000};
            c->framerate = fr;
            c->pix_fmt = pickPixFmt(ec);
            c->bit_rate = tg.bitrate;
            c->rc_max_rate = tg.bitrate * 3 / 2;
            c->rc_buffer_size = int(tg.bitrate * 2);
            c->gop_size = std::max(10, int(av_q2d(fr) * 2));
            c->max_b_frames = 0;
            c->thread_count = 0;
            if (out->oformat->flags & AVFMT_GLOBALHEADER)
                c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
            AVDictionary *eo = nullptr;
            if (QByteArray(name) == "h264_nvenc")
                av_dict_set(&eo, "preset", "p5", 0);
            if (QByteArray(name) == "libx264")
                av_dict_set(&eo, "preset", "veryfast", 0); // Linux-сборки FFmpeg: быстро и с хорошим сжатием
            if (QByteArray(name) == "h264_mf") {
                av_dict_set(&eo, "rate_control", "cbr", 0);
                if (att.mfHw)
                    av_dict_set(&eo, "hw_encoding", "1", 0);
            }
            ret = avcodec_open2(c, ec, &eo);
            av_dict_free(&eo);
            if (ret >= 0) {
                venc = c;
                encName = att.mfHw ? QStringLiteral("h264_mf (GPU)") : QString(name);
                break;
            }
            encErrors << QString("%1%2: %3").arg(name, att.mfHw ? " (GPU)" : "", avErrStr(ret));
            avcodec_free_context(&c);
        }
        if (!venc) {
            cleanup();
            encoderMissing_ = true;
            return QObject::tr("Не найден кодер H.264 для сжатия (%1×%2 → %3×%4; %5)")
                .arg(srcW).arg(srcH).arg(outW).arg(outH)
                .arg(encErrors.isEmpty() ? QObject::tr("в сборке FFmpeg кодеров нет") : encErrors.join("; "));
        }
        avcodec_parameters_from_context(ovs->codecpar, venc);
        ovs->time_base = venc->time_base;
        sfrm->format = venc->pix_fmt;
        sfrm->width = venc->width;
        sfrm->height = venc->height;
        if (av_frame_get_buffer(sfrm, 0) < 0) {
            cleanup();
            return QObject::tr("Недостаточно памяти");
        }
    }

    // ---- Звук ----
    AVStream *oas = nullptr;
    bool copyAudio = false;
    int aRate = 0;
    if (aidx >= 0) {
        const AVCodecParameters *apar = in->streams[aidx]->codecpar;
        if (req_.quality == ExportQuality::Original && (apar->codec_id == AV_CODEC_ID_AAC || (!mp4 && avformat_query_codec(out->oformat,apar->codec_id,FF_COMPLIANCE_NORMAL)>0))) {
            oas = avformat_new_stream(out, nullptr);
            avcodec_parameters_copy(oas->codecpar, apar);
            oas->codecpar->codec_tag = 0;
            oas->time_base = in->streams[aidx]->time_base;
            copyAudio = true;
        } else {
            // G.711 и прочее — в AAC (MP4 не поддерживает G.711)
            const AVCodec *ec = avcodec_find_encoder_by_name("aac_mf");
            if(!ec)ec=avcodec_find_encoder(AV_CODEC_ID_AAC);
            adec=ff::openPreviewDecoder(apar,in->streams[aidx]->time_base);
            if(ec && adec) {
                if (adec->sample_rate > 0) {
                    static const int rates[] = {8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000};
                    aRate = 48000;
                    for (int r : rates)
                        if (r == adec->sample_rate)
                            aRate = r;
                    aenc = avcodec_alloc_context3(ec);
                    aenc->sample_rate = aRate;
                    aenc->sample_fmt = ec->sample_fmts ? ec->sample_fmts[0] : AV_SAMPLE_FMT_FLTP;
                    if (QByteArray(ec->name)=="aac_mf") aRate = adec->sample_rate==44100?44100:48000;
                    aenc->sample_rate=aRate;
                    ff::setDefaultLayout(aenc, ff::channels(adec) >= 2 ? 2 : 1);
                    aenc->bit_rate = QByteArray(ec->name)=="aac_mf"?96000:(req_.quality == ExportQuality::Max ? 32000 : 64000);
                    aenc->time_base = AVRational{1, aRate};
                    if (out->oformat->flags & AVFMT_GLOBALHEADER)
                        aenc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
                    if (avcodec_open2(aenc, ec, nullptr) >= 0 && (swr = ff::makeSwr(aenc, adec)) != nullptr) {
                        fifo = av_audio_fifo_alloc(aenc->sample_fmt, ff::channels(aenc), std::max(1024,aenc->frame_size) * 4);
                        oas = avformat_new_stream(out, nullptr);
                        avcodec_parameters_from_context(oas->codecpar, aenc);
                        oas->time_base = aenc->time_base;
                    } else {
                        avcodec_free_context(&aenc);
                        avcodec_free_context(&adec);
                        swr_free(&swr);
                    }
                } else {
                    avcodec_free_context(&adec);
                }
            }
            if (!oas){cleanup();return QObject::tr("Audio codec unavailable in Codec Preview. Choose Original + MKV to preserve original audio, or explicitly disable audio.");}
        }
    }
    for (unsigned i = 0; i < in->nb_streams; ++i)
        if (int(i) != vidx && int(i) != aidx)
            in->streams[i]->discard = AVDISCARD_ALL;

    if (!(out->oformat->flags & AVFMT_NOFILE) && (ret = avio_open(&out->pb, outPath.constData(), AVIO_FLAG_WRITE)) < 0) {
        cleanup();
        return QObject::tr("Не удалось создать файл: %1").arg(avErrStr(ret));
    }
    AVDictionary *mo = nullptr;
    // Локальному архиву не требуется перенос индекса в начало с повторной записью всего MP4.
    if (mp4 && req_.live)
        av_dict_set(&mo, "movflags", "+frag_keyframe+empty_moov+default_base_moof", 0);
    ret = avformat_write_header(out, &mo);
    av_dict_free(&mo);
    if (ret < 0) {
        cleanup();
        return QObject::tr("Не удалось начать запись файла: %1").arg(avErrStr(ret));
    }
    headerWritten = true;

    // ---- Перенос данных ----
    int64_t startUs = AV_NOPTS_VALUE; // время первого кадра видео
    int64_t lastDts[2] = {INT64_MIN, INT64_MIN};
    int64_t lastVencPts = -1;
    int64_t audioNextPts = AV_NOPTS_VALUE;
    const int64_t durUs = int64_t(std::max(1.0, req_.durationSec) * 1e6);
    double lastRel = 0;
    int64_t xmFrames = 0, mediaBytes = 0;
    double videoEnd = 0;
    bool finishedRange = false;

    auto writePacket = [&](AVPacket *p, int outIdx, AVRational fromTb) -> bool {
        p->stream_index = outIdx;
        av_packet_rescale_ts(p, fromTb, out->streams[outIdx]->time_base);
        const int k = outIdx == 0 ? 0 : 1;
        if (p->dts != AV_NOPTS_VALUE) {
            if (lastDts[k] != INT64_MIN && p->dts <= lastDts[k]) {
                p->dts = lastDts[k] + 1;
                if (p->pts != AV_NOPTS_VALUE && p->pts < p->dts)
                    p->pts = p->dts;
            }
            lastDts[k] = p->dts;
        }
        p->pos = -1;
        if (av_interleaved_write_frame(out, p) < 0)
            return false;
        if (req_.live && outIdx == 0)
            ++videoPackets_;
        return true;
    };

    auto encodeVideo = [&](AVFrame *f) -> bool {
        if (avcodec_send_frame(venc, f) < 0)
            return f == nullptr;
        while (avcodec_receive_packet(venc, opkt) >= 0) {
            if (!writePacket(opkt, 0, venc->time_base))
                return false;
            av_packet_unref(opkt);
        }
        return true;
    };

    auto encodeAudioFifo = [&](bool flush) -> bool {
        const int fs = aenc->frame_size > 0 ? aenc->frame_size : 1024;
        while (av_audio_fifo_size(fifo) >= fs || (flush && av_audio_fifo_size(fifo) > 0)) {
            const int n = std::min(fs, av_audio_fifo_size(fifo));
            AVFrame *ef = av_frame_alloc();
            ef->nb_samples = n;
            ef->format = aenc->sample_fmt;
            ef->sample_rate = aenc->sample_rate;
            ff::copyLayout(ef, aenc);
            if (av_frame_get_buffer(ef, 0) < 0 ||
                av_audio_fifo_read(fifo, reinterpret_cast<void **>(ef->extended_data), n) != n) {
                av_frame_free(&ef);
                return false;
            }
            ef->pts = audioNextPts;
            audioNextPts += n;
            const int sent = avcodec_send_frame(aenc, ef);
            av_frame_free(&ef);
            if (sent < 0)
                return false;
            while (avcodec_receive_packet(aenc, opkt) >= 0) {
                if (!writePacket(opkt, oas->index, aenc->time_base))
                    return false;
                av_packet_unref(opkt);
            }
        }
        return true;
    };

    int part = 0;
    int64_t firstKeyUs = AV_NOPTS_VALUE;
    const bool dahua = !sdk && !req_.live && req_.format == "dhav";
    const QString timeFormat = QStringLiteral("yyyy-MM-dd HH:mm:ss");
    const auto requestTime = [&](const QString &key) {
        auto t = QDateTime::fromString(QUrlQuery(QUrl(input)).queryItemValue(key, QUrl::FullyDecoded), timeFormat);
        t.setTimeSpec(Qt::UTC); // DHAV хранит местные часы регистратора без смещения зоны
        return t;
    };
    auto httpStart = dahua ? requestTime("startTime") : QDateTime();
    if (sdk && (nativeInput_ ? req_.nativeDownload.xml.isEmpty() : req_.hikDevice.scheme() == "dahua")) {
        httpStart = req_.hikFrom;
        httpStart.setTimeSpec(Qt::UTC);
    }
    const auto httpEnd = dahua ? requestTime("endTime") : QDateTime();
    int64_t lastVideoUs = AV_NOPTS_VALUE, lastAudioUs = AV_NOPTS_VALUE;
    qint64 resumeSecond = -1;
    auto boundaries = req_.dahuaStarts;
    for (auto &t : boundaries)
        t.setTimeSpec(Qt::UTC);
    std::unique_ptr<QTemporaryDir> lookaheadDir;
    if (dahua && !boundaries.isEmpty() && httpStart.isValid() && httpEnd.isValid())
        lookaheadDir = std::make_unique<QTemporaryDir>(path + ".download-XXXXXX");
    DahuaPrefetch prefetch(cancel_);
    QString activeSpool;
    int boundary = 0;
    int prefetched = 0;
    const auto rangeUrl = [&](const QDateTime &from, const QDateTime &to) {
        QUrl u(input);
        QUrlQuery q(u);
        q.removeAllQueryItems("startTime");
        q.removeAllQueryItems("endTime");
        q.addQueryItem("startTime", from.toString(timeFormat));
        q.addQueryItem("endTime", to.toString(timeFormat));
        u.setQuery(q);
        return u.toEncoded();
    };
    const auto spoolPath = [&](qint64 sec) { return lookaheadDir->filePath(QString::number(sec) + ".dav"); };
    auto startNextDownload = [&](qint64 sec) {
        if (!lookaheadDir || !lookaheadDir->isValid())
            return;
        while (boundary < boundaries.size() && boundaries.at(boundary).toSecsSinceEpoch() <= sec)
            ++boundary;
        if (boundary >= boundaries.size())
            return;
        const auto start = boundaries.at(boundary);
        if (start.toSecsSinceEpoch() == prefetch.second())
            return;
        const auto end = boundary + 1 < boundaries.size() ? boundaries.at(boundary + 1) : httpEnd;
        if (end > start) {
            const auto alternate = end > start.addSecs(1) ? rangeUrl(start.addSecs(1), end) : QByteArray();
            prefetch.start(start.toSecsSinceEpoch(), rangeUrl(start, end), alternate, spoolPath(start.toSecsSinceEpoch()));
        }
    };
    int joins = 0, gaps = 0;
    bool awaitingKey = false, refused = false, reachedEnd = false;
    int64_t clockOffset = 0;
    QString incomplete;
    // Повторно используем выходные дорожки только при совпадении параметров.
    auto nextPart = [&](const QByteArray &address) -> bool {
        AVFormatContext *next = avformat_alloc_context();
        if (!next)
            return false;
        next->interrupt_callback = in->interrupt_callback;
        AVDictionary *opts = nullptr;
        if (!dahua) {
            av_dict_set(&opts, "post_data", parts.at(part).second.toHex().constData(), 0);
            av_dict_set(&opts, "content_type", "application/xml", 0);
        }
        av_dict_set(&opts, "rw_timeout", "30000000", 0);
        av_dict_set(&opts, "seekable", "0", 0);
        const int opened = avformat_open_input(&next, address.constData(), dahua ? ifmt : nullptr, &opts);
        av_dict_free(&opts);
        if (opened < 0) {
            refused = opened == AVERROR_HTTP_UNAUTHORIZED || opened == AVERROR_HTTP_FORBIDDEN || opened == AVERROR(EACCES);
            retrySource_ = !dahua && !refused;
            return false;
        }
        auto matches = [&](int i) {
            if (i < 0)
                return true;
            if (unsigned(i) >= next->nb_streams || av_cmp_q(in->streams[i]->time_base, next->streams[i]->time_base))
                return false;
            const auto *a = in->streams[i]->codecpar;
            const auto *b = next->streams[i]->codecpar;
            return a->codec_id == b->codec_id && a->width == b->width && a->height == b->height
                   && a->sample_rate == b->sample_rate && a->extradata_size == b->extradata_size
                   && (!a->extradata_size || !memcmp(a->extradata, b->extradata, a->extradata_size));
        };
        if (avformat_find_stream_info(next, nullptr) < 0 || !matches(vidx) || !matches(aidx)) {
            avformat_close_input(&next);
            return false;
        }
        avformat_close_input(&in);
        if (!activeSpool.isEmpty())
            QFile::remove(activeSpool);
        activeSpool.clear();
        in = next;
        if (!dahua)
            startUs = firstKeyUs = AV_NOPTS_VALUE;
        return true;
    };

    while (!cancel_ && !finish_ && !finishedRange) {
        ret = av_read_frame(in, pkt);
        if (ret == AVERROR(EAGAIN))
            continue;
        if (ret == AVERROR_EOF && part + 1 < parts.size() && !cancel_) {
            ++part;
            retrySource_ = true;
            if (startUs == AV_NOPTS_VALUE || std::abs(videoEnd - parts.at(part).first) > 0.15 || !nextPart(url)) {
                err = QObject::tr("Не удалось продолжить выгрузку следующего файла ISAPI");
                break;
            }
            retrySource_ = false;
            continue;
        }
        if (ret < 0 && dahua && !cancel_ && lastVideoUs != AV_NOPTS_VALUE && httpStart.isValid()
            && httpEnd.isValid() && videoEnd + (req_.analyze ? std::min(2.0, req_.durationSec * 0.20) : 0.15) < req_.durationSec) {
            // На стыке файлов XVR закрывает HTTP даже при большем Content-Length.
            // Сначала проверяем последнюю секунду, затем следующую (пустой ответ на точной границе).
            const qint64 sec = lastVideoUs / AV_TIME_BASE;
            bool opened = false;
            if (lookaheadDir && std::abs(prefetch.second() - sec) <= 1) {
                const int result = prefetch.take();
                refused = result == AVERROR_HTTP_UNAUTHORIZED || result == AVERROR_HTTP_FORBIDDEN || result == AVERROR(EACCES);
                if (result == 0) {
                    const auto path = spoolPath(prefetch.second());
                    if (nextPart(path.toUtf8())) {
                        activeSpool = path;
                        awaitingKey = true;
                        ++prefetched;
                        continue;
                    }
                    QFile::remove(path);
                }
            }
            while (!cancel_ && !refused && resumeSecond < sec + 1 && joins < 512) {
                resumeSecond = std::max(sec, resumeSecond + 1);
                const auto t = QDateTime::fromSecsSinceEpoch(resumeSecond, Qt::UTC);
                if (t < httpStart || t >= httpEnd)
                    break;
                report(lastRel / req_.durationSec, QObject::tr("Dahua HTTP · продолжение с %1").arg(t.toString("HH:mm:ss")));
                if (nextPart(rangeUrl(t, httpEnd))) {
                    awaitingKey = true;
                    opened = true;
                    break;
                }
            }
            if (opened)
                continue;
        }
        if (ret < 0)
            break; // конец выгрузки
        const bool isV = pkt->stream_index == vidx;
        const bool isA = aidx >= 0 && pkt->stream_index == aidx;
        if (!isV && !isA) {
            av_packet_unref(pkt);
            continue;
        }
        mediaBytes += pkt->size;
        const AVRational tb = in->streams[pkt->stream_index]->time_base;
        // DVRIP передаёт Annex B без временных меток. Один пакет после парсера — один кадр.
        if (rawXm && isV) {
            const AVRational period{1, std::clamp(xm->fps(), 1, 120)};
            pkt->pts = pkt->dts = av_rescale_q(xmFrames++, period, tb);
            pkt->duration = av_rescale_q(xmFrames, period, tb) - pkt->pts;
        }
        const int64_t ts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
        if (ts == AV_NOPTS_VALUE) {
            av_packet_unref(pkt);
            continue;
        }
        const int64_t us = av_rescale_q(ts, tb, AV_TIME_BASE_Q);
        if (dahua && awaitingKey) {
            if (!isV || !(pkt->flags & AV_PKT_FLAG_KEY) || us <= lastVideoUs) {
                av_packet_unref(pkt);
                continue;
            }
            if (us - lastVideoUs > 2 * AV_TIME_BASE) {
                av_packet_unref(pkt);
                break;
            }
            if (us - lastVideoUs > 250000)
                ++gaps;
            ++joins;
            awaitingKey = false;
            startNextDownload(us / AV_TIME_BASE);
        }
        if (dahua && isA && us <= lastAudioUs) {
            av_packet_unref(pkt);
            continue;
        }
        if (startUs == AV_NOPTS_VALUE) {
            // начинаем с ключевого кадра видео
            if (!isV || !(pkt->flags & AV_PKT_FLAG_KEY)) {
                av_packet_unref(pkt);
                continue;
            }
            if (firstKeyUs == AV_NOPTS_VALUE)
                firstKeyUs = us;
            const int offset = parts.isEmpty() ? 0 : parts.at(part).first;
            if (offset < 0) {
                // Проверяем привязку к ключевому кадру. Большой сдвиг — запрос RTSP с точной меткой.
                const int64_t delta = us - firstKeyUs + int64_t(offset) * AV_TIME_BASE;
                if (delta < -150000) {
                    const double elapsed = (QDateTime::currentMSecsSinceEpoch() - wallStart) / 1000.0;
                    const double readSec = (us - firstKeyUs) / 1e6;
                    if (elapsed > 5 && readSec < elapsed && -delta > 5000000 && !req_.fallbackUrl.isEmpty()) {
                        retrySource_ = true;
                        err = QObject::tr("Выгрузка с начала файла медленнее воспроизведения");
                        break;
                    }
                    report(0, QObject::tr("ISAPI · до начала фрагмента %1 с").arg(-delta / AV_TIME_BASE));
                    av_packet_unref(pkt);
                    continue;
                }
                if (delta > 150000) {
                    retrySource_ = true;
                    err = QObject::tr("В начале выбранного интервала нет ключевого кадра");
                    break;
                }
            }
            startUs = us - int64_t(std::max(0, offset)) * AV_TIME_BASE;
            if (dahua)
                startNextDownload(us / AV_TIME_BASE);
            if (httpStart.isValid()) {
                // Регистратор начинает с ближайшего ключевого кадра. Привязка конца — к часам устройства.
                const int64_t delta = us - httpStart.toSecsSinceEpoch() * AV_TIME_BASE;
                if (std::abs(delta) <= 3 * AV_TIME_BASE)
                    clockOffset = delta;
            }
        }
        const int64_t rel = us - startUs;
        if (rel < 0) {
            av_packet_unref(pkt);
            continue;
        }
        if (!wholeIsapi && !req_.live && rel + clockOffset >= durUs) {
            av_packet_unref(pkt);
            if (isV) {
                reachedEnd = true;
                break;
            }
            continue;
        }
        if (req_.live && rel > durUs + 1000000) { // вышли за конец отрезка
            av_packet_unref(pkt);
            finishedRange = true;
            break;
        }

        if (isV) {
            lastVideoUs = std::max(lastVideoUs, us);
            lastRel = std::max(lastRel, (rel + clockOffset) / 1e6);
            videoEnd = std::max(videoEnd, (rel + clockOffset) / 1e6 + std::clamp(pkt->duration * av_q2d(tb), 0.0, 1.0));
            if (copyVideo) {
                const int64_t off = av_rescale_q(startUs, AV_TIME_BASE_Q, tb);
                if (pkt->pts != AV_NOPTS_VALUE)
                    pkt->pts -= off;
                if (pkt->dts != AV_NOPTS_VALUE)
                    pkt->dts -= off;
                if (!writePacket(pkt, 0, tb)) {
                    err = QObject::tr("Ошибка записи файла (нет места на диске?)");
                    break;
                }
            } else if (avcodec_send_packet(vdec, pkt) >= 0) {
                while (avcodec_receive_frame(vdec, frm) >= 0) {
                    const int64_t fts = frm->best_effort_timestamp != AV_NOPTS_VALUE ? frm->best_effort_timestamp : frm->pts;
                    const int64_t frel = fts == AV_NOPTS_VALUE ? int64_t(lastRel * 1e6) : av_rescale_q(fts, vtb, AV_TIME_BASE_Q) - startUs;
                    if (frel >= 0) {
                        if (!sws || frm->width != vdec->width || frm->height != vdec->height) {
                            sws_freeContext(sws);
                            sws = sws_getContext(frm->width, frm->height, AVPixelFormat(frm->format), venc->width,
                                                 venc->height, venc->pix_fmt, SWS_BICUBIC, nullptr, nullptr, nullptr);
                        }
                        if (sws && av_frame_make_writable(sfrm) >= 0) {
                            sws_scale(sws, frm->data, frm->linesize, 0, frm->height, sfrm->data, sfrm->linesize);
                            int64_t p = frel / 1000;
                            if (p <= lastVencPts)
                                p = lastVencPts + 1;
                            lastVencPts = p;
                            sfrm->pts = p;
                            if (!encodeVideo(sfrm)) {
                                err = QObject::tr("Ошибка сжатия видео (%1)").arg(encName);
                                break;
                            }
                        }
                    }
                    av_frame_unref(frm);
                }
            }
        } else if (isA) {
            lastAudioUs = us;
            if (copyAudio) {
                const int64_t off = av_rescale_q(startUs, AV_TIME_BASE_Q, tb);
                if (pkt->pts != AV_NOPTS_VALUE)
                    pkt->pts -= off;
                if (pkt->dts != AV_NOPTS_VALUE)
                    pkt->dts -= off;
                writePacket(pkt, oas->index, tb);
            } else if (avcodec_send_packet(adec, pkt) >= 0) {
                while (avcodec_receive_frame(adec, afrm) >= 0) {
                    if (audioNextPts == AV_NOPTS_VALUE)
                        audioNextPts = av_rescale(rel, aenc->sample_rate, 1000000);
                    const int maxOut = int(av_rescale_rnd(afrm->nb_samples, aenc->sample_rate, afrm->sample_rate, AV_ROUND_UP)) + 64;
                    std::vector<uint8_t *> planes(size_t(ff::channels(aenc)), nullptr);
                    if (av_samples_alloc(planes.data(), nullptr, ff::channels(aenc), maxOut, aenc->sample_fmt, 0) >= 0) {
                        const int n = swr_convert(swr, planes.data(), maxOut,
                                                  const_cast<const uint8_t **>(afrm->extended_data), afrm->nb_samples);
                        if (n > 0)
                            av_audio_fifo_write(fifo, reinterpret_cast<void **>(planes.data()), n);
                        av_freep(&planes[0]);
                    }
                    av_frame_unref(afrm);
                    if (!encodeAudioFifo(false)) {
                        err = QObject::tr("Ошибка записи звука");
                        break;
                    }
                }
            }
        }
        av_packet_unref(pkt);
        if (!err.isEmpty())
            break;

        if (req_.realtime && lastRel >= req_.durationSec)
            finishedRange = true;
        if (QDateTime::currentMSecsSinceEpoch() - lastReportMs_ < 250)
            continue;
        // Ход выполнения и скорость
        const double frac = std::min(1.0, lastRel / std::max(1.0, req_.durationSec));
        const double wall = std::max(0.001, (QDateTime::currentMSecsSinceEpoch() - wallStart) / 1000.0);
        const double speed = lastRel / wall;
        QString info = QObject::tr("%1 из %2").arg(QTime(0, 0).addSecs(int(lastRel)).toString("HH:mm:ss"),
                                                     QTime(0, 0).addSecs(int(req_.durationSec)).toString("HH:mm:ss"));
        if (speed > 0.05) {
            info += QObject::tr(" · скорость ×%1").arg(speed, 0, 'f', 1);
            const double left = (req_.durationSec - lastRel) / speed;
            if (left > 1)
                info += QObject::tr(" · осталось ~%1").arg(QTime(0, 0).addSecs(int(left)).toString("HH:mm:ss"));
        }
        info.prepend(method + " · ");
        if (!sdk) rate_ = mediaBytes / wall / 1e6;
        info += QObject::tr(" · %1 МБ/с").arg(mediaBytes / wall / 1000000.0, 0, 'f', 2);
        report(sdk ? 0.9 + 0.1 * frac : frac, info);
    }

    if (cancel_) {
        cleanup();
        return QObject::tr("Отменено");
    }
    if (err.isEmpty() && wholeIsapi) {
        const int64_t received = in->pb ? avio_tell(in->pb) : -1;
        const bool gotHttpBody = contentLength > 0 && received >= contentLength;
        const bool cleanEof = ret == AVERROR_EOF && in->pb && in->pb->error >= 0;
        if ((contentLength > 0 && !gotHttpBody) || (!gotHttpBody && !cleanEof)) {
            retrySource_ = true;
            err = contentLength > 0 && received >= 0
                ? QObject::tr("Получено %1 из %2 МБ").arg(received / 1e6, 0, 'f', 2).arg(contentLength / 1e6, 0, 'f', 2)
                : QObject::tr("Передача файла прервана");
        }
    }
    // У границы записи камера может закончить поток чуть раньше заданного времени.
    // Ошибки передачи и записи на диск проверяются отдельно.
    // Регистратор может округлить границу до ключевого кадра. Только для поиска
    // допускаем короткий хвост: следующий запрос перекрывает последние три секунды.
    const double tailTolerance = req_.analyze && !refused
        ? std::min(2.0, req_.durationSec * 0.20)
        : std::min(0.5, req_.durationSec * 0.05);
    if (err.isEmpty() && !wholeIsapi && !req_.live && !(dahua && reachedEnd) && startUs != AV_NOPTS_VALUE && videoEnd + tailTolerance < req_.durationSec) {
        retrySource_ = !dahua && (sdk || !req_.fallbackUrl.isEmpty());
        const auto reason = QObject::tr("Запись оборвалась на %1 с из %2 с").arg(lastRel, 0, 'f', 1).arg(req_.durationSec);
        if (dahua)
            incomplete = refused ? QObject::tr("Dahua отказал в продолжении выгрузки") : reason;
        else
            err = reason;
    }
    if (err.isEmpty() && startUs == AV_NOPTS_VALUE) {
        retrySource_ = wholeIsapi || sdk || !req_.fallbackUrl.isEmpty() || unpaced;
        cleanup();
        return QObject::tr("Нет записей за выбранный период");
    }

    // Дописываем хвосты кодеров
    if (err.isEmpty()) {
        if (venc) {
            if (vdec) {
                avcodec_send_packet(vdec, nullptr);
                while (avcodec_receive_frame(vdec, frm) >= 0)
                    av_frame_unref(frm); // последние кадры после конца не нужны
            }
            encodeVideo(nullptr);
        }
        if (aenc) {
            if (!encodeAudioFifo(true))
                err = QObject::tr("Ошибка записи звука");
            avcodec_send_frame(aenc, nullptr);
            while (avcodec_receive_packet(aenc, opkt) >= 0) {
                writePacket(opkt, oas->index, aenc->time_base);
                av_packet_unref(opkt);
            }
        }
    }
    if (headerWritten && av_write_trailer(out) < 0 && err.isEmpty())
        err = QObject::tr("Не удалось завершить запись файла");
    if (out->pb && !(out->oformat->flags & AVFMT_NOFILE) && avio_closep(&out->pb) < 0 && err.isEmpty())
        err = QObject::tr("Не удалось сохранить файл");
    cleanup();
    if (err.isEmpty() && !incomplete.isEmpty()) {
        keepPartial_ = true;
        return incomplete;
    }
    if (err.isEmpty()) {
        if (req_.analyze) analyzedVideoMs_ = qRound64(videoEnd * 1000);
        QString summary = QObject::tr("%1 · %2 · ×%3").arg(method, encName)
                         .arg(videoEnd * 1000 / std::max<qint64>(1, QDateTime::currentMSecsSinceEpoch() - wallStart), 0, 'f', 1);
        if (wholeIsapi && !sdk && req_.nativeDownload.expectedBytes > 0 && contentLength > 0
            && contentLength != req_.nativeDownload.expectedBytes)
            summary += tr(" · размер отличается от индекса");
        if (wholeIsapi && std::abs(videoEnd - req_.durationSec) > 0.15)
            summary += QObject::tr(" · длительность файла %1").arg(QTime(0, 0).addSecs(int(videoEnd)).toString("HH:mm:ss"));
        if (joins)
            summary += QObject::tr(" · продолжений: %1").arg(joins);
        if (prefetched)
            summary += QObject::tr(" · заранее скачано: %1").arg(prefetched);
        if (gaps)
            summary.prepend(QObject::tr("⚠ Разрывов на стыках: %1 · ").arg(gaps));
        report(1.0, summary);
    }
    return err;
}
