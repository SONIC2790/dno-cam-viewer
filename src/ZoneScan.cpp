#include "ZoneScan.h"
#include "FFCompat.h"
#include <QObject>
#include <algorithm>
#include <cmath>
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
}

QString scanZone(const QString &path, QRectF area, int sensitivity, const std::atomic<bool> &stop,
                 QVector<QPair<int,int>> &hits)
{
    AVFormatContext *in = nullptr;
    AVCodecContext *decoder = nullptr;
    AVFrame *frame = av_frame_alloc();
    AVPacket *packet = av_packet_alloc();
    SwsContext *scale = nullptr;
    const auto run = [&]() -> QString {
        const auto error = QObject::tr("Не удалось декодировать фрагмент для анализа");
        if (!frame || !packet || avformat_open_input(&in, path.toUtf8().constData(), nullptr, nullptr) < 0 ||
            avformat_find_stream_info(in, nullptr) < 0) return error;
        const int stream = av_find_best_stream(in, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (stream < 0) return error;
        auto *video = in->streams[stream];
        decoder = ff::openPreviewDecoder(video->codecpar, video->time_base);
        if (!decoder) return QObject::tr("No compatible decoder in Codec Preview; select a supported system or external runtime.");
        constexpr int w = 320, h = 180;
        QRect zone = QRectF(area.x()*w, area.y()*h, area.width()*w, area.height()*h)
                         .toAlignedRect().intersected(QRect(0,0,w,h));
        if (zone.width() < 3 || zone.height() < 3) return QObject::tr("Выделите область крупнее");
        QByteArray prev(w*h+64, 0), gray(w*h+64, 0);
        int last = -1000;
        qint64 origin = AV_NOPTS_VALUE;
        const int count = zone.width()*zone.height();
        const int threshold = 40 - sensitivity*26/100;
        const int minPixels = std::max(4, count*(55-50*sensitivity/100)/1000);
        // Пять сравнений в секунду. Вычитаем общий сдвиг яркости при переключении экспозиции.
        const auto compare = [&](int ms) {
            if (last >= 0 && ms-last <= 1000) {
                int sum = 0, changed = 0;
                for (int y=zone.top(); y<=zone.bottom(); ++y)
                    for (int x=zone.left(); x<=zone.right(); ++x) {
                        int i = y*w+x;
                        sum += uchar(gray.at(i)) - uchar(prev.at(i));
                    }
                const int bias = sum / count;
                for (int y=zone.top(); y<=zone.bottom(); ++y)
                    for (int x=zone.left(); x<=zone.right(); ++x) {
                        int i = y*w+x;
                        changed += std::abs(uchar(gray.at(i))-uchar(prev.at(i))-bias) >= threshold;
                    }
                if (changed >= minPixels) {
                    if (!hits.isEmpty() && ms-hits.last().second <= 1500) hits.last().second = ms;
                    else hits.append(qMakePair(last,ms));
                }
            }
            last = ms;
            gray.swap(prev);
        };
        while (!stop) {
            int rc = av_read_frame(in,packet);
            const bool flush = rc == AVERROR_EOF;
            if (rc < 0 && !flush) return error;
            if (!flush && packet->stream_index != stream) { av_packet_unref(packet); continue; }
            rc = avcodec_send_packet(decoder, flush ? nullptr : packet);
            av_packet_unref(packet);
            if (rc < 0) return error;
            while (!stop && (rc = avcodec_receive_frame(decoder,frame)) >= 0) {
                const auto ts = frame->best_effort_timestamp;
                if (ts == AV_NOPTS_VALUE) continue;
                if (origin == AV_NOPTS_VALUE) origin = ts;
                const int ms = int(av_rescale_q(ts-origin, video->time_base, AVRational{1,1000}));
                if (ms-last < 200) continue;
                scale = sws_getCachedContext(scale, frame->width, frame->height, AVPixelFormat(frame->format),
                                            w,h,AV_PIX_FMT_GRAY8,SWS_AREA,nullptr,nullptr,nullptr);
                uint8_t *dst[] = {reinterpret_cast<uint8_t *>(gray.data()),nullptr,nullptr,nullptr};
                int stride[] = {w,0,0,0};
                if (!scale || sws_scale(scale,frame->data,frame->linesize,0,frame->height,dst,stride) != h) return error;
                compare(ms);
            }
            if (rc < 0 && rc != AVERROR(EAGAIN) && rc != AVERROR_EOF) return error;
            if (flush) break;
        }
        if (stop) return QObject::tr("Отменено");
        return last > 0 ? QString() : error;
    };
    const auto result = run();
    sws_freeContext(scale);
    av_packet_free(&packet);
    av_frame_free(&frame);
    avcodec_free_context(&decoder);
    avformat_close_input(&in);
    return result;
}
