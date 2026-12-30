#include "HttpAudio.h"

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/time.h>
}

#include <QRegularExpression>
#include <QStringList>
#include <QUrl>

#include <algorithm>

#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

namespace {

struct Io {
    const std::atomic<bool> *quit;
    const std::function<bool()> *keep;
    int64_t deadline;
};

int interruptCb(void *opaque)
{
    auto *c = static_cast<Io *>(opaque);
    return c->quit->load() || (c->keep && !(*c->keep)()) || av_gettime_relative() > c->deadline;
}

// Адреса звука у прошивок разные; порядок — от самых распространённых. Перед ними пробуются адреса,
// найденные на страницах камеры (pageCandidates)
const char *const kPaths[] = {"/cgi/audio/audio.cgi", "/audio.cgi", "/goform/audio", "/goform/audio2",
                              "/cgi/audio/transmit.cgi", "/audio.wav", "/cgi-bin/audio.cgi",
                              "/axis-cgi/audio/receive.cgi"};

QString avErr(int e)
{
    char b[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(e, b, sizeof(b));
    return QString::fromUtf8(b);
}

// Начало ответа для журнала: текст как есть (страница ошибки), иначе байты в hex
QString preview(const QByteArray &d)
{
    bool text = !d.isEmpty();
    for (char c : d)
        if ((c < 0x20 && c != '\r' && c != '\n' && c != '\t') || c == 0x7f)
            text = false;
    if (text)
        return "«" + QString::fromLatin1(d).simplified().left(40) + "»";
    return QString::fromLatin1(d.left(16).toHex(' '));
}

std::mutex g_m;
std::map<std::string, std::pair<QString, int64_t>> g_cache; // хост:порт → (путь или "", когда проверяли)

std::string keyOf(const QUrl &u)
{
    return QString("%1:%2").arg(u.host()).arg(u.port(80)).toStdString();
}

// ---- Звук кусками multipart/x-mixed-replace (TRENDnet TV-IP1xx: /cgi/audio/audio.cgi, граница --myboundary) ----
// Части склеиваются в непрерывный поток (заголовок WAV внутри части отбрасывается), поверх — «сырой» демуксер.
struct Multipart {
    AVIOContext *in = nullptr;  // подключение HTTP
    AVIOContext *out = nullptr; // то, что читает демуксер
    QByteArray bline;           // строка границы, как пришла («--myboundary»)
    QByteArray buf;             // принято, но ещё не разобрано
    QByteArray ready;           // звук для демуксера
    QByteArray type;            // Content-Type последней части
    int hdr = 0, lenOff = -1;   // свой заголовок части camserv (TRENDnet): длина и где в нём длина звука

    ~Multipart()
    {
        if (out) {
            av_freep(&out->buffer);
            avio_context_free(&out);
        }
        avio_closep(&in);
    }
    bool fill()
    {
        unsigned char b[4096];
        const int n = avio_read_partial(in, b, sizeof(b));
        if (n <= 0)
            return false;
        buf.append(reinterpret_cast<const char *>(b), n);
        return true;
    }
    bool line(QByteArray *l)
    {
        int i;
        while ((i = buf.indexOf('\n')) < 0) {
            if (buf.size() > 8192 || !fill())
                return false;
        }
        *l = buf.left(i).trimmed();
        buf.remove(0, i + 1);
        return true;
    }
    // Следующая часть: заголовки + данные
    bool part(QByteArray *data)
    {
        QByteArray l;
        for (int i = 0;; ++i) { // до строки границы
            if (!line(&l) || i > 50)
                return false;
            if (l.startsWith("--")) {
                if (bline.isEmpty())
                    bline = l;
                if (l.startsWith(bline))
                    break;
            }
        }
        int len = -1;
        type.clear();
        for (int i = 0;; ++i) {
            if (!line(&l) || i > 30)
                return false;
            if (l.isEmpty())
                break;
            const int c = l.indexOf(':');
            const QByteArray k = l.left(c).trimmed().toLower(), v = l.mid(c + 1).trimmed();
            if (k == "content-type")
                type = v.toLower();
            else if (k == "content-length")
                len = v.toInt();
        }
        if (len >= 0 && len < 4 * 1024 * 1024) {
            while (buf.size() < len)
                if (!fill())
                    return false;
            *data = buf.left(len);
            buf.remove(0, len);
        } else { // без длины — до следующей границы
            int i;
            while ((i = buf.indexOf("\n" + bline)) < 0) {
                if (buf.size() > 4 * 1024 * 1024 || !fill())
                    return false;
            }
            int end = i;
            if (end > 0 && buf[end - 1] == '\r')
                --end;
            *data = buf.left(end);
            buf.remove(0, i + 1);
        }
        return true;
    }
    static int readCb(void *opaque, uint8_t *dst, int size)
    {
        auto *m = static_cast<Multipart *>(opaque);
        while (m->ready.isEmpty()) {
            QByteArray d;
            if (!m->part(&d))
                return AVERROR_EOF;
            m->ready = m->hdr > 0 ? m->stripHdr(d) : stripWav(d, nullptr);
        }
        const int n = std::min(size, int(m->ready.size()));
        std::memcpy(dst, m->ready.constData(), size_t(n));
        m->ready.remove(0, n);
        return n;
    }
    // Часть camserv (TRENDnet TV-IP1xx, без Content-Type): двоичный заголовок, в нём поле uint32 LE = длина звука
    // после заголовка (у TV-IP121W: 28 байт, длина 3840 по смещению 4, дальше код 0x41 и время Unix).
    // Ищем такое поле в первых 32 байтах; найдено — запоминаем длину заголовка.
    bool findHdr(const QByteArray &d)
    {
        const auto *p = reinterpret_cast<const unsigned char *>(d.constData());
        for (int off = 0; off + 4 <= 32 && off + 4 <= d.size(); off += 4) {
            const int64_t v = AV_RL32(p + off);
            const int64_t h = d.size() - v;
            if (v > 0 && h >= off + 4 && h >= 8 && h <= 64) {
                hdr = int(h);
                lenOff = off;
                return true;
            }
        }
        return false;
    }
    QByteArray stripHdr(const QByteArray &d) const
    {
        if (d.size() < hdr)
            return {};
        const auto *p = reinterpret_cast<const unsigned char *>(d.constData());
        const int64_t v = AV_RL32(p + lenOff);
        // Длина из заголовка совпадает с остатком — берём её; иначе всё после заголовка
        return d.mid(hdr, v > 0 && v <= d.size() - hdr ? int(v) : -1);
    }
    // Часть с заголовком WAV: данные после «data»; fmt — параметры (tag, каналы, частота, бит)
    static QByteArray stripWav(const QByteArray &d, int fmt[4])
    {
        if (d.size() < 12 || !d.startsWith("RIFF") || d.mid(8, 4) != "WAVE")
            return d;
        const auto *p = reinterpret_cast<const unsigned char *>(d.constData());
        int pos = 12;
        while (pos + 8 <= d.size()) {
            const QByteArray id = d.mid(pos, 4);
            const int size = int(AV_RL32(p + pos + 4));
            if (id == "fmt " && fmt && pos + 24 <= d.size()) {
                fmt[0] = AV_RL16(p + pos + 8);
                fmt[1] = AV_RL16(p + pos + 10);
                fmt[2] = int(AV_RL32(p + pos + 12));
                fmt[3] = AV_RL16(p + pos + 22);
            }
            if (id == "data")
                return d.mid(pos + 8);
            if (size < 0 || size > d.size())
                break;
            pos += 8 + size + (size & 1);
        }
        return {};
    }
};

// Параметр из Content-Type: «audio/l16; rate=8000; channels=1»
int typeParam(const QByteArray &type, const char *name, int def)
{
    const QRegularExpression re(QString("%1\\s*=\\s*(\\d+)").arg(name), QRegularExpression::CaseInsensitiveOption);
    const auto m = re.match(QString::fromLatin1(type));
    return m.hasMatch() ? m.captured(1).toInt() : def;
}

// pb уже открыт, head — прочитанное начало ответа (начинается с «--»). Владение pb переходит сюда.
AVFormatContext *openMultipart(AVIOContext *pb, const QByteArray &head, const AVIOInterruptCB &cb, QString *why)
{
    auto *m = new Multipart;
    m->in = pb;
    m->buf = head;
    QByteArray first;
    if (!m->part(&first)) {
        *why = "multipart: не удалось разобрать часть";
        delete m;
        return nullptr;
    }
    int fmt[4] = {-1, 0, 0, 0};
    QByteArray data = Multipart::stripWav(first, fmt);
    const QByteArray &t = m->type;
    int rate = typeParam(t, "rate", 8000), ch = typeParam(t, "channels", 1);
    const char *raw = nullptr;
    QByteArray extra; // доп. параметр демуксера (G.726: бит на отсчёт)
    if (fmt[0] < 0 && t.isEmpty() && !first.startsWith("RIFF") && m->findHdr(first)) {
        // camserv: PCM 16 бит, 8 кГц, моно. Порядок байт — по данным: у тихого и среднего звука старший байт
        // отсчёта почти всегда близок к 0x00 или 0xFF
        data = m->stripHdr(first);
        int near[2] = {0, 0};
        for (int i = 0; i + 1 < data.size(); i += 2)
            for (int k = 0; k < 2; ++k) {
                const auto b = static_cast<unsigned char>(data[i + k]);
                near[k] += b <= 0x0f || b >= 0xf0;
            }
        raw = near[0] > near[1] ? "s16be" : "s16le";
        rate = 8000;
        ch = 1;
    } else if (fmt[0] >= 0) { // в части — WAV
        rate = fmt[2];
        ch = fmt[1];
        if (fmt[0] == 1 && fmt[3] == 16)
            raw = "s16le";
        else if (fmt[0] == 1 && fmt[3] == 8)
            raw = "u8";
        else if (fmt[0] == 6)
            raw = "alaw";
        else if (fmt[0] == 7)
            raw = "mulaw";
        else if (fmt[0] == 0x45 || fmt[0] == 0x64) { // G.726
            raw = "g726le";
            extra = QByteArray::number(fmt[3] >= 2 && fmt[3] <= 5 ? fmt[3] : 4);
        }
    } else if (t.contains("basic") || t.contains("mulaw") || t.contains("pcmu") || t.contains("ulaw")) {
        raw = "mulaw";
    } else if (t.contains("alaw") || t.contains("pcma")) {
        raw = "alaw";
    } else if (t.contains("l16")) {
        raw = "s16be";
    } else if (t.contains("l8")) {
        raw = "u8";
    } else if (t.contains("g726")) {
        raw = "g726";
        extra = QByteArray::number(std::max(2, std::min(5, typeParam(t, "bitrate", 32000) / 8000)));
    }
    if (!raw || ch < 1 || ch > 2 || rate < 4000 || rate > 96000) {
        *why = QString("multipart: Content-Type «%1», WAV-кодек %2, часть %3 байт, начало: %4")
                   .arg(QString::fromLatin1(t)).arg(fmt[0]).arg(first.size()).arg(preview(first.left(16)));
        delete m;
        return nullptr;
    }
    m->ready = data;
    const int ioSize = 4096;
    m->out = avio_alloc_context(static_cast<unsigned char *>(av_malloc(ioSize)), ioSize, 0, m, &Multipart::readCb,
                                nullptr, nullptr);
#if LIBAVFORMAT_VERSION_MAJOR >= 59
    const AVInputFormat *ifmt = av_find_input_format(raw);
#else
    AVInputFormat *ifmt = av_find_input_format(raw);
#endif
    AVFormatContext *f = avformat_alloc_context();
    f->interrupt_callback = cb;
    f->pb = m->out;
    f->flags |= AVFMT_FLAG_CUSTOM_IO;
    f->opaque = m; // освобождает closeAudio
    AVDictionary *o = nullptr;
    av_dict_set(&o, "sample_rate", QByteArray::number(rate).constData(), 0);
    av_dict_set(&o, "ch_layout", ch == 2 ? "stereo" : "mono", 0);
    av_dict_set(&o, "channels", QByteArray::number(ch).constData(), 0);
    if (!extra.isEmpty())
        av_dict_set(&o, "code_size", extra.constData(), 0);
    const int ret = ifmt ? avformat_open_input(&f, "", ifmt, &o) : AVERROR_DEMUXER_NOT_FOUND;
    av_dict_free(&o);
    if (ret < 0) {
        if (!ifmt)
            avformat_free_context(f);
        *why = QString("multipart (%1): %2").arg(raw, avErr(ret));
        delete m;
        return nullptr;
    }
    return f;
}

void closeAudio(AVFormatContext **f)
{
    if (!*f)
        return;
    auto *mp = static_cast<Multipart *>((*f)->opaque);
    AVIOContext *own = !mp && ((*f)->flags & AVFMT_FLAG_CUSTOM_IO) ? (*f)->pb : nullptr;
    avformat_close_input(f);
    if (own)
        avio_closep(&own);
    delete mp;
}

// WAV PCM / A-law / μ-law: заголовок разбираем сами и читаем данные «сырым» демуксером. Обычный демуксер WAV перед
// стартом читает 64 КБ, проверяя, нет ли внутри S/PDIF, — для звука 8 кГц это 4 с ожидания при каждом подключении.
// Возврат: контекст; nullptr и *notWav = true — это не WAV (открыть обычным способом).
AVFormatContext *openWav(const QByteArray &url, Io *io, bool *notWav, QString *why)
{
    *notWav = false;
    AVIOInterruptCB cb{interruptCb, io};
    AVDictionary *o = nullptr;
    av_dict_set(&o, "rw_timeout", "8000000", 0);
    av_dict_set(&o, "seekable", "0", 0);
    AVIOContext *pb = nullptr;
    const int r = avio_open2(&pb, url.constData(), AVIO_FLAG_READ, &cb, &o);
    av_dict_free(&o);
    if (r < 0) { // нет такого адреса / нет доступа
        *why = avErr(r);
        return nullptr;
    }
    auto fail = [&pb](bool other, bool *flag) -> AVFormatContext * {
        avio_closep(&pb);
        *flag = other;
        return nullptr;
    };
    unsigned char head[12] = {};
    const int got = avio_read(pb, head, sizeof(head));
    if (got >= 2 && head[0] == '-' && head[1] == '-') { // куски multipart
        AVIOContext *own = pb;
        pb = nullptr;
        return openMultipart(own, QByteArray(reinterpret_cast<const char *>(head), got), cb, why);
    }
    if (got < int(sizeof(head)) || AV_RL32(head) != MKTAG('R', 'I', 'F', 'F') || AV_RL32(head + 8) != MKTAG('W', 'A', 'V', 'E')) {
        *why = QStringLiteral("ответ не WAV: ") + preview(QByteArray(reinterpret_cast<const char *>(head), std::max(0, got)));
        if (got <= 0) { // пустой ответ — дальше не пробуем
            *why = QStringLiteral("пустой ответ");
            return fail(false, notWav);
        }
        // Поток уже прочитан на 12 байт: обычное открытие FFmpeg заново подключится к адресу
        return fail(true, notWav);
    }
    int tag = -1, channels = 0, rate = 0, bits = 0;
    bool data = false;
    for (int i = 0; i < 16 && !avio_feof(pb) && !data; ++i) {
        const unsigned id = avio_rl32(pb), size = avio_rl32(pb);
        if (id == MKTAG('f', 'm', 't', ' ') && size >= 16 && size < 4096) {
            tag = avio_rl16(pb);
            channels = avio_rl16(pb);
            rate = int(avio_rl32(pb));
            avio_rl32(pb); // байт в секунду
            avio_rl16(pb); // выравнивание
            bits = avio_rl16(pb);
            avio_skip(pb, size - 16 + (size & 1));
        } else if (id == MKTAG('d', 'a', 't', 'a')) {
            data = true;
        } else if (size < 65536) {
            avio_skip(pb, size + (size & 1));
        } else {
            break;
        }
    }
    const char *raw = nullptr;
    if (tag == 1 && bits == 16)
        raw = "s16le";
    else if (tag == 1 && bits == 8)
        raw = "u8";
    else if (tag == 6)
        raw = "alaw";
    else if (tag == 7)
        raw = "mulaw";
    if (!data || !raw || channels < 1 || channels > 2 || rate < 4000 || rate > 96000) {
        *why = QString("WAV: кодек %1, %2 Гц, %3 бит").arg(tag).arg(rate).arg(bits);
        return fail(true, notWav); // другой кодек — пусть разбирает FFmpeg
    }
#if LIBAVFORMAT_VERSION_MAJOR >= 59
    const AVInputFormat *ifmt = av_find_input_format(raw);
#else
    AVInputFormat *ifmt = av_find_input_format(raw);
#endif
    if (!ifmt)
        return fail(true, notWav);
    AVFormatContext *f = avformat_alloc_context();
    f->interrupt_callback = cb;
    f->pb = pb;
    f->flags |= AVFMT_FLAG_CUSTOM_IO;
    av_dict_set(&o, "sample_rate", QByteArray::number(rate).constData(), 0);
    av_dict_set(&o, "ch_layout", channels == 2 ? "stereo" : "mono", 0); // FFmpeg 5.1+
    av_dict_set(&o, "channels", QByteArray::number(channels).constData(), 0); // FFmpeg 4.4
    const int ret = avformat_open_input(&f, "", ifmt, &o);
    av_dict_free(&o);
    if (ret < 0) {
        avio_closep(&pb); // контекст формата FFmpeg освободил, а свой ввод — нет
        *why = avErr(ret);
        return nullptr;
    }
    return f;
}

// path — путь, можно с параметрами (?…), как он записан на странице камеры
AVFormatContext *openAudio(const QUrl &base, const QString &path, Io *io, int timeoutMs, QString *why = nullptr)
{
    QString dummy;
    if (!why)
        why = &dummy;
    QUrl u(base);
    const int q = path.indexOf('?');
    u.setPath(q < 0 ? path : path.left(q));
    u.setQuery(q < 0 ? QString() : path.mid(q + 1));
    const QByteArray url = u.toEncoded();
    io->deadline = av_gettime_relative() + int64_t(timeoutMs) * 1000;
    bool notWav = false;
    if (AVFormatContext *w = openWav(url, io, &notWav, why))
        return w;
    if (!notWav)
        return nullptr;
    const QString wavWhy = *why;
    io->deadline = av_gettime_relative() + int64_t(timeoutMs) * 1000;
    AVFormatContext *f = avformat_alloc_context();
    f->interrupt_callback.callback = interruptCb;
    f->interrupt_callback.opaque = io;
    AVDictionary *o = nullptr;
    av_dict_set(&o, "rw_timeout", "8000000", 0);
    av_dict_set(&o, "seekable", "0", 0);
    // Звук идёт в реальном времени (8–32 КБ/с): обычный анализ (5 МБ) ждал бы до тайм-аута
    av_dict_set(&o, "probesize", "8192", 0);
    av_dict_set(&o, "analyzeduration", "300000", 0);
    const int r = avformat_open_input(&f, url.constData(), nullptr, &o);
    av_dict_free(&o);
    if (r < 0) { // контекст освобождён FFmpeg
        *why = wavWhy + ", FFmpeg: " + avErr(r);
        return nullptr;
    }
    // Всё нужное уже в заголовке (AU и т. п.) — анализ потока не нужен
    bool known = false;
    for (unsigned i = 0; i < f->nb_streams; ++i) {
        const AVCodecParameters *cp = f->streams[i]->codecpar;
        if (cp->codec_type == AVMEDIA_TYPE_AUDIO && cp->codec_id != AV_CODEC_ID_NONE && cp->sample_rate > 0)
            known = true;
    }
    if ((!known && avformat_find_stream_info(f, nullptr) < 0) || av_find_best_stream(f, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0) < 0) {
        *why = wavWhy + QString(", FFmpeg: формат %1 без звука").arg(f->iformat ? f->iformat->name : "?");
        avformat_close_input(&f);
        return nullptr;
    }
    return f;
}

// Адреса звука со страниц камеры: веб-интерфейс сам берёт звук по адресу, прописанному в странице просмотра
// (параметр апплета Java / ActiveX, ссылка в скрипте). Обходим главную страницу и страницы из её рамок и ссылок.
QStringList pageCandidates(const QUrl &base, Io *io, QString *log)
{
    auto fetch = [&](const QString &path) -> QByteArray {
        QUrl u(base);
        const int q = path.indexOf('?');
        u.setPath(q < 0 ? path : path.left(q));
        u.setQuery(q < 0 ? QString() : path.mid(q + 1));
        io->deadline = av_gettime_relative() + 4000000;
        AVIOInterruptCB cb{interruptCb, io};
        AVDictionary *o = nullptr;
        av_dict_set(&o, "rw_timeout", "4000000", 0);
        AVIOContext *pb = nullptr;
        const int r = avio_open2(&pb, u.toEncoded().constData(), AVIO_FLAG_READ, &cb, &o);
        av_dict_free(&o);
        if (r < 0)
            return {};
        QByteArray d;
        unsigned char buf[8192];
        while (d.size() < 256 * 1024) {
            const int n = avio_read(pb, buf, sizeof(buf));
            if (n <= 0)
                break;
            d.append(reinterpret_cast<const char *>(buf), n);
        }
        avio_closep(&pb);
        return d;
    };
    // Путь со страницы → абсолютный путь на этом же хосте
    auto absPath = [&](const QString &page, QString p) -> QString {
        p = p.trimmed();
        if (p.isEmpty() || p.startsWith('#') || p.startsWith("javascript:", Qt::CaseInsensitive))
            return {};
        if (p.contains("://")) {
            const QUrl u(p);
            if (u.host().compare(base.host(), Qt::CaseInsensitive) != 0)
                return {};
            return u.path() + (u.hasQuery() ? "?" + u.query() : QString());
        }
        if (p.startsWith('/'))
            return p;
        const int slash = page.lastIndexOf('/');
        return page.left(slash + 1) + p;
    };
    static const QRegularExpression pageRe(
        "(?:src|href|location(?:\\.href)?)\\s*=\\s*[\"']?([^\"'\\s>]+\\.(?:html?|asp|cgi\\?[^\"'\\s>]*page[^\"'\\s>]*))",
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression audioRe("[\"'=]\\s*([\\w./:%\\-]*(?:audio|sound|voice)[\\w./%\\-]*(?:\\?[^\"'\\s<>]*)?)",
                                            QRegularExpression::CaseInsensitiveOption);
    // Параметр апплета / объекта: <param name="AudioURL" value="…"> — в самом адресе слова «audio» может не быть
    static const QRegularExpression paramRe(
        "name\\s*=\\s*[\"']?[\\w\\-]*(?:audio|sound)[\\w\\-]*[\"']?\\s+value\\s*=\\s*[\"']([^\"'<>\\s]+)",
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression skipRe("\\.(?:js|css|gif|jpe?g|png|ico|html?|jar|cab|class|ocx|exe|swf)(?:\\?|$)",
                                           QRegularExpression::CaseInsensitiveOption);
    QStringList pages{"/"}, found;
    for (int i = 0; i < pages.size() && i < 10 && !io->quit->load(); ++i) {
        const QString text = QString::fromLatin1(fetch(pages[i]));
        QStringList raws;
        for (auto it = paramRe.globalMatch(text); it.hasNext();)
            raws << it.next().captured(1);
        for (auto it = audioRe.globalMatch(text); it.hasNext();)
            raws << it.next().captured(1);
        for (const QString &raw : raws) {
            // Слово без «/», «.» и «?» — имя переменной или значение параметра (AudioOn, 1), а не адрес
            if (!raw.contains('/') && !raw.contains('.') && !raw.contains('?'))
                continue;
            const QString p = absPath(pages[i], raw);
            if (!p.isEmpty() && !skipRe.match(p).hasMatch() && !found.contains(p) && p.size() < 200)
                found << p;
        }
        for (auto it = pageRe.globalMatch(text); it.hasNext();) {
            const QString p = absPath(pages[i], it.next().captured(1));
            if (!p.isEmpty() && !pages.contains(p) && pages.size() < 30)
                pages << p;
        }
    }
    if (!found.isEmpty())
        *log += "на страницах камеры: " + found.join(", ") + "; ";
    return found.mid(0, 8);
}

} // namespace

namespace HttpAudio {

bool applies(const AVFormatContext *video, const QString &url, int audioStream)
{
    return audioStream < 0 && video && video->iformat && std::strcmp(video->iformat->name, "mpjpeg") == 0 &&
           url.startsWith("http", Qt::CaseInsensitive);
}

QString find(const QString &videoUrl, const std::atomic<bool> &quit, bool *fresh, QString *report)
{
    if (fresh)
        *fresh = false;
    if (report)
        report->clear();
    const QUrl base(videoUrl);
    const std::string key = keyOf(base);
    {
        std::lock_guard<std::mutex> lk(g_m);
        auto it = g_cache.find(key);
        if (it != g_cache.end() && (!it->second.first.isEmpty() || av_gettime_relative() - it->second.second < 600000000LL))
            return it->second.first;
    }
    Io io{&quit, nullptr, 0};
    QString log;
    QStringList paths = pageCandidates(base, &io, &log);
    for (const char *p : kPaths)
        if (!paths.contains(QString::fromLatin1(p)))
            paths << QString::fromLatin1(p);
    QString found;
    int denied = 0;
    for (const QString &p : paths) {
        if (quit)
            return QString();
        QString why;
        if (AVFormatContext *f = openAudio(base, p, &io, 4000, &why)) {
            closeAudio(&f);
            found = p;
            break;
        }
        log += p + " — " + (why.isEmpty() ? QStringLiteral("нет ответа") : why) + "; ";
        // Отказ в доступе (видео с этим логином идёт — значит, у пользователя нет права на звук). Несколько
        // таких отказов подряд — прекращаем: камера может заблокировать учётную запись
        if ((why.contains("401") || why.contains("403")) && ++denied >= 2)
            break;
    }
    if (quit)
        return QString();
    if (report)
        *report = log;
    std::lock_guard<std::mutex> lk(g_m);
    g_cache[key] = {found, av_gettime_relative()};
    if (fresh)
        *fresh = true;
    return found;
}

bool play(const QString &videoUrl, const QString &path, const std::atomic<bool> &quit, const std::function<bool()> &keep,
          const std::function<void(const AVCodecParameters *)> &onOpen, const std::function<void(AVPacket *)> &onPacket)
{
    Io io{&quit, &keep, 0};
    AVFormatContext *f = openAudio(QUrl(videoUrl), path, &io, 8000);
    if (!f)
        return false;
    const int aidx = av_find_best_stream(f, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    const AVStream *st = f->streams[aidx];
    onOpen(st->codecpar);
    AVPacket *pkt = av_packet_alloc();
    int64_t baseUs = AV_NOPTS_VALUE; // часы av_gettime() в момент pts = 0
    int64_t nextRel = 0;             // если у пакета нет времени — по длительности предыдущих
    while (!quit && keep()) {
        io.deadline = av_gettime_relative() + 8000000;
        if (av_read_frame(f, pkt) < 0)
            break;
        if (pkt->stream_index != aidx) {
            av_packet_unref(pkt);
            continue;
        }
        const int64_t ts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
        const int64_t rel = ts != AV_NOPTS_VALUE ? av_rescale_q(ts, st->time_base, AV_TIME_BASE_Q) : nextRel;
        const int64_t dur = pkt->duration > 0 ? av_rescale_q(pkt->duration, st->time_base, AV_TIME_BASE_Q) : 0;
        nextRel = rel + dur;
        // Звук приходит в реальном времени: время — по часам компьютера в начале, дальше по счёту отсчётов.
        // Часы камеры и компьютера расходятся (доли процента) — ушло больше чем на 0,5 с, подстраиваемся заново.
        const int64_t now = av_gettime() - dur;
        if (baseUs == AV_NOPTS_VALUE || std::llabs(baseUs + rel - now) > 500000)
            baseUs = now - rel;
        pkt->pts = pkt->dts = baseUs + rel;
        pkt->duration = dur;
        onPacket(pkt);
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    closeAudio(&f);
    return true;
}

} // namespace HttpAudio
