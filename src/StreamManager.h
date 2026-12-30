#pragma once
#include "StreamDecoder.h"

#include <QHash>
#include <QString>

#include <atomic>
#include <memory>
#include <mutex>

// Раздаёт декодеры по адресу потока: одна камера в нескольких плитках = один декодер.
// Декодер останавливается, когда его не использует ни одна плитка.
struct RemoteSession;
class StreamManager {
public:
    static StreamManager &instance();

    // view=false — поток нужен только для записи/звука, видео не декодируется
    std::shared_ptr<StreamDecoder> acquire(const QString &url, bool tcp, bool lowRes, bool view = true,
                                           bool playback = false, int playbackSpeed = 1,
                                           const QString &fastUrl = {}, const RemoteSession *remote = nullptr);
    static void setViewing(const std::shared_ptr<StreamDecoder> &stream, bool view);
    void setHwDecode(bool on) { hw_ = on; }
    bool hwDecode() const { return hw_; }

    int activeCount() const { return alive_.load(); }
    void shutdown(int timeoutMs = 3000); // дождаться остановки фоновых потоков

private:
    StreamManager() = default;
    std::mutex m_;
    QHash<QString, std::weak_ptr<StreamDecoder>> map_;
    std::atomic<int> alive_{0};
    std::atomic<bool> hw_{true};
};
