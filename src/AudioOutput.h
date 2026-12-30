#pragma once
#include <QByteArray>
#include <QObject>

#include <atomic>
#include <mutex>

class QAudioOutput;
class QIODevice;
class StreamDecoder;

// Вывод звука: звучит одна выбранная камера (как в SmartPSS).
// Декодер присылает PCM 48 кГц стерео 16 бит. Буфер сглаживает неровную доставку: звук пускается, когда набралось
// ~150 мс; кончился — тишина и снова набор (а не щелчки на каждой паузе); накопилось больше ~0,6 с — плавно догоняем.
class AudioOutput : public QObject {
    Q_OBJECT
public:
    static constexpr int kRate = 48000;
    static constexpr int kPrimeBytes = kRate * 4 * 15 / 100; // 150 мс запаса перед стартом
    static constexpr int kMaxBytes = kRate * 4 * 6 / 10;     // больше 0,6 с — отстаём от «живого» звука
    static AudioOutput &instance();

    void setSource(StreamDecoder *src); // nullptr — тишина
    StreamDecoder *source() const { return source_.load(); }
    void push(StreamDecoder *from, const char *data, int bytes); // из потока декодера
    void setVolume(double v);

private:
    explicit AudioOutput(QObject *parent = nullptr);
    void ensureStarted();

    std::atomic<StreamDecoder *> source_{nullptr};
    std::mutex m_;
    QByteArray buffer_;
    bool priming_ = true; // набираем запас перед воспроизведением
    QAudioOutput *out_ = nullptr;
    QIODevice *dev_ = nullptr;
    friend class AudioPullDevice;
};
