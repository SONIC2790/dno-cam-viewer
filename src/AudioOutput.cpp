#include "AudioOutput.h"

#include <QAudioOutput>
#include <QIODevice>

#include <algorithm>
#include <cstdint>
#include <cstring>

// Устройство «вытягивания»: QAudioOutput сам забирает данные из нашего буфера
class AudioPullDevice : public QIODevice {
public:
    explicit AudioPullDevice(AudioOutput *o) : QIODevice(o), o_(o) { open(QIODevice::ReadOnly); }
    qint64 readData(char *data, qint64 maxlen) override
    {
        std::lock_guard<std::mutex> lk(o_->m_);
        maxlen &= ~qint64(3); // целыми сэмплами (стерео, 16 бит)
        if (o_->priming_ && o_->buffer_.size() >= AudioOutput::kPrimeBytes)
            o_->priming_ = false;
        qint64 n = 0;
        if (!o_->priming_) {
            n = std::min<qint64>(maxlen, o_->buffer_.size()) & ~qint64(3);
            memcpy(data, o_->buffer_.constData(), size_t(n));
            o_->buffer_.remove(0, int(n));
            if (n < maxlen) { // запас кончился — плавно затухаем и набираем заново, а не рвём звук на каждой паузе
                fadeOut(data, n);
                o_->priming_ = true;
            }
        }
        // Нет данных — отдаём тишину, чтобы устройство не останавливалось
        memset(data + n, 0, size_t(maxlen - n));
        return maxlen;
    }
    qint64 writeData(const char *, qint64) override { return -1; }
    // Последние ~5 мс перед паузой — на спад, иначе на обрыве щелчок
    static void fadeOut(char *data, qint64 bytes)
    {
        auto *s = reinterpret_cast<int16_t *>(data);
        const qint64 frames = bytes / 4;
        const qint64 len = std::min<qint64>(frames, AudioOutput::kRate / 200);
        for (qint64 i = 0; i < len; ++i) {
            const qint64 f = frames - len + i;
            const double k = double(len - i) / double(len);
            s[f * 2] = int16_t(s[f * 2] * k);
            s[f * 2 + 1] = int16_t(s[f * 2 + 1] * k);
        }
    }
    qint64 bytesAvailable() const override { return 1 << 16; }
    bool isSequential() const override { return true; }

private:
    AudioOutput *o_;
};

AudioOutput &AudioOutput::instance()
{
    static AudioOutput *a = new AudioOutput;
    return *a;
}

AudioOutput::AudioOutput(QObject *parent) : QObject(parent) {}

void AudioOutput::ensureStarted()
{
    if (out_)
        return;
    QAudioFormat f;
    f.setSampleRate(kRate);
    f.setChannelCount(2);
    f.setSampleSize(16);
    f.setSampleType(QAudioFormat::SignedInt);
    f.setByteOrder(QAudioFormat::LittleEndian);
    f.setCodec("audio/pcm");
    out_ = new QAudioOutput(f, this);
    out_->setBufferSize(kRate * 4 / 10); // 100 мс
    dev_ = new AudioPullDevice(this);
    out_->start(dev_);
}

void AudioOutput::setSource(StreamDecoder *src)
{
    {
        std::lock_guard<std::mutex> lk(m_);
        if (source_.load() == src)
            return;
        source_ = src;
        buffer_.clear();
        priming_ = true;
    }
    if (out_) {
        out_->reset();
        if (src)
            out_->start(dev_);
    } else if (src) {
        ensureStarted();
    }
}

void AudioOutput::push(StreamDecoder *from, const char *data, int bytes)
{
    std::lock_guard<std::mutex> lk(m_);
    if (from != source_.load())
        return;
    buffer_.append(data, bytes);
    if (buffer_.size() > kMaxBytes) // сильно отстали — выбросить лишнее до запаса старта, целыми сэмплами
        buffer_.remove(0, (buffer_.size() - kPrimeBytes) & ~3);
}

void AudioOutput::setVolume(double v)
{
    ensureStarted();
    out_->setVolume(v);
}
