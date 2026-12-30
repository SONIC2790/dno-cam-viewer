#pragma once
#include <QSize>
#include <QString>
#include <atomic>
#include <cstdint>
#include <memory>

// Видео по закрытому протоколу (не RTSP): поток приёма достаёт кадры H.264/H.265 и отдаёт чистый поток Annex B,
// который FFmpeg читает через свой AVIOContext (демультиплексор h264/hevc, частота — fps()).
// Реализации: архив — Xmeye::Playback (DVRIP), HiChip::Playback (файлы карты памяти по HTTP);
// живое видео — Everfocus::Live (Live.cgi), метки времени — по часам ПК (isLive).
class FrameSource {
public:
    virtual ~FrameSource() = default;
    virtual bool start(const QString &pseudoUrl, const std::atomic<bool> *stop, QString *error) = 0;
    // Ждать первый ключевой кадр (кодек и частота кадров), мс
    virtual bool waitHeader(int timeoutMs, const std::atomic<bool> *stop) = 0;
    virtual QString codec() const = 0; // "h264" | "hevc"
    virtual int fps() const = 0;
    virtual int read(uint8_t *buf, int size, const std::atomic<bool> *stop) = 0; // байты / AVERROR_EOF
    virtual QString lastError() const { return QString(); } // почему нет видео (после waitHeader / read)
    virtual QSize frameSize() const { return QSize(); }     // если известен из заголовков протокола
    // Для avio_alloc_context: opaque — FrameSource*
    static int readCb(void *opaque, uint8_t *buf, int size)
    {
        auto *p = static_cast<FrameSource *>(opaque);
        return p->read(buf, size, p->stopFlag);
    }
    const std::atomic<bool> *stopFlag = nullptr;

    static bool isPseudo(const QString &url);                   // xmeye://, hichip://, everfocus://
    static bool isLive(const QString &url);                     // живое видео (everfocus://), а не архив
    static std::unique_ptr<FrameSource> create(const QString &url); // по схеме адреса; иначе nullptr
    static QString title(const QString &url);                   // «XMeye» / «CamHi» / «EverFocus» — для сообщений
};
