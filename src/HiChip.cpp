#include "HiChip.h"

#include <QRegularExpression>
#include <QUrl>
#include <QUrlQuery>
#include <algorithm>
#include <chrono>
#include <cstring>


extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
}

#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 28, 100) // FFmpeg 5.1: AVChannelLayout
#define FF_HAS_CH_LAYOUT 1
#else
#define FF_HAS_CH_LAYOUT 0
#endif

namespace HiChip {
namespace {

constexpr size_t kMaxBuffered = 8 * 1024 * 1024; // видео впрок: дальше ждём, пока FFmpeg прочитает
constexpr quint32 kMaxFrame = 4 * 1024 * 1024;

int interruptCb(void *opaque)
{
    auto *flags = static_cast<const std::atomic<bool> *const *>(opaque);
    return (flags[0] && flags[0]->load()) || (flags[1] && flags[1]->load());
}

// Открыть адрес HTTP (логин и пароль — в адресе: FFmpeg сам выберет Basic или Digest; в журнал адрес не пишется)
struct HttpReader {
    AVIOContext *io = nullptr;
    const std::atomic<bool> *flags[2] = {nullptr, nullptr};
    int open(const QString &url, int timeoutMs)
    {
        AVIOInterruptCB cb{&interruptCb, flags};
        AVDictionary *o = nullptr;
        av_dict_set(&o, "timeout", QByteArray::number(qint64(timeoutMs) * 1000).constData(), 0);
        av_dict_set(&o, "user_agent", "DNO.CAM Viewer", 0);
        av_dict_set(&o, "reconnect", "0", 0);
        const int r = avio_open2(&io, url.toUtf8().constData(), AVIO_FLAG_READ, &cb, &o);
        av_dict_free(&o);
        return r;
    }
    ~HttpReader()
    {
        if (io)
            avio_closep(&io);
    }
};

QString errText(int r)
{
    if (r == AVERROR_HTTP_UNAUTHORIZED || r == AVERROR_HTTP_FORBIDDEN)
        return QObject::tr("CamHi: неверный логин или пароль (карта памяти)");
    if (r == AVERROR(ETIMEDOUT) || r == AVERROR_EXIT)
        return QObject::tr("CamHi: нет ответа от камеры");
    char buf[128] = {0};
    av_strerror(r, buf, sizeof(buf));
    return QObject::tr("CamHi: %1").arg(QString::fromLocal8Bit(buf));
}

QString baseUrl(const QString &host, int port, const QString &user, const QString &pass)
{
    QUrl u;
    u.setScheme("http");
    u.setHost(host);
    u.setPort(port);
    u.setUserName(user);
    u.setPassword(pass);
    return u.toString(QUrl::FullyEncoded);
}

// Список ссылок страницы каталога (веб-сервер камеры): имена папок — с «/» на конце
QStringList listing(const QString &base, const QString &path, int *status, const std::atomic<bool> *stop)
{
    HttpReader r;
    r.flags[0] = stop;
    *status = r.open(base + path, 8000);
    if (*status < 0)
        return {};
    QByteArray html;
    unsigned char buf[16384];
    int n;
    while ((n = avio_read(r.io, buf, sizeof(buf))) > 0 && html.size() < 4 * 1024 * 1024)
        html.append(reinterpret_cast<const char *>(buf), n);
    static const QRegularExpression href("<a\\s+href=\"([^\"]+)\"", QRegularExpression::CaseInsensitiveOption);
    QStringList out;
    for (auto it = href.globalMatch(QString::fromUtf8(html)); it.hasNext();) {
        QString name = it.next().captured(1);
        if (name.startsWith(path) && name != path)
            name = name.mid(path.size()); // ссылка абсолютная
        else if (name.startsWith('/') || name.startsWith('?') || name.startsWith("..") || name.contains("/.."))
            continue;
        if (!name.isEmpty() && !out.contains(name))
            out << name;
    }
    *status = 0;
    return out;
}

quint32 le32(const char *p)
{
    return quint32(quint8(p[0])) | quint32(quint8(p[1])) << 8 | quint32(quint8(p[2])) << 16 | quint32(quint8(p[3])) << 24;
}

// Есть ли в кадре ключевой NAL (IDR / параметры), Annex B
bool isKey(const char *p, int n, bool hevc)
{
    for (int i = 0; i + 3 < n; ++i) {
        if (p[i] != 0 || p[i + 1] != 0)
            continue;
        int h = -1;
        if (p[i + 2] == 1)
            h = i + 3;
        else if (p[i + 2] == 0 && i + 4 < n && p[i + 3] == 1)
            h = i + 4;
        if (h < 0 || h >= n)
            continue;
        const int t = hevc ? (quint8(p[h]) >> 1) & 0x3F : quint8(p[h]) & 0x1F;
        if (hevc ? (t == 19 || t == 20 || t == 32 || t == 33) : (t == 5 || t == 7))
            return true;
        i = h;
    }
    return false;
}

} // namespace

int webPort(const DeviceInfo &d) { return d.port > 0 ? d.port : 80; }

QVector<File> recordedDay(const DeviceInfo &d, const QDate &day, QString *error, const std::atomic<bool> *stop)
{
    QVector<File> out;
    const QString base = baseUrl(d.host, webPort(d), d.user, d.password);
    const QString dayPath = "/sd/" + day.toString("yyyyMMdd") + "/";
    int st = 0;
    const QStringList dirs = listing(base, dayPath, &st, stop);
    if (st == AVERROR_HTTP_NOT_FOUND)
        return out; // папки дня нет — записей нет
    if (st < 0) {
        if (error)
            *error = errText(st);
        return out;
    }
    static const QRegularExpression re("^([A-Z])(\\d{6})_(\\d{6})_(\\d{6})\\.(264|265)$");
    for (const QString &dir : dirs) {
        if (!dir.startsWith("record") || !dir.endsWith('/'))
            continue;
        const QStringList files = listing(base, dayPath + dir, &st, stop);
        if (stop && stop->load())
            return {};
        for (const QString &f : files) {
            const auto m = re.match(f);
            if (!m.hasMatch())
                continue;
            File x;
            const QDate fd = QDate::fromString("20" + m.captured(2), "yyyyMMdd");
            const QTime a = QTime::fromString(m.captured(3), "HHmmss"), b = QTime::fromString(m.captured(4), "HHmmss");
            if (!fd.isValid() || !a.isValid() || !b.isValid())
                continue;
            x.start = QDateTime(fd, a);
            x.end = QDateTime(b < a ? fd.addDays(1) : fd, b);
            x.alarm = m.captured(1) == "A";
            x.path = dayPath + dir + f;
            out.push_back(x);
        }
    }
    std::sort(out.begin(), out.end(), [](const File &a, const File &b) { return a.start < b.start; });
    return out;
}

bool isPseudo(const QString &url) { return url.startsWith("hichip://"); }

QString archiveUrl(const DeviceInfo &d, int channel, const QDateTime &from, const QDateTime &to)
{
    QUrl u;
    u.setScheme("hichip");
    u.setHost(d.host);
    u.setPort(webPort(d));
    u.setUserName(d.user);
    u.setPassword(d.password);
    u.setPath(QString("/archive/%1").arg(channel));
    QUrlQuery q;
    q.addQueryItem("from", QString::number(from.toSecsSinceEpoch()));
    q.addQueryItem("to", QString::number(to.toSecsSinceEpoch()));
    u.setQuery(q);
    return u.toString(QUrl::FullyEncoded);
}

// ---------------- Воспроизведение ----------------

Playback::~Playback()
{
    quit_ = true;
    cv_.notify_all();
    if (thread_.joinable())
        thread_.join();
    closeMuxer();
}

bool Playback::start(const QString &pseudoUrl, const std::atomic<bool> *stop, QString *error)
{
    stopFlag = stop;
    const QUrl u(pseudoUrl);
    const QUrlQuery q(u);
    from_ = QDateTime::fromSecsSinceEpoch(q.queryItemValue("from").toLongLong());
    to_ = QDateTime::fromSecsSinceEpoch(q.queryItemValue("to").toLongLong());
    if (!to_.isValid() || to_ <= from_)
        to_ = from_.addDays(1);
    DeviceInfo d;
    d.host = u.host();
    d.port = u.port(80);
    d.user = u.userName(QUrl::FullyDecoded);
    d.password = u.password(QUrl::FullyDecoded);
    base_ = baseUrl(d.host, d.port, d.user, d.password);
    QString err;
    QVector<File> all;
    // Файл, начатый до полуночи, лежит в папке предыдущего дня
    for (QDate day = from_.date().addDays(from_.time() < QTime(1, 0) ? -1 : 0);
         day <= to_.date() && day <= from_.date().addDays(1); day = day.addDays(1)) {
        for (const File &f : recordedDay(d, day, &err, stop))
            if (f.end > from_ && f.start < to_)
                all.push_back(f);
        if (stop && stop->load())
            return false;
    }
    for (const File &f : all)
        if (!f.alarm)
            files_.push_back(f);
    // Файлы тревоги — только там, где нет записи по расписанию (обычно они повторяют её отрезок)
    for (const File &f : all) {
        if (!f.alarm)
            continue;
        const bool covered = std::any_of(files_.begin(), files_.end(),
                                         [&](const File &p) { return !p.alarm && p.start <= f.start && p.end >= f.end; });
        if (!covered)
            files_.push_back(f);
    }
    std::sort(files_.begin(), files_.end(), [](const File &a, const File &b) { return a.start < b.start; });
    if (files_.isEmpty()) {
        if (error)
            *error = err.isEmpty() ? QObject::tr("CamHi: нет записи с этого момента") : err;
        return false;
    }
    thread_ = std::thread([this] { loop(); });
    return true;
}

void Playback::loop()
{
    for (int i = 0; i < files_.size() && !quit_; ++i) {
        const File &f = files_[i];
        // Первый файл — с нужного места внутри него
        const qint64 skip = i == 0 && from_ > f.start ? f.start.msecsTo(from_) : 0;
        if (!fetch(f, skip))
            break;
    }
    if (!quit_ && !header_ && !pending_.isEmpty()) // короткая запись без звука: заголовок так и не записали
        openMuxer();
    if (oc_ && header_ && !quit_)
        av_write_trailer(oc_);
    std::lock_guard<std::mutex> lk(m_);
    ended_ = true;
    cv_.notify_all();
}

bool Playback::fetch(const File &f, qint64 skipMs)
{
    HttpReader r;
    r.flags[0] = &quit_;
    r.flags[1] = stopFlag;
    if (r.open(base_ + f.path, 10000) < 0)
        return !quit_; // файл не открылся (удалили при перезаписи) — следующий
    buf_.clear();
    bufPos_ = 0;
    baseTs_ = -1;
    fileCodec_ = f.path.endsWith(".265") ? "hevc" : "h264";
    const qint64 fileStartMs = f.start.toMSecsSinceEpoch();
    bool done = false;
    unsigned char chunk[65536];
    int n;
    while (!done && !quit_ && (n = avio_read(r.io, chunk, sizeof(chunk))) > 0) {
        buf_.append(reinterpret_cast<const char *>(chunk), n);
        parse(fileStartMs, skipMs, &done);
    }
    return !done && !quit_;
}

// Разбор контейнера: HXVS/HXVT — заголовок файла, HXVF — видео, HXAF — звук, прочее — поиск следующей метки
void Playback::parse(qint64 fileStartMs, qint64 skipMs, bool *done)
{
    while (!*done && buf_.size() - bufPos_ >= 16) {
        const char *p = buf_.constData() + bufPos_;
        if (!std::memcmp(p, "HXVS", 4) || !std::memcmp(p, "HXVT", 4)) {
            fileCodec_ = p[3] == 'T' ? "hevc" : "h264";
            bufPos_ += 16;
            continue;
        }
        const bool video = !std::memcmp(p, "HXVF", 4);
        if (video || !std::memcmp(p, "HXAF", 4)) {
            const quint32 size = le32(p + 4);
            if (size > kMaxFrame) { // не метка, а совпадение внутри данных
                ++bufPos_;
                continue;
            }
            if (quint32(buf_.size() - bufPos_) < 16 + size)
                break; // кадр ещё не докачан
            if (video)
                frame(p + 16, int(size), le32(p + 8), fileStartMs, skipMs, done);
            else if (size > 4) // 4 байта подзаголовка (00 01 50 00), дальше G.711 a-law 8 кГц
                audio(p + 20, int(size) - 4, le32(p + 8), fileStartMs);
            bufPos_ += 16 + int(size);
            continue;
        }
        // Индекс в конце файла и прочее — ищем следующую метку «HX»
        const int next = buf_.indexOf("HX", bufPos_ + 1);
        if (next < 0) {
            bufPos_ = buf_.size() - 1;
            break;
        }
        bufPos_ = next;
    }
    if (bufPos_ > (1 << 20)) { // не держать скачанное
        buf_.remove(0, bufPos_);
        bufPos_ = 0;
    }
}

void Playback::frame(const char *p, int n, quint32 ts, qint64 fileStartMs, qint64 skipMs, bool *done)
{
    if (baseTs_ < 0)
        baseTs_ = ts;
    const qint64 rel = relMs(ts);
    const qint64 abs = fileStartMs + rel;
    if (abs > to_.toMSecsSinceEpoch()) {
        *done = true; // конец запрошенного периода
        return;
    }
    const bool key = isKey(p, n, fileCodec_ == "hevc");
    if (!started_) {
        // Начинаем с ключевого кадра не раньше нужного места
        if (rel < skipMs || !key)
            return;
        started_ = true;
    }
    Pkt pk;
    pk.data = QByteArray(p, n);
    pk.pts = abs - from_.toMSecsSinceEpoch();
    pk.key = key;
    emitPkt(pk);
}

void Playback::audio(const char *p, int n, quint32 ts, qint64 fileStartMs)
{
    sawAudio_ = true;
    if (!started_ || baseTs_ < 0)
        return; // звук до первого показанного кадра не нужен
    Pkt pk;
    pk.audio = true;
    pk.data = QByteArray(p, n);
    pk.pts = fileStartMs + relMs(ts) - from_.toMSecsSinceEpoch();
    emitPkt(pk);
}

// До заголовка копим кадры: поток звука объявляется, только если звук в записи есть (иначе FFmpeg ждал бы его)
void Playback::emitPkt(Pkt pk)
{
    if (!header_) {
        pending_.push_back(std::move(pk));
        int videoFrames = 0;
        for (const Pkt &x : pending_)
            videoFrames += x.audio ? 0 : 1;
        if (!sawAudio_ && videoFrames < 25)
            return;
        if (!openMuxer())
            return;
        for (const Pkt &x : pending_)
            writePkt(x);
        pending_.clear();
        return;
    }
    writePkt(pk);
}

#if LIBAVFORMAT_VERSION_MAJOR >= 61
static int muxWriteCb(void *opaque, const uint8_t *buf, int size)
#else
static int muxWriteCb(void *opaque, uint8_t *buf, int size)
#endif
{
    return static_cast<Playback *>(opaque)->write(buf, size);
}

bool Playback::openMuxer()
{
    if (avformat_alloc_output_context2(&oc_, nullptr, "nut", nullptr) < 0 || !oc_)
        return false;
    AVStream *v = avformat_new_stream(oc_, nullptr);
    v->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    v->codecpar->codec_id = fileCodec_ == "hevc" ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264;
    v->time_base = AVRational{1, 1000};
    vIdx_ = v->index;
    // Размер кадра (мультиплексор без него не пишет заголовок) — из SPS первого ключевого кадра, парсером FFmpeg
    for (const Pkt &x : pending_) {
        if (x.audio || !x.key)
            continue;
        AVCodecParserContext *pc = av_parser_init(v->codecpar->codec_id);
        AVCodecContext *cc = avcodec_alloc_context3(nullptr);
        if (pc && cc) {
            uint8_t *out = nullptr;
            int outSize = 0;
            QByteArray data = x.data;
            data.append(QByteArray(AV_INPUT_BUFFER_PADDING_SIZE, '\0'));
            av_parser_parse2(pc, cc, &out, &outSize, reinterpret_cast<const uint8_t *>(data.constData()), x.data.size(),
                             AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
            v->codecpar->width = pc->width > 0 ? pc->width : cc->width;
            v->codecpar->height = pc->height > 0 ? pc->height : cc->height;
        }
        av_parser_close(pc);
        avcodec_free_context(&cc);
        break;
    }
    if (v->codecpar->width <= 0 || v->codecpar->height <= 0) { // не разобрали — условный размер, декодер узнает настоящий
        v->codecpar->width = 1920;
        v->codecpar->height = 1080;
    }
    if (sawAudio_) {
        AVStream *a = avformat_new_stream(oc_, nullptr);
        a->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
        a->codecpar->codec_id = AV_CODEC_ID_PCM_ALAW;
        a->codecpar->sample_rate = 8000;
#if FF_HAS_CH_LAYOUT
        av_channel_layout_default(&a->codecpar->ch_layout, 1);
#else
        a->codecpar->channels = 1;
        a->codecpar->channel_layout = AV_CH_LAYOUT_MONO;
#endif
        a->codecpar->bits_per_coded_sample = 8;
        a->codecpar->block_align = 1;
        a->time_base = AVRational{1, 1000};
        aIdx_ = a->index;
    }
    const int ioSize = 32 * 1024;
    oc_->pb = avio_alloc_context(static_cast<unsigned char *>(av_malloc(ioSize)), ioSize, 1, this, nullptr, muxWriteCb, nullptr);
    oc_->flags |= AVFMT_FLAG_CUSTOM_IO;
    if (avformat_write_header(oc_, nullptr) < 0) {
        closeMuxer();
        return false;
    }
    avio_flush(oc_->pb);
    std::lock_guard<std::mutex> lk(m_);
    header_ = true;
    cv_.notify_all();
    return true;
}

void Playback::writePkt(const Pkt &pk)
{
    if (!oc_ || (pk.audio && aIdx_ < 0))
        return;
    const int s = pk.audio ? 1 : 0;
    qint64 pts = std::max<qint64>(0, pk.pts);
    if (pts <= lastPts_[s])
        pts = lastPts_[s] + 1; // метки по потоку только растут (одинаковые мс у соседних кадров)
    lastPts_[s] = pts;
    AVPacket *pkt = av_packet_alloc();
    if (av_new_packet(pkt, pk.data.size()) < 0) {
        av_packet_free(&pkt);
        return;
    }
    std::memcpy(pkt->data, pk.data.constData(), size_t(pk.data.size()));
    pkt->stream_index = pk.audio ? aIdx_ : vIdx_;
    pkt->pts = pkt->dts = av_rescale_q(pts, AVRational{1, 1000}, oc_->streams[pkt->stream_index]->time_base);
    if (pk.audio)
        pkt->duration = av_rescale_q(qint64(pk.data.size()) / 8, AVRational{1, 1000}, oc_->streams[pkt->stream_index]->time_base);
    if (pk.key)
        pkt->flags |= AV_PKT_FLAG_KEY;
    av_write_frame(oc_, pkt);
    av_packet_free(&pkt);
    avio_flush(oc_->pb);
}

void Playback::closeMuxer()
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

int Playback::write(const uint8_t *buf, int size)
{
    std::unique_lock<std::mutex> lk(m_);
    // FFmpeg читает в темпе воспроизведения — не качаем впрок больше kMaxBuffered
    while (es_.size() > kMaxBuffered && !quit_ && !(stopFlag && stopFlag->load()))
        cv_.wait_for(lk, std::chrono::milliseconds(100));
    if (quit_ || (stopFlag && stopFlag->load()))
        return AVERROR_EXIT;
    es_.insert(es_.end(), buf, buf + size);
    cv_.notify_all();
    return size;
}

bool Playback::waitHeader(int timeoutMs, const std::atomic<bool> *stop)
{
    std::unique_lock<std::mutex> lk(m_);
    for (int waited = 0; waited < timeoutMs; waited += 100) {
        if (header_)
            return true;
        if (ended_ || (stop && stop->load()))
            break;
        cv_.wait_for(lk, std::chrono::milliseconds(100));
    }
    return header_;
}

int Playback::read(uint8_t *buf, int size, const std::atomic<bool> *stop)
{
    std::unique_lock<std::mutex> lk(m_);
    for (int waited = 0; es_.empty(); waited += 100) {
        if (ended_ || (stop && stop->load()) || waited > 20000)
            return AVERROR_EOF;
        cv_.wait_for(lk, std::chrono::milliseconds(100));
    }
    const int n = int(std::min<size_t>(size_t(size), es_.size()));
    std::copy(es_.begin(), es_.begin() + n, buf);
    es_.erase(es_.begin(), es_.begin() + n);
    cv_.notify_all(); // место освободилось
    return n;
}

} // namespace HiChip
