#pragma once
#include <QString>

#include <atomic>
#include <functional>
#include <mutex>
#include <thread>

class Storage;

// Запись одной камеры без перекодирования (служба записи), свой поток:
//  приём RTSP → (буфер предзаписи) → куски Matroska на дисках пула.
// Постоянная запись — пишет всегда; по событиям — держит подключение и буфер последних секунд,
// а файл открывает, когда hold() продлевает запись (событие + «после»), начиная с ключевого кадра из буфера.
// Куски режутся по ключевому кадру: по длине куска и в полночь.
class CamRecorder {
public:
    struct Config {
        QString camId, camKey, name;
        QString url;           // с учётными данными (в журнал — только maskedUrl)
        bool tcp = true;
        bool continuous = true;
        int preSec = 5;
        int segmentSec = 15 * 60;
    };
    struct Status {
        QString state;  // connecting | idle (ждёт события) | recording | error
        QString error;
        QString file;
        qint64 sinceMs = 0; // пишет с
        int kbps = 0;
        QString codec;
    };

    CamRecorder(const Config &cfg, Storage *storage);
    ~CamRecorder(); // останавливает и дописывает файл

    const Config &config() const { return cfg_; }
    // Писать до момента untilMs (мс эпохи); kind — вид куска, если файл откроется из-за этого: m / d / a
    void hold(qint64 untilMs, char kind);
    Status status() const;
    quint64 videoPackets() const { return videoPackets_.load(); }
    bool expectsWriting(qint64 now) const { return cfg_.continuous || holdUntil_.load() > now; }

private:
    void run();
    bool session();
    void setState(const QString &state, const QString &error = QString());

    Config cfg_;
    Storage *storage_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<quint64> videoPackets_{0};
    std::atomic<qint64> holdUntil_{0};
    std::atomic<char> holdKind_{'m'};
    std::atomic<int64_t> deadline_{0};
    mutable std::mutex m_;
    Status st_;
    friend int recorderInterruptCb(void *);
};

// Детектор движения службы: своё подключение (обычно к дополнительному потоку), декодирование,
// сравнение уменьшенных кадров ~4 раза в секунду. Сообщает о начале и конце движения.
class MotionDetector {
public:
    MotionDetector(const QString &url, bool tcp, int sensitivity, std::function<void(bool motion)> cb);
    ~MotionDetector();
    QString error() const;

private:
    void run();
    bool session();

    QString url_;
    bool tcp_;
    int sens_;
    std::function<void(bool)> cb_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<int64_t> deadline_{0};
    mutable std::mutex m_;
    QString error_;
    bool motion_ = false;
    friend int detectorInterruptCb(void *);
};
