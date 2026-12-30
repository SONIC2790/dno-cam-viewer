#pragma once
#include "FrameSource.h"
#include "Model.h"

#include <QDateTime>
#include <QJsonObject>
#include <QPair>
#include <QStringList>
#include <QVector>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

// XMeye / Xiongmai / «Sofia» (DVRIP, TCP 34567) — платформа сотен бюджетных марок: Falcon Eye, Optimus, Satvision,
// Ginzzu, часть Tantos, Novicam, ST… Живое видео у них есть по RTSP, а архив — только по закрытому протоколу.
// Протокол по открытым реализациям (OpenIPC/python-dvr, go2rtc): заголовок 20 байт «BB2xII2xHI» + JSON + "\n\0".
// Все функции блокирующие — только из рабочих потоков.
namespace Xmeye {

constexpr int kPort = 34567;

struct Info {
    bool ok = false;
    QString error;
    QString model, serial, firmware, hardware, deviceType;
    int channels = 0;
    QStringList channelNames;
};
Info probe(const QString &host, int port, const QString &user, const QString &password);

// Записи канала за сутки (OPFileQuery, по 64 файла за запрос)
struct Recording {
    enum Kind { Continuous, Motion, Alarm };
    QDateTime start, end;
    Kind kind = Continuous;
};
QVector<Recording> recordedDay(const DeviceInfo &d, int channel, const QDate &day, QString *error,
                               const std::atomic<bool> *stop = nullptr, const QDate &lastDay = {});

// Архив: псевдоадрес xmeye://user:pass@IP:34567/archive/<канал>?from=<unix>&to=<unix>
bool isPseudo(const QString &url);
QString archiveUrl(const DeviceInfo &d, int channel, const QDateTime &from, const QDateTime &to);

// Хеш пароля DVRIP (MD5 → 8 символов из 62)
QString sofiaHash(const QString &password);

class Connection;

// Воспроизведение архива: поток приёма разбирает кадры XMeye (00 00 01 FC/FD …) и отдаёт чистый H.264/H.265
// через read() — его читает FFmpeg (свой AVIOContext, демультиплексор h264/hevc).
class Playback : public FrameSource {
public:
    Playback();
    ~Playback() override;
    bool start(const QString &pseudoUrl, const std::atomic<bool> *stop, QString *error) override;
    // Ждать первый ключевой кадр (кодек и частота кадров), мс
    bool waitHeader(int timeoutMs, const std::atomic<bool> *stop) override;
    QString codec() const override { return codec_; } // "h264" | "hevc"
    int fps() const override { return fps_; }
    int read(uint8_t *buf, int size, const std::atomic<bool> *stop) override; // FFmpeg: байты / AVERROR_EOF
    static int readCb(void *opaque, uint8_t *buf, int size);

private:
    void loop();
    void feed(const char *data, int n); // поток байт кадров XMeye → буфер видео
    std::unique_ptr<Connection> conn_;
    std::thread thread_;
    std::atomic<bool> quit_{false};
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<char> es_;      // чистое видео (Annex B)
    QDateTime downloadFrom_;
    bool verifyFileStart_ = false;
    bool download_ = false;
    bool ended_ = false;
    QString codec_;
    int fps_ = 25;
    QByteArray pending_;       // недоразобранный хвост потока кадров
    int64_t need_ = 0;         // сколько байт полезной нагрузки текущего кадра ещё ждём
    bool videoFrame_ = false;  // текущий кадр — видео
    QJsonObject claim_;        // параметры воспроизведения (для Stop)
};

} // namespace Xmeye
