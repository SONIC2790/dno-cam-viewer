#include "Everfocus.h"

extern "C" {
#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavutil/error.h>
#include <libavutil/time.h>
}

#include <QHash>
#include <QObject>
#include <QRegularExpression>
#include <QUrl>
#include <QUrlQuery>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <vector>

namespace Everfocus {

namespace {

const char kMagic[8] = {char(0x80), 0, 0, 0, 0, 0, 0, 0};
constexpr int kHeader = 42;     // заголовок пакета до первого куска
constexpr int kChunkHeader = 10;
constexpr int kNameTail = 32;   // имя камеры UTF-16 в конце ключевого кадра
constexpr int64_t kSec = 1000000;

uint32_t be32(const char *p)
{
    const auto *b = reinterpret_cast<const uint8_t *>(p);
    return (uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) | (uint32_t(b[2]) << 8) | b[3];
}
uint16_t be16(const char *p)
{
    const auto *b = reinterpret_cast<const uint8_t *>(p);
    return uint16_t((b[0] << 8) | b[1]);
}

QString avErr(int r)
{
    char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(r, buf, sizeof(buf));
    return QString::fromLocal8Bit(buf);
}

void pause(int ms, const std::atomic<bool> *stop = nullptr)
{
    for (int w = 0; w < ms && !(stop && stop->load()); w += 50)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
}

struct IoCtx {
    int64_t deadline = 0;
    const std::atomic<bool> *quit = nullptr;
};

int ioInterrupt(void *p)
{
    auto *c = static_cast<IoCtx *>(p);
    return (c->quit && c->quit->load()) || av_gettime_relative() > c->deadline;
}

// HTTP через FFmpeg (Basic / Digest — по логину в адресе, если регистратор спросит)
AVIOContext *openHttp(const QString &url, IoCtx *ctx, QString *error)
{
    AVIOInterruptCB cb{ioInterrupt, ctx};
    AVDictionary *o = nullptr;
    av_dict_set(&o, "user_agent", "DNO.CAM Viewer", 0);
    av_dict_set(&o, "timeout", "8000000", 0);
    AVIOContext *io = nullptr;
    const QByteArray u = url.toUtf8();
    const int r = avio_open2(&io, u.constData(), AVIO_FLAG_READ, &cb, &o);
    av_dict_free(&o);
    if (r < 0) {
        if (error)
            *error = r == AVERROR_HTTP_UNAUTHORIZED                      ? QObject::tr("неверный логин или пароль")
                     : r == AVERROR(ETIMEDOUT) || r == AVERROR_EXIT ? QObject::tr("регистратор не отвечает по HTTP")
                                                                        : avErr(r);
        return nullptr;
    }
    return io;
}

// Короткий ответ целиком (register_stream, stream_ctrl, Search.cgi)
QByteArray httpGet(const QString &url, IoCtx *ctx, QString *error)
{
    ctx->deadline = av_gettime_relative() + 8 * kSec;
    AVIOContext *io = openHttp(url, ctx, error);
    if (!io)
        return QByteArray();
    QByteArray out;
    unsigned char buf[4096];
    int n;
    while ((n = avio_read(io, buf, sizeof(buf))) > 0 && out.size() < 1024 * 1024)
        out.append(reinterpret_cast<const char *>(buf), n);
    avio_closep(&io);
    return out;
}

QString registerStream(const QString &base, const char *cgi, IoCtx *ctx, QString *error)
{
    const QString sid = QString::fromLatin1(httpGet(QString("%1/%2?cmd=register_stream").arg(base, cgi), ctx, error)).trimmed();
    static const QRegularExpression hex32("^[0-9a-fA-F]{32}$");
    return hex32.match(sid).hasMatch() ? sid : QString();
}

uint32_t maskOf(int channel) { return channel >= 1 && channel <= 32 ? 1u << (channel - 1) : 0; }

// Разбор потока пакетов (общий для живого видео и архива)
struct Frame {
    int channel = 0; // с 1
    bool key = false;
    QSize size;
    qint64 ms = 0;   // время регистратора, мс
    QByteArray video;
};

class Demux {
public:
    // Возвращает false, если обработчик попросил остановиться
    bool feed(const char *data, int n, const std::function<bool(const Frame &)> &cb)
    {
        pending_.append(data, n);
        const char *d = pending_.constData();
        const int size = pending_.size();
        int p = 0;
        bool go = true;
        while (go && size - p >= kHeader) {
            if (std::memcmp(d + p, kMagic, sizeof(kMagic)) != 0) {
                // Потеряли границу пакета — ищем следующую сигнатуру
                const int next = pending_.indexOf(QByteArray(kMagic, sizeof(kMagic)), p + 1);
                p = next >= 0 ? next : size - int(sizeof(kMagic)) + 1;
                continue;
            }
            // Куски пакета: [0] & 0x40 — последний, [6..9] — длина
            int q = p + kHeader;
            bool complete = false, broken = false;
            while (q + kChunkHeader <= size) {
                const uint32_t len = be32(d + q + 6);
                if (len > 1024 * 1024) {
                    broken = true;
                    break;
                }
                if (q + kChunkHeader + int(len) > size)
                    break;
                const bool last = (uint8_t(d[q]) & 0x40) != 0;
                q += kChunkHeader + int(len);
                if (last) {
                    complete = true;
                    break;
                }
            }
            if (broken) {
                ++p;
                continue;
            }
            if (!complete)
                break; // ждём остаток пакета
            if (uint8_t(d[p + 9]) == 0x20) { // видео
                Frame f;
                f.channel = uint8_t(d[p + 10]) + 1;
                f.key = d[p + 11] == 0;
                f.size = QSize(be16(d + p + 26), be16(d + p + 28));
                f.ms = qint64(be32(d + p + 14)) * 1000 + be16(d + p + 12);
                f.video.reserve(int(be32(d + p + 30)));
                for (int c = p + kHeader; c < q;) {
                    const int len = int(be32(d + c + 6));
                    f.video.append(d + c + kChunkHeader, len);
                    c += kChunkHeader + len;
                }
                if ((uint8_t(d[p + 36]) & 0x80) && f.video.size() > kNameTail)
                    f.video.chop(kNameTail);
                go = cb(f);
            }
            p = q;
        }
        pending_.remove(0, p);
        if (pending_.size() > 8 * 1024 * 1024)
            pending_.clear();
        return go;
    }
    void clear() { pending_.clear(); }

private:
    QByteArray pending_;
};

QString baseFromPseudo(const QUrl &u)
{
    QUrl b;
    b.setScheme("http");
    b.setHost(u.host());
    b.setPort(u.port(kPort));
    b.setUserName(u.userName(QUrl::FullyDecoded));
    b.setPassword(u.password(QUrl::FullyDecoded));
    return b.toString(QUrl::FullyEncoded);
}

QString baseOf(const DeviceInfo &d)
{
    QUrl b;
    b.setScheme("http");
    b.setHost(d.host);
    b.setPort(d.port > 0 ? d.port : kPort);
    b.setUserName(d.user);
    b.setPassword(d.password);
    return b.toString(QUrl::FullyEncoded);
}

QString pseudo(const DeviceInfo &d, const QString &path, const QUrlQuery &q = QUrlQuery())
{
    QUrl u;
    u.setScheme("everfocus");
    u.setHost(d.host);
    u.setPort(d.port > 0 ? d.port : kPort);
    u.setUserName(d.user);
    u.setPassword(d.password);
    u.setPath(path);
    if (!q.isEmpty())
        u.setQuery(q);
    return u.toString(QUrl::FullyEncoded);
}

} // namespace

// ---------------- Время регистратора ----------------

qint64 toDvr(const QDateTime &local) { return local.toSecsSinceEpoch() + local.offsetFromUtc(); }

QDateTime fromDvr(qint64 dvr)
{
    const QDateTime u = QDateTime::fromSecsSinceEpoch(dvr, Qt::UTC);
    return QDateTime(u.date(), u.time(), Qt::LocalTime);
}

// ---------------- Адреса ----------------

bool isPseudo(const QString &url) { return url.startsWith(QLatin1String("everfocus://")); }

bool isLivePseudo(const QString &url) { return isPseudo(url) && QUrl(url).path().startsWith(QLatin1String("/live/")); }

QString liveUrl(const DeviceInfo &d, int channel) { return pseudo(d, QString("/live/%1").arg(channel)); }

QString archiveUrl(const DeviceInfo &d, int channel, const QDateTime &from, const QDateTime &to)
{
    QUrlQuery q;
    q.addQueryItem("from", QString::number(toDvr(from)));
    q.addQueryItem("to", QString::number(toDvr(to)));
    return pseudo(d, QString("/archive/%1").arg(channel), q);
}

// ---------------- Выход NUT ----------------

Sink::~Sink() { closeMuxer(); }

#if LIBAVFORMAT_VERSION_MAJOR >= 61
static int muxWriteCb(void *opaque, const uint8_t *buf, int size)
#else
static int muxWriteCb(void *opaque, uint8_t *buf, int size)
#endif
{
    return static_cast<Sink *>(opaque)->write(buf, size);
}

int Sink::write(const uint8_t *buf, int size)
{
    std::lock_guard<std::mutex> lk(m_);
    es_.insert(es_.end(), buf, buf + size);
    cv_.notify_all();
    return size;
}

bool Sink::openMuxer(QSize size)
{
    if (avformat_alloc_output_context2(&oc_, nullptr, "nut", nullptr) < 0 || !oc_)
        return false;
    AVStream *v = avformat_new_stream(oc_, nullptr);
    v->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    v->codecpar->codec_id = AV_CODEC_ID_H264;
    v->codecpar->width = size.width() > 0 ? size.width() : 704; // из заголовка пакета; декодер уточнит по SPS
    v->codecpar->height = size.height() > 0 ? size.height() : 576;
    v->time_base = AVRational{1, 1000};
    const int ioSize = 32 * 1024;
    oc_->pb = avio_alloc_context(static_cast<unsigned char *>(av_malloc(ioSize)), ioSize, 1, this, nullptr, muxWriteCb, nullptr);
    oc_->flags |= AVFMT_FLAG_CUSTOM_IO;
    if (avformat_write_header(oc_, nullptr) < 0) {
        closeMuxer();
        return false;
    }
    avio_flush(oc_->pb);
    return true;
}

void Sink::closeMuxer()
{
    if (!oc_)
        return;
    if (oc_->pb) {
        av_freep(&oc_->pb->buffer);
        avio_context_free(&oc_->pb);
    }
    avformat_free_context(oc_);
    oc_ = nullptr;
}

void Sink::push(const char *data, int n, bool key, QSize size, qint64 ms)
{
    if (!oc_) {
        if (!key)
            return; // до первого ключевого кадра P-кадры не нужны
        if (!openMuxer(size)) {
            fail(QObject::tr("EverFocus: не удалось подготовить поток"));
            return;
        }
        if (!hasOrigin_) {
            origin_ = ms;
            hasOrigin_ = true;
        }
        std::lock_guard<std::mutex> lk(m_);
        key_ = true;
        size_ = size;
    }
    {
        std::lock_guard<std::mutex> lk(m_);
        if (es_.size() > 16u * 1024 * 1024) // декодер не успевает — копить дальше бессмысленно
            return;
    }
    // Метки только растут (одинаковые мс, перевод часов назад — +1 мс); разрыв записи — скачок вперёд
    qint64 pts = std::max<qint64>(0, ms - origin_);
    if (pts <= lastPts_)
        pts = lastPts_ + 1;
    lastPts_ = pts;
    AVPacket *pkt = av_packet_alloc();
    if (av_new_packet(pkt, n) < 0) {
        av_packet_free(&pkt);
        return;
    }
    std::memcpy(pkt->data, data, size_t(n));
    pkt->stream_index = 0;
    pkt->pts = pkt->dts = av_rescale_q(pts, AVRational{1, 1000}, oc_->streams[0]->time_base);
    if (key)
        pkt->flags |= AV_PKT_FLAG_KEY;
    av_write_frame(oc_, pkt);
    av_packet_free(&pkt);
    avio_flush(oc_->pb);
}

void Sink::fail(const QString &error)
{
    std::lock_guard<std::mutex> lk(m_);
    ended_ = true;
    if (error_.isEmpty())
        error_ = error;
    cv_.notify_all();
}

void Sink::end()
{
    std::lock_guard<std::mutex> lk(m_);
    ended_ = true;
    cv_.notify_all();
}

bool Sink::waitHeader(int timeoutMs, const std::atomic<bool> *stop)
{
    std::unique_lock<std::mutex> lk(m_);
    for (int waited = 0; waited < timeoutMs; waited += 100) {
        if (key_)
            return true;
        if (ended_ || (stop && stop->load()))
            return false;
        cv_.wait_for(lk, std::chrono::milliseconds(100));
    }
    if (!key_ && error_.isEmpty())
        error_ = QObject::tr("EverFocus: нет видео");
    return key_;
}

int Sink::read(uint8_t *buf, int size, const std::atomic<bool> *stop)
{
    std::unique_lock<std::mutex> lk(m_);
    for (int waited = 0; es_.empty(); waited += 100) {
        if (ended_ || (stop && stop->load()) || waited > 15000)
            return AVERROR_EOF;
        cv_.wait_for(lk, std::chrono::milliseconds(100));
    }
    const int n = int(std::min<size_t>(size_t(size), es_.size()));
    std::copy(es_.begin(), es_.begin() + n, buf);
    es_.erase(es_.begin(), es_.begin() + n);
    return n;
}

QString Sink::lastError() const
{
    std::lock_guard<std::mutex> lk(m_);
    return error_;
}

QSize Sink::frameSize() const
{
    std::lock_guard<std::mutex> lk(m_);
    return size_;
}

// ---------------- Живое видео: одно соединение на регистратор ----------------

class Hub : public std::enable_shared_from_this<Hub> {
public:
    QString key;  // host:port|user — в g_hubs
    QString base; // http://user:pass@host:port

    void add(Live *l, int channel);
    void remove(Live *l, int channel);

private:
    void run();
    uint32_t wantMask();
    void failAll(const QString &error);

    std::mutex m_;
    std::map<int, std::set<Live *>> subs_; // канал (с 1) → приёмники
    bool running_ = false;
};

namespace {
std::mutex g_m;
QHash<QString, std::shared_ptr<Hub>> g_hubs;
} // namespace

void Hub::add(Live *l, int channel)
{
    std::lock_guard<std::mutex> lk(m_);
    subs_[channel].insert(l);
    if (!running_) {
        running_ = true;
        std::thread([self = shared_from_this()] { self->run(); }).detach();
    }
}

void Hub::remove(Live *l, int channel)
{
    std::lock_guard<std::mutex> lk(m_);
    auto it = subs_.find(channel);
    if (it == subs_.end())
        return;
    it->second.erase(l);
    if (it->second.empty())
        subs_.erase(it);
}

uint32_t Hub::wantMask()
{
    std::lock_guard<std::mutex> lk(m_);
    uint32_t mask = 0;
    for (const auto &s : subs_)
        mask |= maskOf(s.first);
    return mask;
}

void Hub::failAll(const QString &error)
{
    std::lock_guard<std::mutex> lk(m_);
    for (const auto &s : subs_)
        for (Live *l : s.second)
            l->fail(error);
}

void Hub::run()
{
    IoCtx ctx;
    AVIOContext *io = nullptr;
    QString sid;
    uint32_t sent = 0;
    bool fresh = false; // поток только что открыт: первый ответ может быть отказом <result>0</result>
    int64_t idleSince = 0;
    Demux dm;
    std::vector<unsigned char> buf(65536);
    auto closeStream = [&] {
        if (io)
            avio_closep(&io);
        dm.clear();
        sent = 0;
    };

    for (;;) {
        const uint32_t want = wantMask();
        const int64_t now = av_gettime_relative();
        if (!want) {
            // Каналов нет: соединение закрыть; через 3 с без приёмников — завершиться
            closeStream();
            if (!idleSince)
                idleSince = now;
            if (now - idleSince > 3 * kSec) {
                std::lock_guard<std::mutex> g(g_m);
                std::lock_guard<std::mutex> lk(m_);
                if (subs_.empty()) {
                    running_ = false;
                    if (g_hubs.value(key).get() == this)
                        g_hubs.remove(key);
                    return;
                }
            }
            pause(100);
            continue;
        }
        idleSince = 0;

        if (!io) {
            QString err;
            sid = registerStream(base, "Live.cgi", &ctx, &err);
            if (sid.isEmpty()) {
                failAll(err.isEmpty() ? QObject::tr("EverFocus: регистратор не выдал поток (Live.cgi)")
                                      : QObject::tr("EverFocus: нет ответа Live.cgi (%1)").arg(err));
                pause(3000);
                continue;
            }
            ctx.deadline = av_gettime_relative() + 8 * kSec;
            io = openHttp(QString("%1/Live.cgi?cmd=stream_ctrl&stream_id=%2&action=start&camera=%3").arg(base, sid).arg(want),
                          &ctx, &err);
            if (!io) {
                failAll(QObject::tr("EverFocus: поток не открылся (%1)").arg(err));
                pause(3000);
                continue;
            }
            sent = want;
            fresh = true;
        } else if (want != sent) {
            // Набор каналов изменился — на открытом потоке, без переподключения
            QString err;
            const QByteArray r = httpGet(QString("%1/Live.cgi?cmd=stream_ctrl&stream_id=%2&camera=%3").arg(base, sid).arg(want),
                                         &ctx, &err);
            if (r.contains("<result>1</result>"))
                sent = want;
            else
                closeStream(); // не принял — открыть заново с новой маской
            continue;
        }

        ctx.deadline = av_gettime_relative() + 10 * kSec;
        const int n = avio_read_partial(io, buf.data(), int(buf.size()));
        if (n <= 0) {
            failAll(n == AVERROR_EOF ? QObject::tr("EverFocus: регистратор закрыл поток")
                                     : QObject::tr("EverFocus: поток прервался (%1)").arg(avErr(n)));
            closeStream();
            pause(1000);
            continue;
        }
        // Регистратор занят: вместо видео — <result>0</result>
        if (fresh && buf[0] == '<') {
            failAll(QObject::tr("EverFocus: регистратор занят — одновременно не больше двух подключений к живому видео, "
                                "считая веб-интерфейс и другие программы"));
            closeStream();
            pause(3000);
            continue;
        }
        fresh = false;
        dm.feed(reinterpret_cast<const char *>(buf.data()), n, [this](const Frame &f) {
            std::lock_guard<std::mutex> lk(m_);
            auto it = subs_.find(f.channel);
            if (it != subs_.end())
                for (Live *l : it->second)
                    l->push(f.video.constData(), f.video.size(), f.key, f.size, f.ms);
            return true;
        });
    }
}

Live::~Live()
{
    if (hub_)
        hub_->remove(this, channel_); // после этого поток Hub сюда больше не пишет
}

bool Live::start(const QString &pseudoUrl, const std::atomic<bool> *stop, QString *error)
{
    stopFlag = stop;
    const QUrl u(pseudoUrl);
    channel_ = u.path().section('/', -1).toInt();
    if (!maskOf(channel_)) {
        if (error)
            *error = QObject::tr("EverFocus: канал %1 вне 1–32").arg(channel_);
        return false;
    }
    const QString key = QString("%1:%2|%3").arg(u.host()).arg(u.port(kPort)).arg(u.userName(QUrl::FullyDecoded));
    {
        std::lock_guard<std::mutex> g(g_m);
        std::shared_ptr<Hub> &h = g_hubs[key];
        if (!h) {
            h = std::make_shared<Hub>();
            h->key = key;
            h->base = baseFromPseudo(u);
        }
        hub_ = h;
    }
    hub_->add(this, channel_);
    return true;
}

// ---------------- Архив ----------------

Playback::~Playback()
{
    quit_ = true;
    if (thread_.joinable())
        thread_.join();
}

bool Playback::start(const QString &pseudoUrl, const std::atomic<bool> *stop, QString *error)
{
    stopFlag = stop;
    const QUrl u(pseudoUrl);
    const QUrlQuery q(u);
    channel_ = u.path().section('/', -1).toInt();
    from_ = q.queryItemValue("from").toLongLong();
    to_ = q.queryItemValue("to").toLongLong();
    if (!maskOf(channel_) || from_ <= 0) {
        if (error)
            *error = QObject::tr("EverFocus: неверный адрес архива");
        return false;
    }
    if (to_ <= from_)
        to_ = from_ + 86400;
    base_ = baseFromPseudo(u);
    origin_ = from_ * 1000; // метка 0 — запрошенный момент: позиция на шкале = from + метка
    hasOrigin_ = true;
    thread_ = std::thread([this] { loop(); });
    return true;
}

void Playback::loop()
{
    IoCtx ctx{0, &quit_};
    QString err;
    const QString sid = registerStream(base_, "Playback.cgi", &ctx, &err);
    if (sid.isEmpty()) {
        fail(err.isEmpty() ? QObject::tr("EverFocus: регистратор не выдал архив (Playback.cgi)")
                           : QObject::tr("EverFocus: нет ответа Playback.cgi (%1)").arg(err));
        return;
    }
    ctx.deadline = av_gettime_relative() + 8 * kSec;
    AVIOContext *io = openHttp(QString("%1/Playback.cgi?cmd=stream_ctrl&stream_id=%2&action=start&camera=%3&start_time=%4")
                                   .arg(base_, sid).arg(maskOf(channel_)).arg(from_),
                               &ctx, &err);
    if (!io) {
        fail(QObject::tr("EverFocus: архив не открылся (%1)").arg(err));
        return;
    }
    Demux dm;
    std::vector<unsigned char> buf(65536);
    bool first = true, any = false;
    qint64 lastSec = 0;
    QString failText;
    while (!quit_.load()) {
        ctx.deadline = av_gettime_relative() + 15 * kSec;
        const int n = avio_read_partial(io, buf.data(), int(buf.size()));
        if (n <= 0) {
            if (!any)
                failText = QObject::tr("EverFocus: нет записи с этого момента");
            break;
        }
        if (!any && buf[0] == '<') {
            failText = QObject::tr("EverFocus: регистратор не дал архив (занят)");
            break;
        }
        any = true;
        const bool go = dm.feed(reinterpret_cast<const char *>(buf.data()), n, [&](const Frame &f) {
            if (f.channel != channel_)
                return true;
            const qint64 sec = f.ms / 1000;
            if (first) {
                first = false;
                // После последней записи регистратор начинает с самой старой — это не то, что просили
                if (sec < from_ - 5) {
                    failText = QObject::tr("EverFocus: нет записи с этого момента");
                    return false;
                }
            }
            if (sec > to_ || (lastSec && sec < lastSec - 60)) // конец периода или ушёл по кругу на старые записи
                return false;
            lastSec = sec;
            push(f.video.constData(), f.video.size(), f.key, f.size, f.ms);
            return true;
        });
        if (!go)
            break;
    }
    avio_closep(&io);
    if (!failText.isEmpty())
        fail(failText);
    else
        end();
}

// ---------------- Шкала суток ----------------

namespace {

// Время первого кадра архива канала с момента t (с), -1 — нет ответа
qint64 probe(const QString &base, int channel, qint64 t, const std::atomic<bool> *stop)
{
    IoCtx ctx{0, stop};
    QString err;
    const QString sid = registerStream(base, "Playback.cgi", &ctx, &err);
    if (sid.isEmpty())
        return -1;
    ctx.deadline = av_gettime_relative() + 6 * kSec;
    AVIOContext *io = openHttp(QString("%1/Playback.cgi?cmd=stream_ctrl&stream_id=%2&action=start&camera=%3&start_time=%4")
                                   .arg(base, sid).arg(maskOf(channel)).arg(t),
                               &ctx, &err);
    if (!io)
        return -1;
    QByteArray d;
    unsigned char buf[4096];
    qint64 result = -1;
    while (d.size() < 256 * 1024) {
        const int n = avio_read_partial(io, buf, sizeof(buf));
        if (n <= 0)
            break;
        d.append(reinterpret_cast<const char *>(buf), n);
        if (d.startsWith('<'))
            break; // занят
        const int i = d.indexOf(QByteArray(kMagic, sizeof(kMagic)));
        if (i >= 0 && d.size() >= i + kHeader) {
            if (uint8_t(d[i + 9]) == 0x20 && uint8_t(d[i + 10]) + 1 == channel) {
                result = be32(d.constData() + i + 14);
                break;
            }
            d.remove(0, i + 1);
        }
    }
    avio_closep(&io);
    if (qEnvironmentVariableIsSet("CAMVIEWER_DEBUG")) {
        fprintf(stderr, "everfocus probe ch%d %s -> %s (%d bytes%s)\n", channel,
                qPrintable(fromDvr(t).toString("HH:mm:ss")),
                result >= 0 ? qPrintable(fromDvr(result).toString("dd.MM HH:mm:ss")) : "-", int(d.size()),
                d.startsWith('<') ? ", отказ" : "");
        fflush(stderr);
    }
    return result;
}

// Пробы по одной: одновременные старты регистратор отклоняет (из четырёх сразу принимает один), отказ — повтор
std::vector<qint64> probeMany(const QString &base, int channel, const std::vector<qint64> &ts, const std::atomic<bool> *stop)
{
    std::vector<qint64> out(ts.size(), -1);
    for (size_t i = 0; i < ts.size() && !(stop && stop->load()); ++i)
        for (int attempt = 0; attempt < 3 && out[i] < 0 && !(stop && stop->load()); ++attempt) {
            if (attempt)
                pause(300, stop);
            out[i] = probe(base, channel, ts[i], stop);
        }
    return out;
}

constexpr qint64 kTol = 15; // запись «есть» в момент t, если первый кадр — в пределах [t-3, t+15]
bool isRec(qint64 t, qint64 f) { return f >= t - 3 && f <= t + kTol; }

// События за сутки (Search.cgi, вход Digest): conditions 1 — тревога, 16 — движение
QVector<QPair<qint64, qint64>> searchEvents(const QString &base, int channel, qint64 from, qint64 to, int conditions,
                                           const std::atomic<bool> *stop)
{
    QVector<QPair<qint64, qint64>> out;
    IoCtx ctx{0, stop};
    QString err;
    QString q = QString("%1/search/Search.cgi?start_time=%2&end_time=%3&camera=%4&conditions=%5&total=400")
                    .arg(base).arg(from).arg(to).arg(maskOf(channel)).arg(conditions);
    if (conditions == 16)
        q += "&grid=0:0:0:0:0:0:0:0:0:0:0:0:0:0:0:0";
    const QByteArray a = httpGet(q, &ctx, &err);
    static const QRegularExpression sidRe("<search_id>([0-9a-fA-F]{32})</search_id>");
    const QString sid = sidRe.match(QString::fromLatin1(a)).captured(1);
    if (sid.isEmpty())
        return out;
    QString b;
    for (int i = 0; i < 30 && !(stop && stop->load()); ++i) {
        pause(500, stop);
        b = QString::fromLatin1(httpGet(QString("%1/search/Search.cgi?search_id=%2").arg(base, sid), &ctx, &err));
        if (b.contains("<progress>100</progress>") || b.contains("<result>-1"))
            break;
    }
    static const QRegularExpression entry("<st>0x([0-9a-fA-F]+)</st><et>0x([0-9a-fA-F]+)</et><cam>0x([0-9a-fA-F]+)</cam>");
    auto it = entry.globalMatch(b);
    while (it.hasNext()) {
        const auto m = it.next();
        if (m.captured(3).toInt(nullptr, 16) + 1 != channel)
            continue;
        const qint64 st = m.captured(1).toLongLong(nullptr, 16), et = m.captured(2).toLongLong(nullptr, 16);
        out.append({st, std::max(et, st + 1)});
    }
    return out;
}

std::mutex g_cacheM;
QHash<QString, QVector<Span>> g_cache; // прошедшие сутки (не меняются, пока не перезапишутся по кругу)

} // namespace

QVector<Span> recordedDay(const DeviceInfo &dev, int channel, const QDate &day, QString *error, const std::atomic<bool> *stop)
{
    QVector<Span> out;
    if (!maskOf(channel))
        return out;
    const QString base = baseOf(dev);
    IoCtx ctx{0, stop};
    QString err;
    // «Сейчас» по часам регистратора (DvrInfo.xml, без входа); нет ответа — часы ПК
    static const QRegularExpression curRe("<cur_time>(\\d+)</cur_time>");
    qint64 now = curRe.match(QString::fromLatin1(httpGet(base + "/DvrInfo.xml", &ctx, &err))).captured(1).toLongLong();
    if (now <= 0)
        now = toDvr(QDateTime::currentDateTime());
    const qint64 d0 = toDvr(QDateTime(day, QTime(0, 0)));
    const qint64 d1 = std::min(d0 + 86400, now - 10);
    if (d1 <= d0)
        return out;
    const bool wholeDay = d1 == d0 + 86400;
    const QString key = QString("%1:%2|%3|%4").arg(dev.host).arg(dev.port).arg(channel).arg(d0);
    if (wholeDay) {
        std::lock_guard<std::mutex> lk(g_cacheM);
        if (g_cache.contains(key))
            return g_cache.value(key);
    }

    // Пробы раз в час и в конце суток
    std::vector<qint64> pts;
    for (qint64 t = d0; t < d1; t += 3600)
        pts.push_back(t);
    pts.push_back(d1);
    const std::vector<qint64> fs = probeMany(base, channel, pts, stop);
    if (stop && stop->load())
        return out;
    if (std::all_of(fs.begin(), fs.end(), [](qint64 f) { return f < 0; })) {
        if (error)
            *error = QObject::tr("EverFocus: регистратор не отдаёт архив (Playback.cgi)");
        return out;
    }
    // Конец записи между lo (запись есть) и hi (нет): уточнение по 4 пробы за раз до ~15 с
    auto findEnd = [&](qint64 lo, qint64 hi) {
        while (hi - lo > kTol && !(stop && stop->load())) {
            std::vector<qint64> mid;
            for (int i = 1; i <= 4; ++i)
                mid.push_back(lo + (hi - lo) * i / 5);
            const std::vector<qint64> fm = probeMany(base, channel, mid, stop);
            qint64 nlo = lo, nhi = hi;
            for (size_t i = 0; i < mid.size(); ++i) {
                if (isRec(mid[i], fm[i])) {
                    nlo = mid[i];
                } else {
                    nhi = mid[i];
                    break;
                }
            }
            if (nlo == lo && nhi == hi)
                break;
            lo = nlo;
            hi = nhi;
        }
        return lo;
    };
    QVector<QPair<qint64, qint64>> rec;
    qint64 cur = -1, lastRec = -1, pend = -1; // начало текущего отрезка, последний момент «есть», начало следующего
    for (size_t i = 0; i < pts.size(); ++i) {
        const qint64 p = pts[i], f = fs[i];
        if (cur < 0 && pend >= 0 && pend <= p) { // запись началась между пробами (точное время — из пробы в дыре)
            cur = lastRec = pend;
            pend = -1;
        }
        if (isRec(p, f)) {
            if (cur < 0)
                cur = p;
            lastRec = p;
            continue;
        }
        if (cur >= 0) { // запись шла, в p её нет — конец между lastRec и p
            rec.append({cur, findEnd(lastRec, p)});
            cur = -1;
        }
        if (f > p + kTol && f < d1)
            pend = f; // дыра: следующая запись начинается в f
        else if (f >= 0 && f < p - 3)
            break; // после p записи нет (регистратор ушёл на самую старую)
    }
    if (cur >= 0)
        rec.append({cur, d1});
    for (const auto &r : rec)
        if (r.second > r.first)
            out.append({fromDvr(r.first), fromDvr(r.second), Span::Record});

    // События (Search.cgi) на шкалу не берём: 16.11.2026 после поиска за сутки (программа, с входом) HTTP регистратора
    // не отвечал ~8 минут — ни архив, ни живое видео, ни веб-интерфейс. Веб-интерфейс ищет только по часу.
    // searchEvents оставлен для проверки по часу (devtest), в программе не вызывается.
    if (qEnvironmentVariableIsSet("CAMVIEWER_EF_EVENTS")) {
        for (qint64 h = d0; h < d1 && !(stop && stop->load()); h += 3600)
            for (int cond : {1, 16})
                for (const auto &e : searchEvents(base, channel, h, std::min(h + 3600, d1), cond, stop))
                    out.append({fromDvr(e.first), fromDvr(e.second), cond == 1 ? Span::Alarm : Span::Motion});
    }

    if (wholeDay && !(stop && stop->load())) {
        std::lock_guard<std::mutex> lk(g_cacheM);
        g_cache.insert(key, out);
    }
    return out;
}

} // namespace Everfocus
