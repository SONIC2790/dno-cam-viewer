#pragma once
#include "FrameSource.h"
#include "Model.h"

#include <QDateTime>
#include <QSize>
#include <QVector>

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

// EverFocus Paragon264 (EPARA264-32X4 и др.): видео — не RTSP, а свои HTTP-потоки на порту веб-интерфейса (37777).
// Проверено на живом EPARA264-32X4 (прошивка 1.0.4), 16.11.2026. Подробно — AGENTS.md, раздел EverFocus.
//   Живое:  Live.cgi?cmd=register_stream → 32 hex; Live.cgi?cmd=stream_ctrl&stream_id=&action=start&camera=<маска>
//           (маска — бит на канал; набор меняется на открытом потоке: stream_ctrl&stream_id=&camera=<маска>).
//           Не больше двух живых потоков сразу → одно соединение на регистратор (Hub).
//   Архив:  Playback.cgi — так же, плюс &start_time=<время>; один stream_id — один старт. Потоков архива — не меньше 4.
//           Запрос в дыре или после последней записи — поток начинается со следующей (или самой старой) записи.
//   События: search/Search.cgi (Digest): start_time<end_time, camera, conditions (1 — тревога, 16 — движение),
//           total, grid → search_id; затем Search.cgi?search_id= до progress=100 → <entry><st><et><cam><type>.
//   Время регистратора — секунды, где местное время записано как UTC (Unix-время без пояса).
// Пакет (big-endian): 42 байта — 80 00×7, [9] 0x20 видео, [10] канал с 0, [11] 0 — ключевой, [12..13] мс, [14..17] время,
// [26..29] ширина/высота, [30..33] длина, [36] & 0x80 — в конце 32 байта имени камеры UTF-16; затем куски ≤ 2048 байт:
// [0] & 0x40 — последний, [6..9] длина. Данные — H.264 Annex B. 80 00×7 бывает и внутри видео — разбор по длинам.
//
// В программе: everfocus://user:pass@IP:37777/live/<канал> и /archive/<канал>?from=&to= (время регистратора).
// FrameSource отдаёт FFmpeg поток NUT с метками времени регистратора.
struct AVFormatContext;

namespace Everfocus {

constexpr int kPort = 37777;

bool isPseudo(const QString &url); // everfocus://
bool isLivePseudo(const QString &url);
QString liveUrl(const DeviceInfo &d, int channel);
QString archiveUrl(const DeviceInfo &d, int channel, const QDateTime &from, const QDateTime &to);

// Время регистратора (местное, записанное как UTC) ↔ местное время ПК
qint64 toDvr(const QDateTime &local);
QDateTime fromDvr(qint64 dvr);

// Шкала суток канала: пробы воспроизведения (сплошная запись) + события Search.cgi. Блокирующая, ~10 с.
struct Span {
    QDateTime from, to;
    enum Kind { Record, Motion, Alarm } kind = Record;
};
QVector<Span> recordedDay(const DeviceInfo &d, int channel, const QDate &day, QString *error,
                          const std::atomic<bool> *stop = nullptr);

class Hub;

// Общее: кадры канала → мультиплексор NUT в памяти → read() для FFmpeg
class Sink : public FrameSource {
public:
    ~Sink() override;
    bool waitHeader(int timeoutMs, const std::atomic<bool> *stop) override;
    QString codec() const override { return QStringLiteral("nut"); }
    int fps() const override { return 13; } // не используется — метки времени в NUT
    int read(uint8_t *buf, int size, const std::atomic<bool> *stop) override;
    QString lastError() const override;
    QSize frameSize() const override;

    // ms — время кадра по часам регистратора; origin — от какого мс считать метки
    void push(const char *data, int n, bool key, QSize size, qint64 ms);
    void fail(const QString &error);
    void end(); // конец без ошибки (архив дошёл до конца периода)
    int write(const uint8_t *buf, int size); // выход мультиплексора

protected:
    bool hasOrigin_ = false;
    qint64 origin_ = 0; // мс регистратора, соответствующие метке 0

private:
    bool openMuxer(QSize size);
    void closeMuxer();
    AVFormatContext *oc_ = nullptr; // только поток, который вызывает push()
    qint64 lastPts_ = -1;
    mutable std::mutex m_;
    std::condition_variable cv_;
    std::deque<char> es_;
    bool key_ = false;
    bool ended_ = false;
    QString error_;
    QSize size_;
};

// Живое видео канала: приёмник общего соединения регистратора
class Live : public Sink {
public:
    ~Live() override;
    bool start(const QString &pseudoUrl, const std::atomic<bool> *stop, QString *error) override;

private:
    std::shared_ptr<Hub> hub_;
    int channel_ = 0;
};

// Архив канала с момента from до to: своё соединение Playback.cgi
class Playback : public Sink {
public:
    ~Playback() override;
    bool start(const QString &pseudoUrl, const std::atomic<bool> *stop, QString *error) override;

private:
    void loop();
    std::thread thread_;
    std::atomic<bool> quit_{false};
    QString base_;
    int channel_ = 0;
    qint64 from_ = 0, to_ = 0; // время регистратора, с
};

} // namespace Everfocus
