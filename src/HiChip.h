#pragma once
#include "FrameSource.h"
#include "Model.h"

#include <QByteArray>
#include <QDateTime>
#include <QVector>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

// HiChip / CamHi (прошивка Hisilicon hi3510 и её потомки: BOAVISION, камеры с приложением CamHi / CamHi Pro, INSTAR 720p).
// Карта памяти отдаётся веб-сервером камеры (порт HTTP, обычно 80; у профиля — «служебный» порт DeviceInfo::port):
//   /sd/<ГГГГММДД>/record000/P231115_100000_101500.264 — P по расписанию, A по тревоге; .264 — H.264, .265 — H.265.
// Файл — свой контейнер: «HXVS»/«HXVT» (заголовок), кадры видео «HXVF» (16 байт: метка, размер, время мс, номер) +
// Annex B, кадры звука «HXAF» (G.711 a-law). Формат — по открытой интеграции ha-hi3510 (MIT); на живой камере не проверено.
// Все функции блокирующие — только из рабочих потоков.
struct AVFormatContext;

namespace HiChip {

struct File {
    QDateTime start, end;
    bool alarm = false; // «A» — запись по тревоге
    QString path;       // /sd/…/record000/….264
};
// Записи за сутки (по именам файлов). Нет папки дня — пусто, без ошибки.
QVector<File> recordedDay(const DeviceInfo &d, const QDate &day, QString *error, const std::atomic<bool> *stop = nullptr);
int webPort(const DeviceInfo &d);

// Архив: псевдоадрес hichip://user:pass@IP:<порт HTTP>/archive/1?from=<unix>&to=<unix>
bool isPseudo(const QString &url);
QString archiveUrl(const DeviceInfo &d, int channel, const QDateTime &from, const QDateTime &to);

// Воспроизведение: файлы карты скачиваются подряд по HTTP; кадры HXVF (видео) и HXAF (звук G.711 a-law) с метками
// времени камеры собираются в поток NUT (мультиплексор FFmpeg в память) — его и читает FFmpeg (codec() == "nut").
// Метки — мс от запрошенного начала: разрывы записи остаются разрывами (StreamDecoder подстраивается под скачок).
class Playback : public FrameSource {
public:
    Playback() = default;
    ~Playback() override;
    bool start(const QString &pseudoUrl, const std::atomic<bool> *stop, QString *error) override;
    bool waitHeader(int timeoutMs, const std::atomic<bool> *stop) override;
    QString codec() const override { return QStringLiteral("nut"); }
    int fps() const override { return 25; }
    int read(uint8_t *buf, int size, const std::atomic<bool> *stop) override;
    int write(const uint8_t *buf, int size); // из мультиплексора

private:
    struct Pkt {
        bool audio = false;
        QByteArray data;
        qint64 pts = 0; // мс от from_
        bool key = false;
    };
    void loop();
    bool fetch(const File &f, qint64 skipMs); // false — прервано или конец периода
    void parse(qint64 fileStartMs, qint64 skipMs, bool *done);
    void frame(const char *p, int n, quint32 ts, qint64 fileStartMs, qint64 skipMs, bool *done);
    void audio(const char *p, int n, quint32 ts, qint64 fileStartMs);
    void emitPkt(Pkt pk);
    bool openMuxer();
    void writePkt(const Pkt &pk);
    void closeMuxer();
    qint64 relMs(quint32 ts) const { return qint64(quint32(ts - quint32(baseTs_))); } // с переходом через 2^32

    QString base_; // http://user:pass@IP:порт
    QVector<File> files_;
    QDateTime from_, to_;
    std::thread thread_;
    std::atomic<bool> quit_{false};
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<char> es_;
    bool ended_ = false;
    bool header_ = false;  // заголовок NUT записан (поток готов к чтению)
    QString fileCodec_;    // по заголовку HXVS/HXVT текущего файла
    bool started_ = false; // отдан первый ключевой кадр
    bool sawAudio_ = false;
    qint64 baseTs_ = -1;   // время первого кадра текущего файла (мс, часы камеры)
    QByteArray buf_;       // недоразобранный хвост файла
    int bufPos_ = 0;
    QVector<Pkt> pending_; // до заголовка: ждём, будет ли звук
    AVFormatContext *oc_ = nullptr;
    int vIdx_ = -1, aIdx_ = -1;
    qint64 lastPts_[2] = {-1, -1};
};

} // namespace HiChip
