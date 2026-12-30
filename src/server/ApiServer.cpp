#include "ApiServer.h"
#include "ServerCore.h"
#include "Storage.h"
#include "../Crypto.h"

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/time.h>
}

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSet>
#include <QTcpServer>
#include <QTcpSocket>

#include <chrono>
#include <climits>

namespace {
constexpr qint64 kTokenMs = 12LL * 3600 * 1000;
constexpr int kMaxBody = 4 * 1024 * 1024;
constexpr qint64 kQueueMax = 4 * 1024 * 1024; // выдача записи: не больше 4 МБ впереди сокета
std::atomic<int> g_playbacks{0};

qint64 nowMs() { return QDateTime::currentMSecsSinceEpoch(); }

QByteArray statusText(int code)
{
    switch (code) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 409: return "Conflict";
    case 429: return "Too Many Requests";
    default: return "Error";
    }
}

void sendJson(QTcpSocket *s, int code, const QJsonObject &o)
{
    const QByteArray body = QJsonDocument(o).toJson(QJsonDocument::Compact);
    QByteArray h = "HTTP/1.1 " + QByteArray::number(code) + " " + statusText(code) +
                   "\r\nContent-Type: application/json; charset=utf-8\r\nCache-Control: no-store\r\n"
                   "Connection: close\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n";
    s->write(h + body);
    s->disconnectFromHost();
}

void sendError(QTcpSocket *s, int code, const QString &text) { sendJson(s, code, QJsonObject{{"error", text}}); }

QDateTime parseLocal(const QString &s)
{
    QDateTime t = QDateTime::fromString(s, "yyyy-MM-ddTHH:mm:ss");
    if (!t.isValid())
        t = QDateTime::fromString(s, Qt::ISODate);
    return t;
}
} // namespace

ApiServer::ApiServer(ServerCore *core, Storage *storage, QObject *parent)
    : QObject(parent), core_(core), storage_(storage), server_(new QTcpServer(this))
{
    connect(server_, &QTcpServer::newConnection, this, &ApiServer::onConnection);
}

bool ApiServer::listen(quint16 port, QString *error)
{
    if (!server_->listen(QHostAddress::LocalHost, port)) {
        if (error)
            *error = server_->errorString();
        return false;
    }
    port_ = port;
    return true;
}

int ApiServer::playbacks() const { return PlaybackSession::count(); }

void ApiServer::onConnection()
{
    while (QTcpSocket *s = server_->nextPendingConnection()) {
        connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
        connect(s, &QTcpSocket::readyRead, this, [this, s] { onReadyRead(s); });
        QTimer::singleShot(30000, s, [s] { // запрос не пришёл целиком за 30 с
            if (!s->property("handled").toBool())
                s->abort();
        });
    }
}

void ApiServer::onReadyRead(QTcpSocket *s)
{
    if (s->property("handled").toBool()) {
        s->readAll();
        return;
    }
    QByteArray buf = s->property("buf").toByteArray() + s->readAll();
    const int he = buf.indexOf("\r\n\r\n");
    if (he < 0) {
        if (buf.size() > 64 * 1024)
            s->abort();
        else
            s->setProperty("buf", buf);
        return;
    }
    Request r;
    const QList<QByteArray> lines = buf.left(he).split('\n');
    const QList<QByteArray> first = lines.value(0).trimmed().split(' ');
    if (first.size() < 2) {
        s->abort();
        return;
    }
    r.method = first[0];
    const QByteArray target = first[1];
    const int q = target.indexOf('?');
    r.path = QString::fromUtf8(q >= 0 ? target.left(q) : target);
    if (q >= 0)
        r.query = QUrlQuery(QString::fromUtf8(target.mid(q + 1)));
    for (int i = 1; i < lines.size(); ++i) {
        const int c = lines[i].indexOf(':');
        if (c > 0)
            r.headers.insert(lines[i].left(c).trimmed().toLower(), lines[i].mid(c + 1).trimmed());
    }
    const int len = r.headers.value("content-length").toInt();
    if (len < 0 || len > kMaxBody) {
        s->setProperty("handled", true);
        sendError(s, 400, tr("Слишком большой запрос"));
        return;
    }
    if (buf.size() < he + 4 + len) {
        s->setProperty("buf", buf);
        return;
    }
    r.body = buf.mid(he + 4, len);
    s->setProperty("handled", true);
    s->setProperty("buf", QVariant());
    handle(s, r);
}

QString ApiServer::newToken()
{
    const QString t = QString::fromLatin1(Crypto::randomBytes(24).toHex());
    tokens_.insert(t, nowMs() + kTokenMs);
    return t;
}

bool ApiServer::authorized(const Request &r)
{
    const QByteArray a = r.headers.value("authorization");
    if (!a.startsWith("Bearer "))
        return false;
    const QString t = QString::fromLatin1(a.mid(7).trimmed());
    auto it = tokens_.find(t);
    if (it == tokens_.end())
        return false;
    if (it.value() < nowMs()) {
        tokens_.erase(it);
        return false;
    }
    it.value() = nowMs() + kTokenMs; // продлевается при использовании
    return true;
}

void ApiServer::handle(QTcpSocket *s, const Request &r)
{
    // Только программа: не браузер (Origin) и не подменённое имя (DNS rebinding)
    const QByteArray host = r.headers.value("host");
    const QByteArray okHost1 = "127.0.0.1:" + QByteArray::number(port_), okHost2 = "localhost:" + QByteArray::number(port_);
    if (r.headers.contains("origin") || (host != okHost1 && host != okHost2)) {
        sendError(s, 403, tr("Доступ только из программы на этом компьютере"));
        return;
    }
    const QJsonObject body = QJsonDocument::fromJson(r.body).object();

    if (r.path == "/api/setup" && r.method == "POST") {
        if (core_->hasPassword()) {
            sendError(s, 409, tr("Пароль службы уже задан"));
            return;
        }
        const QString p = body["password"].toString();
        if (p.size() < 8) {
            sendError(s, 400, tr("Пароль не короче 8 символов"));
            return;
        }
        core_->setPassword(p);
        RecLog::write("Задан пароль службы");
        sendJson(s, 200, QJsonObject{{"token", newToken()}});
        return;
    }
    if (r.path == "/api/login" && r.method == "POST") {
        if (!core_->hasPassword()) {
            sendJson(s, 409, QJsonObject{{"setup", true}, {"error", tr("Пароль службы не задан")}});
            return;
        }
        if (blockedUntil_ > nowMs()) {
            sendError(s, 429, tr("Много неверных паролей, подождите минуту"));
            return;
        }
        if (!core_->checkPassword(body["password"].toString())) {
            if (++fails_ >= 5) {
                fails_ = 0;
                blockedUntil_ = nowMs() + 60000;
                RecLog::write("Пять неверных паролей службы подряд — вход заблокирован на минуту");
            }
            sendError(s, 401, tr("Неверный пароль службы записи"));
            return;
        }
        fails_ = 0;
        sendJson(s, 200, QJsonObject{{"token", newToken()}});
        return;
    }
    if (r.path == "/api/ping") {
        sendJson(s, 200, QJsonObject{{"ok", true}, {"setup", !core_->hasPassword()}, {"version", APP_VERSION}});
        return;
    }
    if (!authorized(r)) {
        sendError(s, 401, tr("Нужен вход"));
        return;
    }
    if (r.path == "/api/password" && r.method == "POST") {
        const QString p = body["password"].toString();
        if (p.size() < 8) {
            sendError(s, 400, tr("Пароль не короче 8 символов"));
            return;
        }
        core_->setPassword(p);
        tokens_.clear();
        RecLog::write("Пароль службы изменён");
        sendJson(s, 200, QJsonObject{{"token", newToken()}});
        return;
    }
    if (r.path == "/api/status") {
        sendJson(s, 200, core_->statusJson());
        return;
    }
    if (r.path == "/api/config") {
        sendJson(s, 200, core_->configJson());
        return;
    }
    if (r.path == "/api/tasks" && r.method == "PUT") {
        const QString e = core_->setTasks(body["tasks"].toArray(), body["cams"].toArray());
        if (e.isEmpty())
            sendJson(s, 200, QJsonObject{{"ok", true}});
        else
            sendError(s, 400, e);
        return;
    }
    if (r.path == "/api/cams" && r.method == "PUT") {
        sendJson(s, 200, QJsonObject{{"updated", core_->updateCams(body["cams"].toArray())}});
        return;
    }
    if (r.path == "/api/volumes" && r.method == "PUT") {
        const QString e = core_->setVolumes(body["volumes"].toArray());
        if (e.isEmpty())
            sendJson(s, 200, QJsonObject{{"ok", true}});
        else
            sendError(s, 400, e);
        return;
    }
    if (r.path == "/api/control" && r.method == "POST") {
        core_->control(body["action"].toString(), body["cam"].toString());
        sendJson(s, 200, QJsonObject{{"ok", true}});
        return;
    }
    if (r.path == "/api/day") {
        const QString cam = r.query.queryItemValue("cam", QUrl::FullyDecoded);
        const QDate day = QDate::fromString(r.query.queryItemValue("date"), "yyyy-MM-dd");
        if (cam.isEmpty() || !day.isValid()) {
            sendError(s, 400, tr("Нужны cam и date"));
            return;
        }
        const QString key = Storage::camKey(cam);
        QJsonArray segs, evs;
        for (const FileSeg &f : storage_->files(key, day))
            segs.append(QJsonObject{{"s", f.start.toString("yyyy-MM-ddTHH:mm:ss")},
                                    {"e", f.end.toString("yyyy-MM-ddTHH:mm:ss")},
                                    {"k", QString(QChar(f.kind))},
                                    {"size", double(f.size)}});
        for (const EventMark &e : storage_->events(key, day))
            evs.append(QJsonObject{{"s", e.start.toString("yyyy-MM-ddTHH:mm:ss")},
                                   {"e", e.end.toString("yyyy-MM-ddTHH:mm:ss")},
                                   {"k", QString(QChar(e.kind))}});
        sendJson(s, 200, QJsonObject{{"segments", segs}, {"events", evs}});
        return;
    }
    if (r.path == "/api/days") {
        const QString cam = r.query.queryItemValue("cam", QUrl::FullyDecoded);
        const QDate from = QDate::fromString(r.query.queryItemValue("from"), "yyyy-MM-dd");
        const QDate to = QDate::fromString(r.query.queryItemValue("to"), "yyyy-MM-dd");
        QJsonArray days;
        if (!cam.isEmpty() && from.isValid() && to.isValid())
            for (const QDate &d : storage_->days(Storage::camKey(cam), from, to))
                days.append(d.toString("yyyy-MM-dd"));
        sendJson(s, 200, QJsonObject{{"days", days}});
        return;
    }
    if (r.path == "/api/play") {
        play(s, r);
        return;
    }
    sendError(s, 404, tr("Нет такого запроса"));
}

void ApiServer::play(QTcpSocket *s, const Request &r)
{
    const QString cam = r.query.queryItemValue("cam", QUrl::FullyDecoded);
    const QDateTime from = parseLocal(r.query.queryItemValue("from", QUrl::FullyDecoded));
    QDateTime to = parseLocal(r.query.queryItemValue("to", QUrl::FullyDecoded));
    if (cam.isEmpty() || !from.isValid()) {
        sendError(s, 400, tr("Нужны cam и from"));
        return;
    }
    if (PlaybackSession::count() >= 64) {
        sendError(s, 429, tr("Слишком много просмотров записи одновременно"));
        return;
    }
    const QString key = Storage::camKey(cam);
    // Есть ли что показывать: кусок, который идёт в момент from или начинается позже (в тот же или следующий день)
    bool any = false;
    for (int d = 0; d <= 1 && !any; ++d)
        for (const FileSeg &f : storage_->files(key, from.date().addDays(d)))
            if (f.end > from && (!to.isValid() || f.start < to)) {
                any = true;
                break;
            }
    if (!any) {
        sendError(s, 404, tr("Нет записи с этого момента"));
        return;
    }
    s->write("HTTP/1.1 200 OK\r\nContent-Type: video/x-matroska\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n");
    new PlaybackSession(s, storage_, key, from, to, this);
}

// ======================== PlaybackSession ========================

#if LIBAVFORMAT_VERSION_MAJOR >= 61
int playbackWrite(void *opaque, const uint8_t *buf, int size)
#else
int playbackWrite(void *opaque, uint8_t *buf, int size)
#endif
{
    return static_cast<PlaybackSession *>(opaque)->write(buf, size);
}

namespace {
int playbackInterrupt(void *o) { return static_cast<std::atomic<bool> *>(o)->load() ? 1 : 0; }
} // namespace

PlaybackSession::PlaybackSession(QTcpSocket *s, Storage *storage, const QString &camKey, const QDateTime &from,
                                 const QDateTime &to, QObject *parent)
    : QObject(parent), sock_(s), storage_(storage), camKey_(camKey), from_(from), to_(to)
{
    ++g_playbacks;
    connect(s, &QTcpSocket::disconnected, this, [this] {
        stop_ = true;
        cv_.notify_all();
        deleteLater();
    });
    connect(s, &QTcpSocket::bytesWritten, this, &PlaybackSession::pump);
    timer_.setInterval(50);
    connect(&timer_, &QTimer::timeout, this, &PlaybackSession::pump);
    timer_.start();
    thread_ = std::thread([this] { run(); });
}

PlaybackSession::~PlaybackSession()
{
    stop_ = true;
    cv_.notify_all();
    if (thread_.joinable())
        thread_.join();
    --g_playbacks;
}

int PlaybackSession::count() { return g_playbacks.load(); }

int PlaybackSession::write(const uint8_t *buf, int size)
{
    std::unique_lock<std::mutex> lk(m_);
    cv_.wait(lk, [this] { return stop_.load() || qBytes_ < kQueueMax; });
    if (stop_)
        return AVERROR_EXIT;
    q_.emplace_back(reinterpret_cast<const char *>(buf), size);
    qBytes_ += size;
    return size;
}

void PlaybackSession::pump()
{
    if (!sock_)
        return;
    std::deque<QByteArray> take;
    {
        std::lock_guard<std::mutex> lk(m_);
        while (!q_.empty() && sock_->bytesToWrite() + 0 < 1024 * 1024) {
            qBytes_ -= q_.front().size();
            take.push_back(std::move(q_.front()));
            q_.pop_front();
            if (take.size() > 64)
                break;
        }
    }
    if (!take.empty())
        cv_.notify_all();
    for (const auto &b : take)
        sock_->write(b);
    bool finished;
    {
        std::lock_guard<std::mutex> lk(m_);
        finished = done_ && q_.empty();
    }
    if (finished) {
        timer_.stop();
        sock_->disconnectFromHost();
    }
}

void PlaybackSession::run()
{
    AVFormatContext *oc = nullptr;
    avformat_alloc_output_context2(&oc, nullptr, "matroska", nullptr);
    if (!oc) {
        done_ = true;
        return;
    }
    const int ioSize = 64 * 1024;
    oc->pb = avio_alloc_context(static_cast<unsigned char *>(av_malloc(ioSize)), ioSize, 1, this, nullptr, playbackWrite, nullptr);
    bool header = false;
    int outV = -1, outA = -1;
    int64_t lastDts[2] = {INT64_MIN, INT64_MIN};
    AVCodecParameters *firstVideo = avcodec_parameters_alloc();
    QSet<QString> played;
    QDateTime cursor = from_;
    const qint64 fromMs = from_.toMSecsSinceEpoch();
    const qint64 toRel = to_.isValid() ? to_.toMSecsSinceEpoch() - fromMs : LLONG_MAX;
    bool finished = false;
    AVPacket *pkt = av_packet_alloc();

    auto nextFile = [&]() -> FileSeg {
        FileSeg best;
        const QDate last = to_.isValid() ? to_.date() : QDate::currentDate();
        for (QDate d = cursor.date().addDays(-1); d <= last && !best.start.isValid(); d = d.addDays(1))
            for (const FileSeg &f : storage_->files(camKey_, d)) {
                if (played.contains(f.path) || f.end <= cursor.addSecs(-1))
                    continue;
                if (to_.isValid() && f.start >= to_)
                    continue;
                if (!best.start.isValid() || f.start < best.start)
                    best = f;
            }
        return best;
    };

    while (!stop_ && !finished) {
        const FileSeg f = nextFile();
        if (!f.start.isValid())
            break;
        played.insert(f.path);
        AVFormatContext *in = avformat_alloc_context();
        in->interrupt_callback.callback = playbackInterrupt;
        in->interrupt_callback.opaque = &stop_;
        const QByteArray p = f.path.toUtf8();
        if (avformat_open_input(&in, p.constData(), nullptr, nullptr) < 0) {
            cursor = f.end;
            continue;
        }
        if (avformat_find_stream_info(in, nullptr) < 0) {
            avformat_close_input(&in);
            cursor = f.end;
            continue;
        }
        const int vidx = av_find_best_stream(in, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        const int aidx = vidx >= 0 ? av_find_best_stream(in, AVMEDIA_TYPE_AUDIO, -1, vidx, nullptr, 0) : -1;
        if (vidx < 0) {
            avformat_close_input(&in);
            cursor = f.end;
            continue;
        }
        const AVCodecParameters *vp = in->streams[vidx]->codecpar;
        if (!header) {
            AVStream *vs = avformat_new_stream(oc, nullptr);
            avcodec_parameters_copy(vs->codecpar, vp);
            vs->codecpar->codec_tag = 0;
            vs->time_base = AVRational{1, 1000};
            outV = 0;
            if (aidx >= 0) {
                AVStream *as = avformat_new_stream(oc, nullptr);
                avcodec_parameters_copy(as->codecpar, in->streams[aidx]->codecpar);
                as->codecpar->codec_tag = 0;
                as->time_base = AVRational{1, 1000};
                outA = 1;
            }
            if (avformat_write_header(oc, nullptr) < 0) {
                avformat_close_input(&in);
                break;
            }
            avcodec_parameters_copy(firstVideo, vp);
            header = true;
        } else if (vp->codec_id != firstVideo->codec_id || vp->width != firstVideo->width ||
                   vp->height != firstVideo->height) {
            avformat_close_input(&in); // поток сменился (другое разрешение / кодек) — конец этого воспроизведения
            break;
        }
        const AVStream *vst = in->streams[vidx];
        const int64_t zero = vst->start_time != AV_NOPTS_VALUE ? av_rescale_q(vst->start_time, vst->time_base, AVRational{1, 1000}) : 0;
        const qint64 offset = f.start.toMSecsSinceEpoch() - fromMs; // мс от from до начала файла
        if (offset < 0) // начать с нужного места внутри файла (с ключевого кадра не позже него)
            av_seek_frame(in, vidx, av_rescale_q(-offset + zero, AVRational{1, 1000}, vst->time_base), AVSEEK_FLAG_BACKWARD);
        int idle = 0;
        while (!stop_) {
            const int ret = av_read_frame(in, pkt);
            if (ret == AVERROR_EOF || ret == AVERROR(EAGAIN) || (ret < 0 && in->pb && avio_feof(in->pb))) {
                // файл ещё пишется — ждём продолжения
                if (storage_->isActive(f.path) && idle < 40) {
                    ++idle;
                    std::this_thread::sleep_for(std::chrono::milliseconds(500));
                    if (in->pb)
                        in->pb->eof_reached = 0;
                    continue;
                }
                break;
            }
            if (ret < 0)
                break;
            idle = 0;
            const bool video = pkt->stream_index == vidx;
            const int oi = video ? outV : (pkt->stream_index == aidx ? outA : -1);
            if (oi < 0) {
                av_packet_unref(pkt);
                continue;
            }
            const AVRational itb = in->streams[pkt->stream_index]->time_base;
            int64_t pts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
            int64_t dts = pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pts;
            if (pts == AV_NOPTS_VALUE) {
                av_packet_unref(pkt);
                continue;
            }
            const int64_t ptsMs = av_rescale_q(pts, itb, AVRational{1, 1000}) - zero + offset;
            const int64_t dtsMs = av_rescale_q(dts, itb, AVRational{1, 1000}) - zero + offset;
            if (video && dtsMs > toRel) {
                av_packet_unref(pkt);
                finished = true;
                break;
            }
            pkt->stream_index = oi;
            pkt->pts = ptsMs;
            pkt->dts = dtsMs;
            if (lastDts[oi] != INT64_MIN && pkt->dts <= lastDts[oi]) {
                pkt->dts = lastDts[oi] + 1;
                if (pkt->pts < pkt->dts)
                    pkt->pts = pkt->dts;
            }
            lastDts[oi] = pkt->dts;
            pkt->duration = av_rescale_q(pkt->duration, itb, AVRational{1, 1000});
            pkt->pos = -1;
            if (av_interleaved_write_frame(oc, pkt) < 0) {
                stop_ = true;
                break;
            }
        }
        avformat_close_input(&in);
        cursor = f.end;
    }
    av_packet_free(&pkt);
    avcodec_parameters_free(&firstVideo);
    if (header && !stop_)
        av_write_trailer(oc);
    if (oc->pb) {
        avio_flush(oc->pb);
        av_freep(&oc->pb->buffer);
        avio_context_free(&oc->pb);
    }
    avformat_free_context(oc);
    {
        std::lock_guard<std::mutex> lk(m_);
        done_ = true;
    }
}
