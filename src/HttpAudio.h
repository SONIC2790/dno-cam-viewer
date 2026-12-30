#pragma once
#include <QString>

#include <atomic>
#include <functional>

struct AVCodecParameters;
struct AVFormatContext;
struct AVPacket;

// Звук старых камер с видео MJPEG по HTTP (TRENDnet TV-IP1xx, CAS-3xx и их OEM): в потоке видео звука нет,
// он отдаётся отдельным адресом HTTP (WAV PCM, μ-law…; формат FFmpeg узнаёт сам). Общий код программы
// (StreamDecoder — просмотр, запись, веб) и службы записи (CamRecorder).
namespace HttpAudio {

// Нужен ли отдельный звук: видео MJPEG по HTTP без своей звуковой дорожки
bool applies(const AVFormatContext *video, const QString &url, int audioStream);

// Адрес звука (путь, можно с ?параметрами) для камеры: сначала адреса со страниц веб-интерфейса камеры, затем
// известные адреса; результат кэшируется по хосту (не найден — повтор не чаще раза в 10 минут). Пусто — звука нет.
// *fresh = true, если искали сейчас; *report — что ответил каждый адрес (для журнала, без логина и пароля).
QString find(const QString &videoUrl, const std::atomic<bool> &quit, bool *fresh = nullptr, QString *report = nullptr);

// Одно подключение к звуку: читает, пока keep() и не quit (или до обрыва). onOpen — параметры дорожки после
// подключения; onPacket — пакеты, у которых pts/dts переведены в микросекунды по часам av_gettime()
// (те же часы, что у видео MJPEG с use_wallclock_as_timestamps). Возврат: false — не удалось подключиться.
bool play(const QString &videoUrl, const QString &path, const std::atomic<bool> &quit, const std::function<bool()> &keep,
          const std::function<void(const AVCodecParameters *)> &onOpen, const std::function<void(AVPacket *)> &onPacket);

} // namespace HttpAudio
