#include "StreamManager.h"
#include "RemoteSession.h"

#include <chrono>
#include <thread>

StreamManager &StreamManager::instance()
{
    static StreamManager m;
    return m;
}

namespace {
// Держатель «зрителя»: пока жив — декодер знает, что его видео кто-то смотрит
struct ViewerHold {
    std::shared_ptr<StreamDecoder> base;
    bool view;
    void setViewing(bool enabled)
    {
        if (view != enabled) {
            base->addViewer(enabled ? 1 : -1);
            view = enabled;
        }
    }
    void operator()(StreamDecoder *)
    {
        setViewing(false);
        base.reset();
    }
};
} // namespace

std::shared_ptr<StreamDecoder> StreamManager::acquire(const QString &url, bool tcp, bool lowRes, bool view, bool playback, int playbackSpeed,
                                                       const QString &fastUrl, const RemoteSession *remote)
{
    QString key = url + (tcp ? "|tcp" : "|udp");
    if (remote) key.prepend(remote->key + '|');
    if (playback)
        key += QStringLiteral("|archive:") + QString::number(playbackSpeed);
    std::shared_ptr<StreamDecoder> base;
    {
        std::lock_guard<std::mutex> lk(m_);
        base = map_.value(key).lock();
        if (!base) {
            StreamDecoder::Options o;
            o.url = url;
            if (remote) {
                o.url = "dnocam://remote/video";
                o.remote = [session = *remote, path = url.toUtf8() + (playback ? "&speed=" + QByteArray::number(playbackSpeed) : QByteArray())](const std::atomic<bool> &stop, QString &error) {
                    return session.video(path, stop, error);
                };
            }
            o.tcp = tcp;
            o.lowRes = lowRes;
            o.hwDecode = hw_;
            o.playback = playback;
            o.fastUrl = fastUrl;
            o.playbackSpeed = playback ? qBound(1, playbackSpeed, StreamDecoder::MaxPlaybackSpeed) : 1;
            // Стенд производительности: локальные файлы вместо камер — в темпе реального времени
            // (CAMVIEWER_FILE_REALTIME=1; без сети и имитатора, который сам упирается на 100 потоках)
            if (!url.contains(QLatin1String("://")) && qEnvironmentVariableIsSet("CAMVIEWER_FILE_REALTIME"))
                o.playback = true;
            ++alive_;
            // Остановка (TEARDOWN, закрытие сокета, дозапись файла) — в фоне, чтобы не тормозить интерфейс
            base = std::shared_ptr<StreamDecoder>(new StreamDecoder(o), [this](StreamDecoder *p) {
                p->requestStop();
                std::thread([this, p] {
                    delete p;
                    --alive_;
                }).detach();
            });
            for (auto it = map_.begin(); it != map_.end();)
                it = it.value().expired() ? map_.erase(it) : std::next(it);
            map_.insert(key, base);
        }
    }
    // У каждой плитки свой счётчик просмотра при общем сетевом соединении.
    ViewerHold hold{base, false};
    hold.setViewing(view);
    return std::shared_ptr<StreamDecoder>(base.get(), std::move(hold));
}

void StreamManager::setViewing(const std::shared_ptr<StreamDecoder> &stream, bool view)
{
    if (auto *hold = std::get_deleter<ViewerHold>(stream))
        hold->setViewing(view);
}

void StreamManager::shutdown(int timeoutMs)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (alive_.load() > 0 && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
}
