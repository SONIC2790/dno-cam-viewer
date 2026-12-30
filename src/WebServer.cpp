#include "WebServer.h"
#include <QRegularExpression>
#include "RecServer.h"
#include "Archive.h"
#include "Auth.h"
#include "DeviceStore.h"
#include "Ptz.h"
#include "StreamDecoder.h"
#include "StreamLog.h"
#include "StreamManager.h"
#include "TlsServer.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

#include <QBuffer>
#include <QCoreApplication>
#include <QDir>
#include <QStorageInfo>
#include <QThreadPool>
#include <QCryptographicHash>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <QNetworkInterface>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QRandomGenerator>
#include <QSettings>
#include <QTcpServer>
#include <QTcpSocket>
#include <QSet>

#include <algorithm>
#include <mutex>

namespace {

constexpr int kMaxHeader = 16 * 1024;
constexpr int kMaxBody = 64 * 1024;
constexpr qint64 kSessionMs = 7LL * 24 * 3600 * 1000; // вход помнится неделю (продлевается при работе)
constexpr int kMaxFails = 5;
constexpr qint64 kBlockMs = 5 * 60 * 1000;
constexpr int kMaxStreamBuffer = 8 * 1024 * 1024; // браузер не успевает забирать — разорвать (переподключится)
const char *kCookie = "dno_session";

QByteArray statusText(int code)
{
    switch (code) {
    case 200: return "OK";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 413: return "Payload Too Large";
    case 429: return "Too Many Requests";
    case 503: return "Service Unavailable";
    default: return "Error";
    }
}

QByteArray commonHeaders()
{
    return "X-Content-Type-Options: nosniff\r\n"
           "X-Frame-Options: DENY\r\n"
           "Referrer-Policy: no-referrer\r\n"
           "Cache-Control: no-store\r\n";
}

void send(QTcpSocket *s, int code, const QByteArray &type, const QByteArray &body, const QByteArray &extra = {})
{
    if (!s || s->state() != QAbstractSocket::ConnectedState)
        return;
    QByteArray h = "HTTP/1.1 " + QByteArray::number(code) + " " + statusText(code) + "\r\n";
    h += "Content-Type: " + type + "\r\n";
    h += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
    h += commonHeaders();
    h += extra;
    h += "Connection: close\r\n\r\n";
    s->write(h);
    s->write(body);
    s->disconnectFromHost();
}

void sendJson(QTcpSocket *s, int code, const QJsonObject &o, const QByteArray &extra = {})
{
    send(s, code, "application/json; charset=utf-8", QJsonDocument(o).toJson(QJsonDocument::Compact), extra);
}

void sendError(QTcpSocket *s, int code, const QString &msg) { sendJson(s, code, QJsonObject{{"error", msg}}); }

// Кадр WebSocket от сервера (без маски): 0x1 — текст, 0x2 — двоичный, 0x8 — закрытие
QByteArray wsFrame(int opcode, const QByteArray &payload)
{
    QByteArray f;
    f.append(char(0x80 | opcode));
    const qint64 n = payload.size();
    if (n < 126) {
        f.append(char(n));
    } else if (n < 65536) {
        f.append(char(126));
        f.append(char((n >> 8) & 0xff));
        f.append(char(n & 0xff));
    } else {
        f.append(char(127));
        for (int i = 7; i >= 0; --i)
            f.append(char((n >> (8 * i)) & 0xff));
    }
    f.append(payload);
    return f;
}

QString randomToken()
{
    QByteArray b(32, 0);
    for (auto &c : b)
        c = char(QRandomGenerator::system()->bounded(256));
    return QString::fromLatin1(b.toHex());
}

// ---------- Кодек для MSE: строка вида avc1.640028 / hvc1.1.6.L120.B0 ----------
QByteArray unescapeRbsp(const uint8_t *p, int n)
{
    QByteArray out;
    int zeros = 0;
    for (int i = 0; i < n; ++i) {
        if (zeros >= 2 && p[i] == 3) {
            zeros = 0;
            continue;
        }
        zeros = p[i] == 0 ? zeros + 1 : 0;
        out.append(char(p[i]));
    }
    return out;
}

// Перебор NAL в Annex B (00 00 01 / 00 00 00 01)
template <typename F> void forEachNal(const uint8_t *d, int n, F f)
{
    int i = 0, start = -1;
    auto flush = [&](int end) {
        if (start >= 0 && end > start)
            f(d + start, end - start);
    };
    while (i + 3 <= n) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            int end = i;
            if (end > 0 && d[end - 1] == 0)
                --end;
            flush(end);
            i += 3;
            start = i;
        } else {
            ++i;
        }
    }
    flush(n);
}

QString codecString(const AVCodecParameters *par)
{
    const uint8_t *e = par->extradata;
    const int n = par->extradata_size;
    if (par->codec_id == AV_CODEC_ID_H264) {
        if (n >= 4 && e[0] == 1) // avcC
            return QString::asprintf("avc1.%02X%02X%02X", e[1], e[2], e[3]);
        QString res;
        forEachNal(e, n, [&](const uint8_t *nal, int len) {
            if (res.isEmpty() && len >= 4 && (nal[0] & 0x1f) == 7)
                res = QString::asprintf("avc1.%02X%02X%02X", nal[1], nal[2], nal[3]);
        });
        return res.isEmpty() ? QStringLiteral("avc1.640028") : res;
    }
    if (par->codec_id == AV_CODEC_ID_HEVC) {
        int profile = 1, level = 120;
        bool tier = false;
        auto fromPtl = [&](const QByteArray &ptl) { // ptl[0]: profile_space(2) tier(1) profile_idc(5) … [11]: level
            if (ptl.size() >= 12) {
                profile = uchar(ptl[0]) & 0x1f;
                tier = uchar(ptl[0]) & 0x20;
                level = uchar(ptl[11]);
            }
        };
        if (n >= 23 && e[0] == 1) { // hvcC: [1] profile, [12] level
            profile = e[1] & 0x1f;
            tier = e[1] & 0x20;
            level = e[12];
        } else {
            bool found = false;
            forEachNal(e, n, [&](const uint8_t *nal, int len) {
                if (!found && len > 16 && ((nal[0] >> 1) & 0x3f) == 33) { // SPS
                    const QByteArray rbsp = unescapeRbsp(nal + 2, len - 2);
                    fromPtl(rbsp.mid(1)); // после sps_video_parameter_set_id / max_sub_layers / nesting
                    found = true;
                }
            });
        }
        const char *compat = profile == 2 ? "4" : "6";
        return QString("hvc1.%1.%2.%3%4.B0").arg(profile).arg(compat).arg(tier ? 'H' : 'L').arg(level);
    }
    return {};
}

// Параметры (SPS/PPS/VPS) из ключевого кадра, если камера не прислала их в описании потока
QByteArray paramSetsFromKeyframe(const AVPacket *pkt, AVCodecID id)
{
    QByteArray out;
    forEachNal(pkt->data, pkt->size, [&](const uint8_t *nal, int len) {
        const int t = id == AV_CODEC_ID_H264 ? (nal[0] & 0x1f) : ((nal[0] >> 1) & 0x3f);
        const bool ps = id == AV_CODEC_ID_H264 ? (t == 7 || t == 8) : (t >= 32 && t <= 34);
        if (ps) {
            out.append(QByteArray::fromRawData("\0\0\0\1", 4));
            out.append(reinterpret_cast<const char *>(nal), len);
        }
    });
    return out;
}

#if LIBAVFORMAT_VERSION_MAJOR >= 61
int muxWrite(void *opaque, const uint8_t *buf, int size);
#else
int muxWrite(void *opaque, uint8_t *buf, int size);
#endif

// ---------- Видео в браузер: упаковка пакетов камеры во фрагментированный MP4 ----------
// Состояние общее для потока приёма (sink) и потока интерфейса (отдача в сокет); защищено m.
struct MuxState {
    std::mutex m;
    QByteArray out;       // готовые байты для браузера
    QString codec;        // строка кодека (известна после первого ключевого кадра)
    bool ended = false;   // поток закончился / переподключился — закрыть ответ (браузер откроет заново)
    QString endReason;
    // Только поток приёма:
    AVFormatContext *ctx = nullptr;
    bool native = false;
    int64_t audioBase = AV_NOPTS_VALUE, lastAudio = -1;
    AVRational inTb{1, 90000};
    int session = -1;
    int64_t base = AV_NOPTS_VALUE;
    int64_t lastDts = INT64_MIN;
    bool unsupported = false;

    ~MuxState() { closeMux(); }
    void closeMux()
    {
        if (!ctx)
            return;
        if (ctx->pb) {
            av_freep(&ctx->pb->buffer);
            avio_context_free(&ctx->pb);
        }
        avformat_free_context(ctx);
        ctx = nullptr;
    }

    void finish(const QString &why)
    {
        std::lock_guard<std::mutex> lk(m);
        ended = true;
        endReason = why;
    }

    // Вызывается в потоке приёма
    void onPacket(const AVFormatContext *fmt, const AVPacket *pkt, int vidx, int aidx, int session_)
    {
        const bool audio = native && aidx >= 0 && pkt->stream_index == aidx;
        if (ended || unsupported || (!audio && pkt->stream_index != vidx))
            return;
        if (session >= 0 && session != session_) {
            finish("reconnect");
            return;
        }
        if (audio) {
            if (!ctx || ctx->nb_streams < 2) return;
            auto p = av_packet_clone(pkt);
            if (!p) return;
            int64_t ts = p->pts != AV_NOPTS_VALUE ? p->pts : p->dts;
            if (ts != AV_NOPTS_VALUE) {
                if (audioBase == AV_NOPTS_VALUE) audioBase = ts;
                const auto tb = fmt->streams[aidx]->time_base;
                p->stream_index = 1;
                p->pos = -1;
                p->pts = p->dts = ts - audioBase;
                av_packet_rescale_ts(p, tb, ctx->streams[1]->time_base);
                p->pts = p->dts = lastAudio = std::max(lastAudio + 1, p->dts);
                if (av_write_frame(ctx,p) < 0) finish("audio");
                avio_flush(ctx->pb);
            }
            av_packet_free(&p);
            return;
        }
        if (!ctx) {
            if (!(pkt->flags & AV_PKT_FLAG_KEY))
                return; // начинаем с ключевого кадра
            const AVStream *in = fmt->streams[vidx];
            const AVCodecID id = in->codecpar->codec_id;
            if (!native && id != AV_CODEC_ID_H264 && id != AV_CODEC_ID_HEVC) {
                unsupported = true;
                finish("codec");
                return;
            }
            session = session_;
            inTb = in->time_base;
            if (avformat_alloc_output_context2(&ctx, nullptr, native ? "matroska" : "mp4", nullptr) < 0 || !ctx) {
                finish("mux");
                return;
            }
            AVStream *os = avformat_new_stream(ctx, nullptr);
            avcodec_parameters_copy(os->codecpar, in->codecpar);
            os->codecpar->codec_tag = !native && id == AV_CODEC_ID_HEVC ? MKTAG('h', 'v', 'c', '1') : 0;
            if ((id == AV_CODEC_ID_H264 || id == AV_CODEC_ID_HEVC) && os->codecpar->extradata_size == 0) {
                const QByteArray ps = paramSetsFromKeyframe(pkt, id);
                if (!ps.isEmpty()) {
                    os->codecpar->extradata = static_cast<uint8_t *>(av_mallocz(ps.size() + AV_INPUT_BUFFER_PADDING_SIZE));
                    memcpy(os->codecpar->extradata, ps.constData(), size_t(ps.size()));
                    os->codecpar->extradata_size = ps.size();
                }
            }
            os->time_base = AVRational{1, 90000};
            if (native && aidx >= 0) {
                auto src = fmt->streams[aidx];
                auto par = src->codecpar;
                if (par->sample_rate > 0 && avformat_query_codec(ctx->oformat, par->codec_id, FF_COMPLIANCE_NORMAL) > 0) {
                    auto track = avformat_new_stream(ctx,nullptr);
                    if (!track || avcodec_parameters_copy(track->codecpar,par) < 0) {
                        finish("audio");
                        return;
                    }
                    track->codecpar->codec_tag = 0;
                    track->time_base = src->time_base;
                }
            }
            const int bufSize = 64 * 1024;
            ctx->pb = avio_alloc_context(static_cast<unsigned char *>(av_malloc(bufSize)), bufSize, 1, this, nullptr,
                                         muxWrite, nullptr);
            ctx->flags |= AVFMT_FLAG_CUSTOM_IO | AVFMT_FLAG_FLUSH_PACKETS;
            AVDictionary *o = nullptr;
            if (native) {
                av_dict_set(&o, "live", "1", 0);
                av_dict_set(&o, "cluster_time_limit", "100", 0);
            } else av_dict_set(&o, "movflags", "+empty_moov+default_base_moof+frag_every_frame+skip_trailer", 0);
            const int ret = avformat_write_header(ctx, &o);
            av_dict_free(&o);
            if (ret < 0) {
                closeMux();
                finish("header");
                return;
            }
            const QString c = native ? QStringLiteral("matroska") : codecString(os->codecpar);
            {
                std::lock_guard<std::mutex> lk(m);
                codec = c;
            }
        }
        AVPacket *p = av_packet_clone(pkt);
        if (!p)
            return;
        int64_t ts = p->dts != AV_NOPTS_VALUE ? p->dts : p->pts;
        if (ts == AV_NOPTS_VALUE) {
            av_packet_free(&p);
            return;
        }
        if (base == AV_NOPTS_VALUE)
            base = ts;
        const AVRational otb = ctx->streams[0]->time_base;
        int64_t dts = av_rescale_q(ts - base, inTb, otb);
        int64_t pts = p->pts != AV_NOPTS_VALUE ? av_rescale_q(p->pts - base, inTb, otb) : dts;
        if (dts <= lastDts)
            dts = lastDts + 1;
        if (pts < dts)
            pts = dts;
        lastDts = dts;
        p->dts = dts;
        p->pts = pts;
        p->stream_index = 0;
        p->pos = -1;
        if (av_write_frame(ctx, p) < 0) {
            av_packet_free(&p);
            finish("write");
            return;
        }
        av_packet_free(&p);
        avio_flush(ctx->pb);
    }
};

#if LIBAVFORMAT_VERSION_MAJOR >= 61
int muxWrite(void *opaque, const uint8_t *buf, int size)
#else
int muxWrite(void *opaque, uint8_t *buf, int size)
#endif
{
    auto *st = static_cast<MuxState *>(opaque);
    std::lock_guard<std::mutex> lk(st->m);
    if (st->out.size() > kMaxStreamBuffer) {
        st->ended = true;
        st->endReason = "slow";
        return size; // данные выбрасываются, соединение будет закрыто
    }
    st->out.append(reinterpret_cast<const char *>(buf), size);
    return size;
}

// Служба отдаёт архив в Matroska. Для экспорта пересылаем её ответ без повторного мультиплексирования.
void relayArchive(QTcpSocket *socket,const QString &url)
{
    auto manager = new QNetworkAccessManager(socket);
    QNetworkRequest req{QUrl(url)};
    req.setTransferTimeout(25000);
    const auto auth = RecServer::authHeaders().trimmed();
    const int colon = auth.indexOf(':');
    if (colon>0) req.setRawHeader(auth.left(colon),auth.mid(colon+1).trimmed());
    auto reply = manager->get(req);
    reply->setReadBufferSize(512*1024);
    auto pump = [socket,reply] {
        if (socket->state()!=QAbstractSocket::ConnectedState || socket->bytesToWrite()>512*1024) return;
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (!status && !reply->isFinished()) return;
        if (status!=200) {
            send(socket,status>=400 && status<=599 ? status : 503,"text/plain","archive unavailable");
            return;
        }
        if (!socket->property("archiveHeaders").toBool()) {
            socket->setProperty("archiveHeaders",true);
            socket->write("HTTP/1.1 200 OK\r\nContent-Type: video/x-matroska\r\n"
                          "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n");
        }
        const auto data = reply->read(512*1024);
        if (!data.isEmpty()) {
            socket->write(QByteArray::number(data.size(),16)+"\r\n");
            socket->write(data);
            socket->write("\r\n");
        }
        if (reply->isFinished() && !reply->bytesAvailable()) {
            if (reply->error()==QNetworkReply::NoError) socket->write("0\r\n\r\n");
            socket->disconnectFromHost();
        }
    };
    QObject::connect(reply,&QIODevice::readyRead,socket,pump);
    QObject::connect(reply,&QNetworkReply::finished,socket,pump);
    QObject::connect(socket,&QIODevice::bytesWritten,reply,[pump](qint64) { pump(); });
}

// Отдача одного видеопотока в сокет (поток интерфейса). Живёт, пока открыт сокет.
// ws — по WebSocket (у браузера нет ограничения «6 соединений на сервер», как у HTTP/1.1)
class MuxStream : public QObject {
public:
    MuxStream(QTcpSocket *s, std::shared_ptr<StreamDecoder> dec, bool ws, bool native)
        : QObject(s), sock_(s), dec_(std::move(dec)), state_(std::make_shared<MuxState>()), ws_(ws)
    {
        auto st = state_;
        st->native = native;
        sinkId_ = dec_->addSink([st](const AVFormatContext *fmt, const AVPacket *pkt, int vidx, int aidx, int sess) {
            st->onPacket(fmt, pkt, vidx, aidx, sess);
        });
        timer_.setInterval(20);
        connect(&timer_, &QTimer::timeout, this, &MuxStream::pump);
        timer_.start();
        startMs_ = QDateTime::currentMSecsSinceEpoch();
        connect(s, &QTcpSocket::disconnected, this, &MuxStream::shutdown);
    }
    ~MuxStream() override { shutdown(); }

private:
    void shutdown()
    {
        if (!dec_)
            return;
        timer_.stop();
        dec_->removeSink(sinkId_); // после этого поток приёма state_ не трогает
        dec_.reset();
        if (sock_ && sock_->state() == QAbstractSocket::ConnectedState)
            sock_->disconnectFromHost();
    }

    void pump()
    {
        if (!sock_ || sock_->state() != QAbstractSocket::ConnectedState) {
            shutdown();
            return;
        }
        QByteArray data, codec;
        bool ended;
        QString reason;
        {
            std::lock_guard<std::mutex> lk(state_->m);
            data.swap(state_->out);
            codec = state_->codec.toLatin1();
            ended = state_->ended;
            reason = state_->endReason;
        }
        if (!headersSent_) {
            if (codec.isEmpty()) {
                if (ended || QDateTime::currentMSecsSinceEpoch() - startMs_ > 25000) {
                    // Нет видео / кодек не для браузера — ответ ошибкой, браузер покажет кадры JPEG
                    const bool codecErr = ended && reason == "codec";
                    if (ws_) {
                        sock_->write(wsFrame(1, QJsonDocument(QJsonObject{{"error", codecErr ? "codec" : "novideo"}}).toJson(QJsonDocument::Compact)));
                        sock_->write(wsFrame(8, {}));
                    } else {
                        send(sock_, codecErr ? 415 : 503, "text/plain", "no video");
                    }
                    shutdown();
                }
                return;
            }
            if (ws_) {
                sock_->write(wsFrame(1, QJsonDocument(QJsonObject{{"codec", QString::fromLatin1(codec)}}).toJson(QJsonDocument::Compact)));
                headersSent_ = true;
            }
        }
        if (ws_) {
            if (!data.isEmpty())
                sock_->write(wsFrame(2, data));
            if (sock_->bytesToWrite() > kMaxStreamBuffer)
                ended = true;
            if (ended) {
                sock_->write(wsFrame(8, {}));
                shutdown();
            }
            return;
        }
        if (!headersSent_) {
            QByteArray h = QByteArray("HTTP/1.1 200 OK\r\nContent-Type: ") +
                           (state_->native ? "video/x-matroska" : "video/mp4") + "\r\nX-Codec: " + codec +
                           "\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n" + commonHeaders() + "\r\n";
            sock_->write(h);
            headersSent_ = true;
        }
        if (!data.isEmpty()) {
            sock_->write(QByteArray::number(data.size(), 16) + "\r\n");
            sock_->write(data);
            sock_->write("\r\n");
        }
        if (sock_->bytesToWrite() > kMaxStreamBuffer)
            ended = true; // сеть до браузера не успевает
        if (ended) {
            sock_->write("0\r\n\r\n");
            shutdown();
        }
    }

    QPointer<QTcpSocket> sock_;
    std::shared_ptr<StreamDecoder> dec_;
    std::shared_ptr<MuxState> state_;
    int sinkId_ = 0;
    QTimer timer_;
    bool headersSent_ = false;
    qint64 startMs_ = 0;
    bool ws_ = false;
};

// Звук в браузер (живое видео): PCM 16 бит моно StreamDecoder::kPcmRate Гц кусками по WebSocket.
// Первое сообщение — текст {"rate":16000}; звука нет — {"error":"noaudio"}. Браузер играет через Web Audio.
class AudioWs : public QObject {
public:
    AudioWs(QTcpSocket *s, std::shared_ptr<StreamDecoder> dec) : QObject(s), sock_(s), dec_(std::move(dec)), st_(std::make_shared<St>())
    {
        auto st = st_;
        sinkId_ = dec_->addPcmSink([st](const int16_t *x, int n) {
            std::lock_guard<std::mutex> lk(st->m);
            st->buf.append(reinterpret_cast<const char *>(x), n * 2);
            const int maxBytes = StreamDecoder::kPcmRate * 2 * 2; // больше 2 с не копим (сеть до браузера не успевает)
            if (st->buf.size() > maxBytes)
                st->buf.remove(0, st->buf.size() - maxBytes);
        });
        timer_.setInterval(40);
        connect(&timer_, &QTimer::timeout, this, &AudioWs::pump);
        timer_.start();
        startMs_ = QDateTime::currentMSecsSinceEpoch();
        connect(s, &QTcpSocket::disconnected, this, &AudioWs::shutdown);
    }
    ~AudioWs() override { shutdown(); }

private:
    struct St {
        std::mutex m;
        QByteArray buf;
    };
    void shutdown()
    {
        if (!dec_)
            return;
        timer_.stop();
        dec_->removePcmSink(sinkId_);
        dec_.reset();
        if (sock_ && sock_->state() == QAbstractSocket::ConnectedState)
            sock_->disconnectFromHost();
    }
    void pump()
    {
        if (!sock_ || sock_->state() != QAbstractSocket::ConnectedState) {
            shutdown();
            return;
        }
        QByteArray data;
        {
            std::lock_guard<std::mutex> lk(st_->m);
            data.swap(st_->buf);
        }
        const qint64 age = QDateTime::currentMSecsSinceEpoch() - startMs_;
        if (data.isEmpty()) {
            // Видео идёт, а звуковой дорожки нет (пока звук MJPEG-камеры ищется — ждём, но не дольше 45 с)
            const bool noAudio = !sent_ && ((age > 6000 && dec_->state() == StreamDecoder::State::Playing && !dec_->hasAudio() && !dec_->audioSearching()) ||
                                            age > 45000);
            if (noAudio || (sent_ && QDateTime::currentMSecsSinceEpoch() - lastMs_ > 20000)) {
                if (!sent_)
                    sock_->write(wsFrame(1, QJsonDocument(QJsonObject{{"error", "noaudio"}}).toJson(QJsonDocument::Compact)));
                sock_->write(wsFrame(8, {}));
                shutdown();
            }
            return;
        }
        if (!sent_) {
            sock_->write(wsFrame(1, QJsonDocument(QJsonObject{{"rate", StreamDecoder::kPcmRate}}).toJson(QJsonDocument::Compact)));
            sent_ = true;
        }
        lastMs_ = QDateTime::currentMSecsSinceEpoch();
        if (sock_->bytesToWrite() < StreamDecoder::kPcmRate * 2 * 2) // сеть не успевает — лучше пропуск, чем отставание
            sock_->write(wsFrame(2, data));
    }

    QPointer<QTcpSocket> sock_;
    std::shared_ptr<StreamDecoder> dec_;
    std::shared_ptr<St> st_;
    int sinkId_ = 0;
    QTimer timer_;
    qint64 startMs_ = 0, lastMs_ = 0;
    bool sent_ = false;
};

QByteArray mimeFor(const QString &path)
{
    if (path.endsWith(".html"))
        return "text/html; charset=utf-8";
    if (path.endsWith(".js"))
        return "application/javascript; charset=utf-8";
    if (path.endsWith(".css"))
        return "text/css; charset=utf-8";
    if (path.endsWith(".png"))
        return "image/png";
    if (path.endsWith(".svg"))
        return "image/svg+xml";
    if (path.endsWith(".json") || path.endsWith(".webmanifest"))
        return "application/manifest+json";
    return "application/octet-stream";
}

QString kindName(RecordSegment::Kind k)
{
    switch (k) {
    case RecordSegment::Motion: return "motion";
    case RecordSegment::Alarm: return "alarm";
    case RecordSegment::Manual: return "manual";
    default: return "continuous";
    }
}

} // namespace

// ================= WebServer =================

WebServer::WebServer(DeviceStore *store, QObject *parent) : QObject(parent), store_(store)
{
    housekeeping_.setInterval(300);
    connect(&housekeeping_, &QTimer::timeout, this, [this] {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        // PTZ: браузер перестал подтверждать движение (закрыли вкладку, пропала связь) — стоп
        for (auto it = ptzUntil_.begin(); it != ptzUntil_.end();) {
            if (now > it.value()) {
                if (PtzClient *c = ptz_.value(it.key())) {
                    c->stop();
                    if (c->hasFocus()) c->focus(0,1);
                }
                it = ptzUntil_.erase(it);
            } else {
                ++it;
            }
        }
        if (server_) {
            for (auto *socket : server_->findChildren<QTcpSocket *>()) {
                const auto token = socket->property("viewSession").toString();
                if (token.isEmpty()) continue;
                const auto it = sessions_.constFind(token);
                const auto u = it==sessions_.cend() ? nullptr : store_->user(it->user);
                const auto cam = socket->property("viewCamera").toString();
                const auto right = socket->property("viewArchive").toBool() ? DeviceStore::Right::Archive : DeviceStore::Right::Live;
                if (!u || it->expiresMs<now || u->role!=it->role || u->hash!=it->passwordHash ||
                    !store_->canSee(u->name,cam,right))
                    socket->abort();
            }
        }
        // Кадры JPEG: камеру давно не спрашивали — отпустить поток
        for (auto it = frames_.begin(); it != frames_.end();)
            it = now - it->lastMs > 15000 ? frames_.erase(it) : std::next(it);
        for (auto it = sessions_.begin(); it != sessions_.end();)
            it = now > it->expiresMs ? sessions_.erase(it) : std::next(it);
    });
}

WebServer::~WebServer() { stop(); }

bool WebServer::enabledSetting() { return QSettings().value("web/enabled", false).toBool(); }
quint16 WebServer::portSetting() { return quint16(QSettings().value("web/port", 8088).toUInt()); }
void WebServer::saveSettings(bool enabled, quint16 port)
{
    QSettings s;
    s.setValue("web/enabled", enabled);
    s.setValue("web/port", port);
}

bool WebServer::isRunning() const { return server_ && server_->isListening(); }

bool WebServer::start(quint16 port, QString *error)
{
    stop();
    const bool https = TlsServer::httpsSetting();
    server_ = new QTcpServer(this);
    // HTTPS: сам сервер слушает только этот компьютер, снаружи — TLS-прослойка на заданном порту
    if (!server_->listen(https ? QHostAddress(QHostAddress::LocalHost) : QHostAddress(QHostAddress::Any), https ? 0 : port)) {
        if (error)
            *error = server_->errorString();
        delete server_;
        server_ = nullptr;
        return false;
    }
    if (https) {
        tls_ = new TlsServer(this);
        if (!tls_->start(port, server_->serverPort(), error)) {
            delete tls_;
            tls_ = nullptr;
            delete server_;
            server_ = nullptr;
            return false;
        }
    }
    port_ = port;
    connect(server_, &QTcpServer::newConnection, this, &WebServer::onConnection);
    housekeeping_.start();
    StreamLog::write(QString("Сервер DNO.CAM: запущен на порту %1 (%2)").arg(port).arg(https ? "HTTPS" : "HTTP"));
    return true;
}

QByteArray WebServer::cookieFlags() const
{
    return tls_ ? "; Path=/; HttpOnly; SameSite=Strict; Secure" : "; Path=/; HttpOnly; SameSite=Strict";
}

void WebServer::stop()
{
    if (!server_)
        return;
    server_->close();
    delete server_;
    server_ = nullptr;
    delete tls_;
    tls_ = nullptr;
    housekeeping_.stop();
    for (auto &c : ptz_)
        if (c)
            c->stop();
    frames_.clear();
    StreamLog::write("Сервер DNO.CAM: остановлен");
}

QStringList WebServer::localUrls(quint16 port)
{
    QStringList out;
    for (const QHostAddress &a : QNetworkInterface::allAddresses())
        if (a.protocol() == QAbstractSocket::IPv4Protocol && !a.isLoopback() && !a.toString().startsWith("169.254."))
            out << QString("%1://%2:%3/").arg(TlsServer::httpsSetting() ? "https" : "http").arg(a.toString()).arg(port);
    return out;
}

void WebServer::onConnection()
{
    while (QTcpSocket *s = server_->nextPendingConnection()) {
        connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
        auto buf = std::make_shared<QByteArray>();
        auto handled = std::make_shared<bool>(false);
        // Защита от «висящих» соединений без запроса
        QTimer::singleShot(15000, s, [s, handled] {
            if (!*handled)
                s->abort();
        });
        connect(s, &QTcpSocket::readyRead, this, [this, s, buf, handled] {
            if (*handled) {
                s->readAll();
                return;
            }
            buf->append(s->readAll());
            const int he = buf->indexOf("\r\n\r\n");
            if (he < 0) {
                if (buf->size() > kMaxHeader) {
                    *handled = true;
                    send(s, 413, "text/plain", "header too large");
                }
                return;
            }
            Request r;
            const QList<QByteArray> lines = buf->left(he).split('\n');
            const QList<QByteArray> rl = lines.value(0).trimmed().split(' ');
            if (rl.size() < 2) {
                *handled = true;
                send(s, 400, "text/plain", "bad request");
                return;
            }
            r.method = rl[0];
            const QUrl url = QUrl::fromEncoded(rl[1]);
            r.path = url.path();
            r.query = QUrlQuery(url);
            for (int i = 1; i < lines.size(); ++i) {
                const int c = lines[i].indexOf(':');
                if (c > 0)
                    r.headers.insert(lines[i].left(c).trimmed().toLower(), lines[i].mid(c + 1).trimmed());
            }
            const int len = r.headers.value("content-length").toInt();
            if (len > kMaxBody) {
                *handled = true;
                send(s, 413, "text/plain", "body too large");
                return;
            }
            if (buf->size() < he + 4 + len)
                return; // ждём тело
            r.body = buf->mid(he + 4, len);
            r.peer = s->peerAddress().toString();
            if (tls_) { // через TLS-прослойку — настоящий адрес браузера
                const QString real = tls_->realPeer(s->peerPort());
                if (!real.isEmpty())
                    r.peer = real;
            }
            *handled = true;
            buf->clear();
            handle(s, r);
        });
    }
}

const WebServer::Session *WebServer::session(const Request &r)
{
    const QByteArray cookies = r.headers.value("cookie");
    for (const QByteArray &part : cookies.split(';')) {
        const QByteArray kv = part.trimmed();
        if (!kv.startsWith(QByteArray(kCookie) + "="))
            continue;
        const QString tok = QString::fromLatin1(kv.mid(int(strlen(kCookie)) + 1));
        auto it = sessions_.find(tok);
        if (it == sessions_.end())
            return nullptr;
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (now > it->expiresMs) {
            sessions_.erase(it);
            return nullptr;
        }
        // пользователя могли удалить или сменить роль в программе
        bool found = false;
        for (const auto &u : store_->users())
            if (u.name == it->user && u.hash == it->passwordHash && u.role == it->role) {
                found = true;
            }
        if (!found || !store_->hasUsers()) {
            sessions_.erase(it);
            return nullptr;
        }
        it->expiresMs = now + kSessionMs;
        return &it.value();
    }
    return nullptr;
}

void WebServer::handle(QTcpSocket *s, const Request &r)
{
    const QString &p = r.path;
    if (!p.startsWith("/api/")) {
        if (r.method != "GET") {
            send(s, 405, "text/plain", "method not allowed");
            return;
        }
        staticFile(s, p == "/" ? QStringLiteral("/index.html") : p);
        return;
    }
    // Изменяющие запросы — только JSON (браузер не отправит такой запрос с чужого сайта без разрешения)
    if (r.method == "POST" && !r.headers.value("content-type").startsWith("application/json")) {
        sendError(s, 400, "JSON required");
        return;
    }
    if (p == "/api/login" && r.method == "POST") {
        apiLogin(s, r);
        return;
    }
    if (!store_->hasUsers()) {
        sendError(s, 503, tr("В программе нет пользователей: добавьте их в Настройки → «Пользователи и доступ»"));
        return;
    }
    const Session *ses = session(r);
    if (!ses) {
        sendError(s, 401, tr("Нужен вход"));
        return;
    }
    // Доступ к камерам (Настройки → «Пользователи и доступ» → «Камеры…»): чужой канал — 403 для любого запроса
    const QString user = ses->user;
    const auto source = r.query.queryItemValue("src");
    if (ses->recorderOnly && (p.startsWith("/api/archive/") || p == "/api/ws/archive") &&
        source != "server" && source != "device") {
        sendError(s, 400, tr("Выберите источник архива"));
        return;
    }
    QString cam = r.query.queryItemValue("cam", QUrl::FullyDecoded);
    if (r.method == "POST" && p.startsWith("/api/ptz/"))
        cam = QJsonDocument::fromJson(r.body).object().value("cam").toString();
    if (!cam.isEmpty()) {
        const bool arch = p.startsWith("/api/archive/") || p == "/api/ws/archive";
        if (!store_->canSee(user, cam, arch ? DeviceStore::Right::Archive : DeviceStore::Right::Live)) {
            sendError(s, 403, arch ? tr("Нет доступа к архиву этой камеры") : tr("Нет доступа к этой камере"));
            return;
        }
    }
    if (!cam.isEmpty() && (p=="/api/live" || p=="/api/archive/play" || p.startsWith("/api/ws/"))) {
        for (auto it=sessions_.cbegin(); it!=sessions_.cend(); ++it) {
            if (&it.value()!=ses) continue;
            s->setProperty("viewSession",it.key());
            s->setProperty("viewCamera",cam);
            s->setProperty("viewArchive",p.startsWith("/api/archive/") || p=="/api/ws/archive");
            break;
        }
    }
    if (p == "/api/admin/settings" || p == "/api/admin/devices" || p == "/api/admin/users" ||
        p == "/api/admin/disks") {
        if (!isHttps() || !ses->recorderOnly || !Auth::isAdmin(ses->role)) {
            sendError(s, 403, tr("Настройки сервера доступны только администратору через HTTPS"));
            return;
        }
        if (p == "/api/admin/disks") {
            if (r.method != "GET") return sendError(s,405,tr("Диски записи доступны только для просмотра"));
            adminDisks(s);
        } else if (p == "/api/admin/devices") adminDevices(s,r);
        else if (p == "/api/admin/users") adminUsers(s,r,user);
        else adminSettings(s,r,user);
    } else if (p == "/api/state") {
        sendJson(s, 200, QJsonObject{{"user", ses->user}, {"role", ses->role}, {"roleTitle", Auth::roleTitle(ses->role)}});
    } else if (p == "/api/logout" && r.method == "POST") {
        const QByteArray cookies = r.headers.value("cookie");
        for (const QByteArray &part : cookies.split(';'))
            if (part.trimmed().startsWith(QByteArray(kCookie) + "="))
                sessions_.remove(QString::fromLatin1(part.trimmed().mid(int(strlen(kCookie)) + 1)));
        sendJson(s, 200, QJsonObject{{"ok", true}},
                 QByteArray("Set-Cookie: ") + kCookie + "=; Max-Age=0" + cookieFlags() + "\r\n");
    } else if (p == "/api/tree") {
        apiTree(s, user);
    } else if (p == "/api/archive/bookmark" && r.method == "POST" && ses->recorderOnly) {
        const auto key = "archive/bookmarks/" + QString::fromLatin1(user.toUtf8().toBase64(QByteArray::Base64UrlEncoding)) + "_items";
        QSettings prefs;
        auto list = QJsonDocument::fromJson(prefs.value(key).toByteArray()).array();
        const auto data = QJsonDocument::fromJson(r.body).object();
        auto mark = data["mark"].toObject();
        if (data["remove"].toBool()) {
            int index = -1;
            for (int i=0; i<list.size(); ++i) {
                auto old = list.at(i).toObject();
                if (old["server"].toBool() == (source=="server") && old == mark) { index = i; break; }
            }
            if (index < 0) return sendError(s,409,tr("Закладка изменилась или часть каналов недоступна"));
            list.removeAt(index);
        } else {
            const auto cells = mark["cells"].toArray();
            if (list.size() >= 1000 || cells.size()>256 || mark["comment"].toString().size()>1024 ||
                !QDateTime::fromString(mark["time"].toString(),Qt::ISODateWithMs).isValid())
                return sendError(s,400,tr("Проверьте время, размер и количество закладок"));
            bool valid = false;
            for (auto v : cells) {
                const auto id = v.toString();
                if (id.isEmpty()) continue;
                if (!store_->channel(id,nullptr) || !store_->canSee(user,id,DeviceStore::Right::Archive))
                    return sendError(s,403,tr("Нет доступа к архиву камеры"));
                valid = true;
            }
            if (!valid) return sendError(s,400,tr("Выберите камеру"));
            mark["server"] = source=="server";
            list.prepend(mark);
        }
        prefs.setValue(key,QJsonDocument(list).toJson(QJsonDocument::Compact));
        prefs.sync();
        if (prefs.status()!=QSettings::NoError) return sendError(s,500,tr("Ошибка записи закладок"));
        apiViews(s,user,r.query.queryItemValue("deviceArchive")=="1");
    } else if (p == "/api/views") {
        apiViews(s,user,ses->recorderOnly && r.query.queryItemValue("deviceArchive")=="1");
    } else if (p == "/api/live" || p == "/api/ws/live") {
        apiStream(s, r, false);
    } else if (p == "/api/frame") {
        apiFrame(s, r);
    } else if (p == "/api/ws/audio") {
        apiAudio(s, r);
    } else if (p == "/api/archive/days") {
        auto server = RecServer::instance();
        if (cam.isEmpty() || !store_->channel(cam, nullptr)) {
            sendError(s, 400, tr("Неверный канал"));
        } else if (!server || server->state() != RecServer::State::Online) {
            sendError(s, 503, tr("Служба записи сервера недоступна"));
        } else {
            QPointer<QTcpSocket> socket(s);
            server->days(cam, QDate(1752, 9, 14), QDate::currentDate(), [socket](bool ok, const QVector<QDate> &dates) {
                if (!socket) return;
                if (!ok) return sendError(socket, 503, tr("Не удалось получить календарь записей"));
                QJsonArray days;
                for (auto day : dates) days.append(day.toString(Qt::ISODate));
                sendJson(socket, 200, QJsonObject{{"days", days}});
            });
        }
    } else if (p == "/api/archive/day") {
        apiArchiveDay(s, r);
    } else if (p == "/api/archive/play" || p == "/api/ws/archive") {
        apiStream(s, r, true);
    } else if (p.startsWith("/api/ptz/")) {
        apiPtz(s, r, p.mid(9));
    } else {
        sendError(s, 404, "not found");
    }
}

void WebServer::staticFile(QTcpSocket *s, const QString &path)
{
    if (path.contains("..")) {
        send(s, 400, "text/plain", "bad path");
        return;
    }
    QFile f(path == "/logo.png" ? QStringLiteral(":/app_icon.png") : ":/web" + path);
    if (!f.open(QIODevice::ReadOnly)) {
        send(s, 404, "text/plain", "not found");
        return;
    }
    QByteArray extra;
    if (path.endsWith(".html"))
        extra = "Content-Security-Policy: default-src 'self'; img-src 'self' blob: data:; media-src 'self' blob:; "
                "style-src 'self' 'unsafe-inline'; frame-ancestors 'none'\r\n";
    send(s, 200, mimeFor(path), f.readAll(), extra);
}

void WebServer::apiLogin(QTcpSocket *s, const Request &r)
{
    if (!store_->hasUsers()) {
        sendError(s, 503, tr("В программе нет пользователей: добавьте их в Настройки → «Пользователи и доступ»"));
        return;
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    auto &fail = fails_[r.peer];
    if (fail.second > now) {
        sendError(s, 429, tr("Слишком много неверных попыток. Повторите через %1 мин.").arg((fail.second - now) / 60000 + 1));
        return;
    }
    const QJsonObject o = QJsonDocument::fromJson(r.body).object();
    const QString user = o["user"].toString().trimmed();
    const QString pass = o["password"].toString();
    for (const auto &u : store_->users())
        if (u.name.compare(user, Qt::CaseInsensitive) == 0 && Auth::verify(u, pass)) {
            fails_.remove(r.peer);
            const QString tok = randomToken();
            sessions_.insert(tok, Session{u.name, u.role, now + kSessionMs, o["recorderOnly"].toBool(), u.hash});
            StreamLog::write(QString("Сервер DNO.CAM: вход %1 с %2").arg(u.name, r.peer));
            sendJson(s, 200, QJsonObject{{"user", u.name}, {"role", u.role}, {"roleTitle", Auth::roleTitle(u.role)}},
                     QByteArray("Set-Cookie: ") + kCookie + "=" + tok.toLatin1() + "; Max-Age=604800" + cookieFlags() +
                         "\r\n");
            return;
        }
    if (++fail.first >= kMaxFails) {
        fail.first = 0;
        fail.second = now + kBlockMs;
        StreamLog::write(QString("Сервер DNO.CAM: %1 — неверный пароль %2 раз, вход заблокирован на 5 мин").arg(r.peer).arg(kMaxFails));
    }
    sendError(s, 401, tr("Неверное имя пользователя или пароль"));
}

void WebServer::apiTree(QTcpSocket *s, const QString &user)
{
    QJsonArray groups, devices;
    QSet<QString> usedGroups; // группы, в которых есть доступные пользователю устройства (с родителями)
    QVector<DeviceInfo> devs = store_->devices();
    std::sort(devs.begin(), devs.end(), [](const DeviceInfo &a, const DeviceInfo &b) { return a.name.localeAwareCompare(b.name) < 0; });
    for (const auto &d : devs) {
        QJsonArray chans;
        for (int i = 0; i < d.channels; ++i) {
            const int ch = d.firstChannel + i;
            const QString id = channelId(d.id, ch);
            const bool live = store_->canSee(user, id, DeviceStore::Right::Live);
            const bool arch = store_->canSee(user, id, DeviceStore::Right::Archive);
            if (!live && !arch)
                continue;
            CameraInfo cam;
            store_->channel(id, &cam);
            const QString title = channelTitle(d, ch);
            chans.append(QJsonObject{{"id", id},
                                     {"ch", ch},
                                     {"name", cam.name},
                                     {"title", title},
                                     {"label", title.isEmpty() ? tr("Канал %1").arg(ch) : QString("%1. %2").arg(ch).arg(title)},
                                     {"sub", !cam.subUrl.isEmpty()},
                                     {"ptz", PtzClient::known(id)},
                                     {"srv", RecServer::instance() && RecServer::instance()->records(id)},
                                     {"recording", RecServer::recordingNow(id)},
                                     {"live", live},
                                     {"arch", arch},
                                     {"deviceArchive", arch && Archive::supported(d,Archive::Source::Device)},
                                     {"deviceCalendarRange", arch && Archive::supportsCalendarRange(d)}});
        }
        if (chans.isEmpty() && d.channels > 0)
            continue; // ни одного доступного канала — устройство не показываем
        for (QString g = d.groupId; !g.isEmpty() && !usedGroups.contains(g);) {
            usedGroups.insert(g);
            const GroupInfo *gi = store_->group(g);
            g = gi ? gi->parentId : QString();
        }
        const auto on = store_->online(d.id);
        devices.append(QJsonObject{{"id", d.id},
                                   {"name", d.name},
                                   {"group", d.groupId},
                                   {"first", d.firstChannel}, {"count", d.channels},
                                   {"type", d.type},
                                   {"online", on == DeviceStore::Online::Online ? 1 : on == DeviceStore::Online::Offline ? 0 : -1},
                                   {"archive", Archive::supported(d, Archive::Source::Device)},
                                   {"channels", chans}});
    }
    for (const auto &g : store_->groups())
        if (usedGroups.contains(g.id))
            groups.append(QJsonObject{{"id", g.id}, {"name", g.name}, {"parent", g.parentId}});
    sendJson(s, 200, QJsonObject{{"groups", groups}, {"devices", devices},
                                 {"server", RecServer::instance() && RecServer::instance()->state() == RecServer::State::Online},
                                 {"recorder", RecServer::available()}, {"deviceArchive", true}});
}

void WebServer::apiViews(QTcpSocket *s, const QString &user,bool deviceBookmarks)
{
    QJsonArray views, layouts;
    for (const auto &v : store_->views()) {
        QJsonArray cells, streams;
        for (const auto &c : v.cells)
            cells.append(c.isEmpty() || store_->canSee(user, c, DeviceStore::Right::Live) ? c : QString()); // нет права на видео — пустая плитка
        for (int m : v.streams)
            streams.append(m);
        views.append(QJsonObject{{"id", v.id}, {"name", v.name}, {"layout", v.layout}, {"cells", cells}, {"streams", streams}});
    }
    for (const auto &t : LayoutTemplate::presets()) {
        QJsonArray cells;
        for (const QRect &r : t.cells)
            cells.append(QJsonArray{r.x(), r.y(), r.width(), r.height()});
        layouts.append(QJsonObject{{"name", t.name}, {"cols", t.cols}, {"rows", t.rows}, {"cells", cells}});
    }
    QSettings settings;
    QJsonArray bookmarks;
    const auto key = "archive/bookmarks/" + QString::fromLatin1(user.toUtf8().toBase64(QByteArray::Base64UrlEncoding)) + "_items";
    for (auto item : QJsonDocument::fromJson(settings.value(key).toByteArray()).array()) {
        auto mark = item.toObject();
        if (!deviceBookmarks && !mark["server"].toBool()) continue;
        QJsonArray cells;
        bool allowed = false;
        for (auto value : mark["cells"].toArray()) {
            const auto id = value.toString();
            const bool ok = !id.isEmpty() && store_->channel(id, nullptr) && store_->canSee(user, id, DeviceStore::Right::Archive);
            cells.append(ok ? id : QString());
            allowed |= ok;
        }
        if (allowed) {
            mark["cells"] = cells;
            bookmarks.append(mark);
        }
    }
    sendJson(s, 200, QJsonObject{{"views", views}, {"current", store_->currentViewId()}, {"layouts", layouts},
                                 {"bookmarks", bookmarks}, {"threshold", store_->mainStreamThreshold()},
                                 {"autoLock", store_->autoLockMinutes()},
                                 {"showInfo", settings.value("grid/showInfo", false).toBool()},
                                 {"stretch", settings.value("grid/stretch", true).toBool()}});
}

namespace {
// Переход на WebSocket: только со своей страницы (защита от подключения с чужого сайта)
bool wsUpgrade(QTcpSocket *s, const WebServer::Request &r)
{
    const QByteArray key = r.headers.value("sec-websocket-key");
    if (r.headers.value("upgrade").toLower() != "websocket" || key.isEmpty()) {
        sendError(s, 400, "websocket required");
        return false;
    }
    const QByteArray origin = r.headers.value("origin");
    if (!origin.isEmpty() && QUrl(QString::fromLatin1(origin)).authority() != QString::fromLatin1(r.headers.value("host"))) {
        sendError(s, 403, "origin");
        return false;
    }
    const QByteArray accept =
        QCryptographicHash::hash(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11", QCryptographicHash::Sha1).toBase64();
    s->write("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " +
             accept + "\r\n\r\n");
    return true;
}
} // namespace

void WebServer::apiAudio(QTcpSocket *s, const Request &r)
{
    const QString camId = r.query.queryItemValue("cam", QUrl::FullyDecoded);
    CameraInfo cam;
    if (!store_->channel(camId, &cam)) {
        sendError(s, 404, tr("Камера не найдена"));
        return;
    }
    const QString q = r.query.queryItemValue("q", QUrl::FullyDecoded);
    const QString url = buildStreamUrl(cam, q != "sub");
    if (url.isEmpty()) {
        sendError(s, 404, tr("Нет адреса потока"));
        return;
    }
    if (!wsUpgrade(s, r))
        return;
    // Тот же декодер, что у видео этой плитки (одно подключение к камере)
    auto dec = StreamManager::instance().acquire(url, cam.tcp, q == "sub", false, false);
    new AudioWs(s, std::move(dec));
}

void WebServer::apiStream(QTcpSocket *s, const Request &r, bool archive)
{
    const QString camId = r.query.queryItemValue("cam", QUrl::FullyDecoded);
    CameraInfo cam;
    QString devId;
    int ch = 0;
    if (!store_->channel(camId, &cam) || !parseChannelId(camId, &devId, &ch)) {
        sendError(s, 404, tr("Камера не найдена"));
        return;
    }
    QString url;
    if (archive) {
        const DeviceInfo *d = store_->device(devId);
        const QDateTime from = QDateTime::fromString(r.query.queryItemValue("from", QUrl::FullyDecoded), Qt::ISODate);
        const Archive::Source src = r.query.queryItemValue("src") == "server" ? Archive::Source::Server : Archive::Source::Device;
        if (src == Archive::Source::Server && (!RecServer::instance() || RecServer::instance()->state() != RecServer::State::Online)) {
            sendError(s, 503, tr("Служба записи сервера недоступна"));
            return;
        }
        if (!d || !from.isValid() || !Archive::supported(*d, src)) {
            sendError(s, 400, tr("Архив недоступен"));
            return;
        }
        QDateTime to = from.date().endOfDay();
        if (from.secsTo(to) < 600)
            to = from.addSecs(3600);
        if ((src == Archive::Source::Server || r.query.queryItemValue("native")=="1") && r.query.hasQueryItem("to")) {
            to = QDateTime::fromString(r.query.queryItemValue("to",QUrl::FullyDecoded),Qt::ISODate);
            if (!to.isValid() || to <= from) return sendError(s,400,tr("Неверный конец периода"));
        }
        url = Archive::playbackUrl(*d, ch, from, to, src);
        if (!url.isEmpty() && src==Archive::Source::Server && r.path=="/api/archive/play" &&
            r.query.queryItemValue("native")=="1" && r.query.queryItemValue("export")=="1") {
            relayArchive(s,url);
            return;
        }
    } else {
        url = buildStreamUrl(cam, r.query.queryItemValue("q", QUrl::FullyDecoded) != "sub");
    }
    if (url.isEmpty()) {
        sendError(s, 404, tr("Нет адреса потока"));
        return;
    }
    const bool ws = r.path.startsWith("/api/ws/");
    if (ws && !wsUpgrade(s, r))
        return;
    const int rate = archive && !ws && r.query.queryItemValue("native") == "1"
        ? qBound(1,r.query.queryItemValue("speed").toInt(),int(StreamDecoder::MaxPlaybackSpeed)) : 1;
    auto dec = StreamManager::instance().acquire(url, cam.tcp, r.query.queryItemValue("q", QUrl::FullyDecoded) == "sub", false, archive,rate);
    new MuxStream(s, std::move(dec), ws, !ws && r.query.queryItemValue("native") == "1");
}

// Кадр JPEG (браузер не умеет кодек камеры — показываем картинки несколько раз в секунду)
void WebServer::apiFrame(QTcpSocket *s, const Request &r)
{
    const QString camId = r.query.queryItemValue("cam", QUrl::FullyDecoded);
    const bool sub = r.query.queryItemValue("q", QUrl::FullyDecoded) != "main";
    CameraInfo cam;
    if (!store_->channel(camId, &cam)) {
        sendError(s, 404, tr("Камера не найдена"));
        return;
    }
    const QString key = camId + (sub ? "|s" : "|m");
    FrameHold &h = frames_[key];
    if (!h.dec)
        h.dec = StreamManager::instance().acquire(buildStreamUrl(cam, !sub), cam.tcp, sub, true);
    h.lastMs = QDateTime::currentMSecsSinceEpoch();
    uint64_t seq = 0;
    FramePtr f = h.dec->latestCpu(&seq); // кадр может быть в видеопамяти (zero-copy плиток)
    if (!f || f->width <= 0) {
        send(s, 503, "text/plain", "no frame");
        return;
    }
    // В RGB с уменьшением до 1280 по ширине
    const int w = std::min(f->width, 1280);
    const int hgt = std::max(2, f->height * w / f->width);
    SwsContext *sws = sws_getContext(f->width, f->height, AVPixelFormat(f->format), w, hgt, AV_PIX_FMT_RGB24,
                                     SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws) {
        send(s, 503, "text/plain", "no frame");
        return;
    }
    QImage img(w, hgt, QImage::Format_RGB888);
    uint8_t *dst[4] = {img.bits(), nullptr, nullptr, nullptr};
    int dstStride[4] = {int(img.bytesPerLine()), 0, 0, 0};
    sws_scale(sws, f->data, f->linesize, 0, f->height, dst, dstStride);
    sws_freeContext(sws);
    QByteArray jpg;
    QBuffer b(&jpg);
    b.open(QIODevice::WriteOnly);
    img.save(&b, "JPEG", 70);
    send(s, 200, "image/jpeg", jpg);
}

void WebServer::apiArchiveDay(QTcpSocket *s, const Request &r)
{
    const QString camId = r.query.queryItemValue("cam", QUrl::FullyDecoded);
    const QDate day = QDate::fromString(r.query.queryItemValue("date", QUrl::FullyDecoded), Qt::ISODate);
    QString devId;
    int ch = 0;
    const DeviceInfo *d = parseChannelId(camId, &devId, &ch) ? store_->device(devId) : nullptr;
    if (!d || !day.isValid()) {
        sendError(s, 400, tr("Неверный запрос"));
        return;
    }
    const Archive::Source src = r.query.queryItemValue("src") == "server" ? Archive::Source::Server : Archive::Source::Device;
    if (src == Archive::Source::Server && (!RecServer::instance() || RecServer::instance()->state() != RecServer::State::Online)) {
        sendError(s, 503, tr("Служба записи сервера недоступна"));
        return;
    }
    if (!Archive::supported(*d, src)) {
        sendError(s, 400, tr("Архив для этого устройства не поддерживается"));
        return;
    }
    const bool calendar = src==Archive::Source::Device && r.query.queryItemValue("calendar")=="1";
    const auto end = QDate::fromString(r.query.queryItemValue("end"),Qt::ISODate);
    if (calendar && (!end.isValid() || end<day || day.daysTo(end)>30 || end>QDate::currentDate() ||
        (end!=day && !Archive::supportsCalendarRange(*d))))
        return sendError(s,400,tr("Устройство не поддерживает поиск за этот период"));
    auto *search = new RecordSearch(this);
    QPointer<QTcpSocket> sock(s);
    connect(search, &RecordSearch::finished, this,
            [search, sock, day, end, calendar](const QVector<RecordSegment> &segs, const QString &err) {
                search->deleteLater();
                if (!sock)
                    return;
                if (calendar) {
                    QSet<QDate> found;
                    for (const auto &seg : segs)
                        for (auto date=qMax(day,seg.start.date()); date<=end && QDateTime(date,QTime(0,0))<seg.end;
                             date=date.addDays(1)) found.insert(date);
                    QJsonArray dates;
                    for (auto date : found) dates.append(date.toString(Qt::ISODate));
                    sendJson(sock,200,QJsonObject{{"days",dates},{"error",err}});
                    return;
                }
                QJsonArray arr;
                const QDateTime dayStart(day, QTime(0, 0));
                for (const auto &g : segs)
                    arr.append(QJsonObject{{"s", dayStart.secsTo(g.start)}, {"e", dayStart.secsTo(g.end)}, {"k", kindName(g.kind)}});
                sendJson(sock, 200, QJsonObject{{"segments", arr}, {"error", err}, {"warning", search->warning()}});
            });
    connect(s, &QTcpSocket::disconnected, search, [search] {
        search->cancel();
        search->deleteLater();
    });
    search->start(*d,ch,day,src,calendar,calendar ? end : QDate());
}

PtzClient *WebServer::ptzFor(const QString &camId)
{
    if (PtzClient *c = ptz_.value(camId))
        return c;
    QString devId;
    int ch = 0;
    const DeviceInfo *d = parseChannelId(camId, &devId, &ch) ? store_->device(devId) : nullptr;
    if (!d)
        return nullptr;
    auto *c = new PtzClient(*d, ch, this);
    ptz_.insert(camId, c);
    return c;
}

void WebServer::apiPtz(QTcpSocket *s, const Request &r, const QString &what)
{
    const QJsonObject o = QJsonDocument::fromJson(r.body).object();
    const QString camId = r.method == "GET" ? r.query.queryItemValue("cam", QUrl::FullyDecoded) : o["cam"].toString();
    PtzClient *c = ptzFor(camId);
    if (!c) {
        sendError(s, 404, tr("Камера не найдена"));
        return;
    }
    auto presets = [c] {
        QJsonArray a;
        for (const auto &p : c->presets())
            a.append(QJsonObject{{"token", p.token}, {"name", p.name}});
        return a;
    };
    if (what == "info") {
        QPointer<QTcpSocket> sock(s);
        if (c->property("probed").toBool()) {
            sendJson(s, 200, QJsonObject{{"ok", c->kind() != PtzClient::Kind::None}, {"message", c->property("msg").toString()},
                                         {"kind", int(c->kind())}, {"focus", c->hasFocus()}, {"presets", presets()}});
            return;
        }
        auto conn = std::make_shared<QMetaObject::Connection>();
        *conn = connect(c, &PtzClient::ready, this, [c, sock, conn, presets](bool ok, const QString &msg) {
            QObject::disconnect(*conn);
            c->setProperty("probed", true);
            c->setProperty("msg", msg);
            // пресеты приходят чуть позже — браузер переспросит
            if (sock)
                sendJson(sock, 200, QJsonObject{{"ok", ok}, {"message", msg}, {"kind", int(c->kind())}, {"focus", c->hasFocus()}, {"presets", presets()}});
        });
        if (!c->property("probing").toBool()) {
            c->setProperty("probing", true);
            c->probe();
        }
        return;
    }
    if (r.method != "POST") {
        send(s, 405, "text/plain", "method not allowed");
        return;
    }
    const int speed = std::clamp(o["speed"].toInt(5), 1, 8);
    if (what == "move") {
        const int pan = o["pan"].toInt(), tilt = o["tilt"].toInt(), zoom = o["zoom"].toInt();
        c->move(pan, tilt, zoom, speed);
        if (pan || tilt || zoom)
            ptzUntil_[camId] = QDateTime::currentMSecsSinceEpoch() + 1500;
        else
            ptzUntil_.remove(camId);
    } else if (what == "stop") {
        c->stop();
        if (c->hasFocus()) c->focus(0,1);
        ptzUntil_.remove(camId);
    } else if (what == "focus") {
        c->focus(o["dir"].toInt(), speed);
        if (o["dir"].toInt()) ptzUntil_[camId] = QDateTime::currentMSecsSinceEpoch() + 1500;
        else ptzUntil_.remove(camId);
    } else if (what == "goto") {
        c->gotoPreset(o["token"].toString());
    } else {
        sendError(s, 404, "not found");
        return;
    }
    sendJson(s, 200, QJsonObject{{"ok", true}});
}

// Учётные данные камер и ключи остаются на сервере.
void WebServer::adminSettings(QTcpSocket *s, const Request &r, const QString &user)
{
    QSettings prefs;
    QJsonArray operators, accounts;
    for (const auto &u : store_->users()) {
        accounts.append(QJsonObject{{"name",u.name},{"role",u.role},{"allCams",u.allCams},{"allArch",u.allArch},
            {"cams",QJsonArray::fromStringList(u.cams)},{"arch",QJsonArray::fromStringList(u.arch)}});
        if (u.role != "operator") continue;
        operators.append(QJsonObject{{"name",u.name}, {"allCams",u.allCams}, {"allArch",u.allArch},
            {"cams",QJsonArray::fromStringList(u.cams)}, {"arch",QJsonArray::fromStringList(u.arch)}});
    }
    QJsonObject state{{"threshold",store_->mainStreamThreshold()}, {"autoLock",store_->autoLockMinutes()},
                      {"stretch",prefs.value("grid/stretch",true).toBool()},
                      {"showInfo",prefs.value("grid/showInfo",false).toBool()}, {"operators",operators}, {"users",accounts}};
    auto recorder = RecServer::instance();
    if (recorder && recorder->state() == RecServer::State::Online && recorder->config()["tasks"].isArray()) {
        QJsonArray tasks;
        for (const auto &task : recorder->tasks()) tasks.append(task.toJson());
        state["tasks"] = tasks;
        if (recorder->config()["volumes"].isArray())
            state["volumes"] = recorder->config()["volumes"].toArray();
    }
    const auto revision = QString::fromLatin1(QCryptographicHash::hash(
        QJsonDocument(state).toJson(QJsonDocument::Compact),QCryptographicHash::Sha256).toHex());
    if (r.method == "GET") {
        state["revision"] = revision;
        if (recorder && recorder->state()==RecServer::State::Online) {
            QJsonArray disks;
            for (auto value : recorder->status()["volumes"].toArray()) {
                auto volume = value.toObject();
                QJsonObject row;
                for (auto key : {"path","enabled","state","total","free","reserveGb","error","records","oldest","smart","smartText"})
                    if (volume.contains(key)) row[key]=volume[key];
                disks.append(row);
            }
            state["diskStatus"] = disks;
        }
        sendJson(s,200,state);
        return;
    }
    const auto body = QJsonDocument::fromJson(r.body).object();
    if (r.method != "POST" || !body["operators"].isArray()) {
        sendError(s,400,tr("Неверный формат настроек"));
        return;
    }
    if (body.contains("volumes"))
        return sendError(s,403,tr("Диски записи можно изменить только на главном сервере"));
    if (localSettingsOpen_ || savingTasks_ || body["revision"].toString() != revision) {
        sendError(s,409,tr("Настройки открыты на сервере или уже изменены. Откройте их заново."));
        return;
    }
    const int threshold = body["threshold"].toInt(-1);
    const int idle = body["autoLock"].toInt(-1);
    if (threshold < 120 || threshold > 4320 || idle < 0 || idle > 600 ||
        !body["stretch"].isBool() || !body["showInfo"].isBool()) {
        sendError(s,400,tr("Проверьте параметры просмотра и автоблокировки"));
        return;
    }
    const bool updateTasks = body.contains("tasks");
    QVector<RecordTask> tasks;
    if (updateTasks) {
        if (!state.contains("tasks") || !body["tasks"].isArray()) {
            sendError(s,409,tr("Служба записи недоступна"));
            return;
        }
        QSet<QString> ids;
        for (auto v : body["tasks"].toArray()) {
            const auto t = RecordTask::fromJson(v.toObject());
            if (t.toJson() != v.toObject() || t.id.isEmpty() || ids.contains(t.id) ||
                t.name.trimmed().isEmpty() || t.days < 1 || t.days > 127 || t.fromMin == t.toMin ||
                t.fromMin >= 1440 || t.cameras.isEmpty() || t.keepDays > 36500) {
                sendError(s,400,tr("Проверьте параметры задания записи"));
                return;
            }
            for (const auto &cam : t.cameras) {
                if (!store_->channel(cam,nullptr)) {
                    sendError(s,400,tr("В задании есть недоступная камера. Обновите список камер."));
                    return;
                }
            }
            ids.insert(t.id);
            tasks.append(t);
        }
    }
    auto users = store_->users();
    if (body.contains("users")) {
        const auto proposed = body["users"].toArray();
        if (proposed.isEmpty()) return sendError(s,400,tr("Список пользователей пуст"));
        QVector<DeviceStore::User> result;
        QSet<QString> names;
        bool currentAdmin = false;
        for (auto value : proposed) {
            const auto row = value.toObject();
            const auto name = row["name"].toString();
            const auto role = row["role"].toString();
            const auto key = name.toCaseFolded();
            const auto old = store_->user(name);
            const auto password = row["password"].toString();
            if (name.isEmpty() || name.trimmed()!=name || name.size()>128 || names.contains(key) ||
                (role!="admin" && role!="operator") || !row["allCams"].isBool() || !row["allArch"].isBool() ||
                (!old && !row.contains("password")) || (row.contains("password") &&
                (password.size()<4 || password.size()>1024)))
                return sendError(s,400,tr("Проверьте имена, роли и новые пароли пользователей"));
            if (name==user) currentAdmin = role=="admin";
            names.insert(key);
            DeviceStore::User account;
            if (old) account = *old;
            account.name = name;
            account.role = role;
            account.allCams = row["allCams"].toBool();
            account.allArch = row["allArch"].toBool();
            const auto channels = [&](const char *field,QStringList &out) {
                if (!row[field].isArray()) return false;
                out.clear();
                for (auto id : row[field].toArray()) {
                    auto camera = id.toString();
                    if (camera.isEmpty()) return false;
                    // В существующей учётной записи могли остаться ссылки на удалённые камеры.
                    if (store_->channel(camera,nullptr) && !out.contains(camera)) out.append(camera);
                }
                return true;
            };
            if (!channels("cams",account.cams) || !channels("arch",account.arch))
                return sendError(s,400,tr("Проверьте права на камеры и архив"));
            result.append(account);
        }
        if (!currentAdmin) return sendError(s,400,tr("Нельзя удалить или понизить роль текущего администратора"));
        for (int i=0; i<proposed.size(); ++i) {
            const auto row = proposed.at(i).toObject();
            if (row.contains("password")) Auth::setPassword(result[i],row["password"].toString());
        }
        users = result;
    }
    QSet<QString> changed;
    for (auto v : body["operators"].toArray()) {
        auto o = v.toObject();
        auto name = o["name"].toString();
        auto it = std::find_if(users.begin(), users.end(), [&](const DeviceStore::User &u) {
            return u.name == name && u.role == "operator";
        });
        if (it == users.end() || changed.contains(name) || !o["allCams"].isBool() || !o["allArch"].isBool()) {
            sendError(s,400,tr("Можно менять права только существующих операторов"));
            return;
        }
        auto readIds = [this](QJsonValue values, QStringList &out) {
            if (!values.isArray()) return false;
            out.clear();
            for (auto value : values.toArray()) {
                auto id = value.toString();
                if (id.isEmpty() || !store_->channel(id,nullptr)) return false;
                out.append(id);
            }
            out.removeDuplicates();
            return true;
        };
        if (!readIds(o["cams"],it->cams) || !readIds(o["arch"],it->arch)) {
            sendError(s,400,tr("Состав камер изменился. Подключитесь снова."));
            return;
        }
        it->allCams = o["allCams"].toBool();
        it->allArch = o["allArch"].toBool();
        changed.insert(name);
    }
    if (!store_->saveDialogSettings([&] {
            store_->setMainStreamThreshold(threshold);
            store_->setAutoLockMinutes(idle);
            store_->users() = users;
        })) {
        sendError(s,500,tr("Не удалось записать настройки на сервере"));
        return;
    }
    const bool info = body["showInfo"].toBool(), stretch = body["stretch"].toBool();
    prefs.setValue("grid/showInfo",info);
    prefs.setValue("grid/stretch",stretch);
    prefs.sync();
    if (!changed.isEmpty() || body.contains("users")) emit store_->accessChanged();
    emit displaySettingsChanged(info,stretch);
    StreamLog::write(tr("Сервер DNO.CAM: настройки изменил %1, изменено операторов: %2").arg(user).arg(changed.size()));
    if (prefs.status() != QSettings::NoError) {
        sendError(s,500,tr("Права и параметры сохранены, но не удалось записать настройки изображения."));
        return;
    }
    if (updateTasks) {
        savingTasks_ = true;
        QPointer<QTcpSocket> socket(s);
        auto done = [self = QPointer<WebServer>(this), socket](const QString &error) {
            if (!self) return;
            self->savingTasks_ = false;
            if (!socket) return;
            if (!error.isEmpty())
                sendError(socket,503,tr("Общие настройки сохранены. Ошибка службы записи. %1").arg(error));
            else
                sendJson(socket,200,QJsonObject{{"ok",true}});
        };
        recorder->saveTasks(tasks,done);
        return;
    }
    sendJson(s,200,QJsonObject{{"ok",true}});
}

void WebServer::adminDisks(QTcpSocket *socket)
{
    const auto recorder = RecServer::instance();
    if (!recorder || recorder->state()!=RecServer::State::Online)
        return sendError(socket,503,tr("Служба записи недоступна"));

    QJsonArray rows;
    QSet<QString> paths;
    const auto add = [&](QJsonArray volumes) {
        for (auto value : volumes) {
            const auto v = value.toObject();
            const auto path = QDir::fromNativeSeparators(v["path"].toString());
#ifdef Q_OS_WIN
            const auto key = path.toLower();
#else
            const auto key = path;
#endif
            if (key.isEmpty() || paths.contains(key)) continue;
            paths.insert(key);
            QJsonObject row{{"path",path}};
            for (auto field : {"enabled","state","total","free","reserveGb","error"})
                if (v.contains(field)) row[field]=v[field];
            rows.append(row);
        }
    };
    add(recorder->status()["volumes"].toArray());
    add(recorder->config()["volumes"].toArray());
    if (rows.isEmpty())
        return sendError(socket,503,tr("Служба записи ещё не сообщила о дисках"));

    const QPointer<QTcpSocket> client(socket);
    const QPointer<WebServer> server(this);
    // Проверяем объём на главном компьютере, даже если в ответе службы есть только пути.
    const auto active = QJsonArray::fromStringList(recorder->activeNames());
    const auto problems = QJsonArray::fromStringList(recorder->problems());
    QThreadPool::globalInstance()->start([server,client,rows,active,problems] {
        QJsonArray result;
        for (auto value : rows) {
            auto row = value.toObject();
            const auto path = row["path"].toString();
#ifdef Q_OS_WIN
            const bool local = path.size()>=3 && path[0].isLetter() && path.mid(1,2)==":/";
#else
            const bool local = path.startsWith('/') && !path.startsWith("//");
#endif
            if (local && row["state"].toString()!="missing" && QFileInfo(path).isDir()) {
                const QStorageInfo disk(path);
                if (disk.isValid() && disk.isReady() && disk.bytesTotal()>0 && disk.bytesAvailable()>=0) {
                    row["total"] = double(disk.bytesTotal());
                    row["free"] = double(disk.bytesAvailable());
                }
            }
            result.append(row);
        }
        QMetaObject::invokeMethod(QCoreApplication::instance(),[server,client,result,active,problems] {
            if (server && client)
                sendJson(client,200,QJsonObject{{"disks",result},{"active",active},{"problems",problems}});
        },Qt::QueuedConnection);
    });
}

void WebServer::adminUsers(QTcpSocket *s, const Request &r, const QString &viewer)
{
    auto users = store_->users();
    if (r.method == "POST") {
        if (localSettingsOpen_ || savingTasks_) return sendError(s,409,tr("Настройки сервера заняты"));
        const auto data = QJsonDocument::fromJson(r.body).object();
        const auto name = data["name"].toString().trimmed();
        const auto role = data["role"].toString();
        const auto pass = data["password"].toString();
        const auto action = data["action"].toString();
        auto it = std::find_if(users.begin(),users.end(),[&](const DeviceStore::User &u) {
            return u.name.compare(name,Qt::CaseInsensitive)==0;
        });
        if (action=="add" && it==users.end() && !name.isEmpty() && name.size()<=128 &&
            (role=="operator" || role=="admin") && pass.size()>=4 && pass.size()<=1024) {
            auto u = Auth::makeUser(name,role,pass);
            if (role=="operator") u.allCams = u.allArch = false;
            users.append(u);
        } else if (it!=users.end() && it->name!=viewer) {
            if (action=="remove") users.erase(it);
            else if (action=="password" && pass.size()>=4 && pass.size()<=1024) Auth::setPassword(*it,pass);
            else if (action=="role" && (role=="operator" || role=="admin")) {
                if (it->role=="admin" && role=="operator") it->allCams = it->allArch = false;
                it->role = role;
            }
            else return sendError(s,400,tr("Проверьте параметры пользователя"));
        } else return sendError(s,400,tr("Проверьте имя и пароль. Изменение текущей учётной записи выполняется на сервере."));
        if (!store_->saveDialogSettings([&] { store_->users()=users; }))
            return sendError(s,500,tr("Не удалось сохранить пользователей"));
        emit store_->accessChanged();
    } else if (r.method!="GET") return sendError(s,405,tr("Недопустимый запрос"));
    QJsonArray rows;
    for (const auto &u : users) rows.append(QJsonObject{{"name",u.name},{"role",u.role}});
    sendJson(s,200,QJsonObject{{"users",rows}});
}

void WebServer::adminDevices(QTcpSocket *s, const Request &r)
{
    if (r.method == "POST") {
        if (localSettingsOpen_ || savingTasks_) return sendError(s,409,tr("Настройки сервера заняты"));
        const auto data = QJsonDocument::fromJson(r.body).object();
        const auto id = data["id"].toString();
        const auto old = store_->device(id);
        if (!id.isEmpty() && !old) return sendError(s,404,tr("Устройство уже удалено"));
        if (data["remove"].toBool()) {
            if (!old) return sendError(s,400,tr("Выберите устройство"));
            if (!store_->saveRemoteDevice(*old,true)) return sendError(s,500,tr("Не удалось сохранить устройства"));
        } else {
            DeviceInfo d = old ? *old : DeviceInfo{};
            d.name = data["name"].toString().trimmed();
            d.host = data["host"].toString().trimmed();
            d.vendor = data["vendor"].toString();
            d.type = data["type"].toString();
            d.groupId = data["group"].toString();
            d.user = data["login"].toString();
            d.port = data["port"].toInt();
            d.rtspPort = data["rtsp"].toInt();
            d.httpPort = data["http"].toInt();
            d.channels = data["channels"].toInt();
            d.tcp = data["tcp"].toBool(true);
            d.trustSelfSigned = data["trust"].toBool();
            if (data.contains("password")) d.password = data["password"].toString();
            if (data.contains("main")) d.customMain = data["main"].toString();
            if (data.contains("sub")) d.customSub = data["sub"].toString();
            const auto &vendors = VendorProfile::all();
            const auto validPort = [](int port) { return port > 0 && port <= 65535; };
            if (d.host.isEmpty() || d.host.size()>253 || !QUrl::fromUserInput(d.host).isValid() ||
                d.host.contains(QRegularExpression(R"([/\s@?#])")) ||
                d.channels<1 || d.channels>512 || (!d.groupId.isEmpty() && !store_->group(d.groupId)) ||
                !validPort(d.port) || !validPort(d.rtspPort) || !validPort(d.httpPort) ||
                std::none_of(vendors.begin(),vendors.end(),[&](const VendorProfile &v) { return v.key==d.vendor; }))
                return sendError(s,400,tr("Проверьте адрес, профиль, порты и число каналов"));
            if (data.contains("main") || data.contains("sub")) {
                for (auto k : {"main","sub"}) {
                    const auto value = data[k].toString().trimmed();
                    if (value.isEmpty()) continue;
                    const QUrl url(value);
                    if (url.host().isEmpty() || !QStringList{"rtsp","rtsps","http","https"}.contains(url.scheme()))
                        return sendError(s,400,tr("Укажите сетевой адрес видеопотока"));
                }
            }
            if (!store_->saveRemoteDevice(d,false)) return sendError(s,500,tr("Не удалось сохранить устройства"));
        }
    } else if (r.method!="GET") return sendError(s,405,tr("Недопустимый запрос"));
    QJsonArray rows;
    for (const auto &d : store_->devices()) {
        rows.append(QJsonObject{{"id",d.id},{"name",d.name},{"host",d.host},{"vendor",d.vendor},{"type",d.type},
            {"group",d.groupId},{"login",d.user},{"port",d.port},{"rtsp",d.rtspPort},{"http",d.httpPort},
            {"channels",d.channels},{"tcp",d.tcp},{"trust",d.trustSelfSigned}});
    }
    sendJson(s,200,QJsonObject{{"devices",rows}});
}
