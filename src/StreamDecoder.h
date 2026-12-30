#pragma once
#include <QString>

#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

struct AVFrame;
struct AVPacket;
struct AVFormatContext;
struct AVCodecParameters;

using FramePtr = std::shared_ptr<AVFrame>;
class D3DFrameOut;

// Приём одного RTSP-потока в своём потоке выполнения:
//  - декодирование видео (если поток кто-то смотрит), хранится только последний кадр;
//  - декодирование звука (если включён) → AudioOutput;
//  - запись в файл без перекодирования (MP4/MKV).
class StreamDecoder {
public:
    enum class State { Connecting, Playing, Error, Ended };

    static constexpr int MaxPlaybackSpeed = 32;

    struct Options {
        QString url;
        bool tcp = true;
        bool hwDecode = true;
        bool lowRes = false;
        bool playback = false; // архив: без переподключения после конца записи
        int playbackSpeed = 1;
        using Reader = std::function<int(uint8_t *, int)>;
        std::function<Reader(const std::atomic<bool> &, QString &)> remote;
        QString fastUrl; // поток выгрузки Dahua/RVi для ускоренного просмотра
    };

    explicit StreamDecoder(const Options &opt);
    ~StreamDecoder();

    void requestStop() { stop_ = true; }

    // Зрители: видео декодируется только если > 0 (иначе — только запись/звук)
    void addViewer(int delta) { viewers_ += delta; }

    // Последний кадр. В режиме zero-copy (setGpuTarget) это может быть кадр AV_PIX_FMT_D3D11 (в видеопамяти) —
    // для снимков, веба и всего, что читает пиксели, — latestCpu() (копия в память по запросу).
    FramePtr latest(uint64_t *seq) const;
    FramePtr latestCpu(uint64_t *seq) const;
    static FramePtr toCpu(const AVFrame *f); // кадр D3D11 → NV12 в памяти; иначе пусто
    uint64_t seq() const { return seq_.load(std::memory_order_acquire); }

    State state() const { return State(state_.load()); }
    QString statusText() const;   // ошибка или «H264 1280x720 D3D11VA»
    QString codecInfo() const;    // «H.264 1280×720»
    double fps() const { return fps_.load(); }
    int kbps() const { return kbps_.load(); }
    bool hasAudio() const { return hasAudio_.load(); }
    // Звук MJPEG-камеры по HTTP ещё ищется (ответ «есть / нет» будет позже)
    bool audioSearching() const { return sideState_.load() == 1 && !hasAudio_.load(); }
    int failures() const { return failures_.load(); } // подряд неудачных подключений
    int drops() const { return drops_.load(); }       // обрывов работавшего потока
    int lagDrops() const { return lagDrops_.load(); } // выбросов видео из-за отставания декодера / затора
    int stalls() const { return stalls_.load(); }     // переподключений из-за «нет новых кадров»
    double position() const { return pos_.load(); }   // архив: секунд от начала воспроизведения, -1 — ещё нет

    // Ограничение темпа показа: 0 — без ограничения. Декодирование идёт полностью (références целы), но перенос кадра
    // из памяти GPU и выдача на экран — не чаще maxFps. На стене из многих мелких плиток это главный выигрыш: дорог
    // не сам декод (GPU ~7 %), а av_hwframe_transfer_data + загрузка текстуры по каждому кадру ×100 потоков.
    void setMaxFps(int fps) { maxFps_ = fps; }
    // Zero-copy (VideoGrid + D3DInterop): w×h > 0 — кадр D3D11VA не копируется в память, а сам декодер (в своём
    // потоке) переводит его видеопроцессором в текстуру BGRA размером с плитку (gpuOut). 0 — прежний путь.
    void setGpuTarget(int w, int h) { gpuW_ = w; gpuH_ = h; }
    std::shared_ptr<D3DFrameOut> gpuOut() const; // есть, пока декодер выдаёт текстуры

    // Звук
    void setAudioEnabled(bool on) { audioOn_ = on; }
    bool audioEnabled() const { return audioOn_.load(); }

    // Запись: basePath без расширения; расширение (.mp4/.mkv) выбирается по кодекам
    void startRecording(const QString &basePath);
    void stopRecording();
    bool isRecording() const { return recWanted_.load(); }
    QString recordingFile() const;
    qint64 recordingStartedMs() const { return recStartedMs_.load(); }

    // Получатели пакетов «как есть» (веб-интерфейс): вызываются в потоке приёма для каждого пакета видео/звука.
    // session меняется при каждом переподключении (параметры потока могли измениться).
    // Получатель не должен блокироваться и вызывать removeSink изнутри.
    using PacketSink = std::function<void(const AVFormatContext *fmt, const AVPacket *pkt, int vidx, int aidx, int session)>;
    int addSink(PacketSink sink);
    void removeSink(int id); // после возврата получатель больше не вызывается

    // Звук для веб-интерфейса: моно, kPcmRate Гц, 16 бит. Пока есть получатели, звук декодируется и без включения
    // на плитке. Вызывается в потоке приёма (или звука MJPEG-камеры); не блокироваться.
    static constexpr int kPcmRate = 16000;
    using PcmSink = std::function<void(const int16_t *samples, int count)>;
    int addPcmSink(PcmSink sink);
    void removePcmSink(int id);

    // Дождаться фоновой доводки записанных файлов (перед выходом из программы)
    static void waitFinalizers(int timeoutMs);

    static QString probe(const QString &url, bool tcp, int timeoutMs = 8000);
    // Замер потока: подключиться и принимать readMs мс (подбор TCP/UDP при добавлении устройства)
    struct Measure {
        bool ok = false;
        double fps = 0;   // видеокадров в секунду (потери UDP — меньше кадров)
        int kbps = 0;
        int corrupt = 0;  // повреждённых кадров
        QString error;
    };
    static Measure measure(const QString &url, bool tcp, int readMs = 2500, int timeoutMs = 8000);
    static QString hwSummary();

private:
    void run();
    bool session();
    void recordPacket(AVFormatContext *in, const AVPacket *pkt, int vidx, int aidx);
    void closeRecorder();
    void httpAudio(const QString &videoUrl, const std::atomic<bool> &quit); // звук MJPEG-камеры отдельным потоком HTTP
    void recordSideAudio(); // пакеты звука MJPEG-камеры → файл записи (поток приёма)
    struct Resampler;
    void deliverAudio(const AVFrame *f, Resampler &speaker, Resampler &web); // декодированный звук → колонки / веб

    Options opt_;
    bool archiveAccessDenied_ = false;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<int> state_{int(State::Connecting)};
    std::atomic<int64_t> deadline_{0};
    std::atomic<uint64_t> seq_{0};
    std::atomic<double> fps_{0};
    std::atomic<int> maxFps_{0}; // 0 — без ограничения темпа показа (см. setMaxFps)
    std::atomic<int> gpuW_{0}, gpuH_{0};
    std::shared_ptr<D3DFrameOut> gpuOut_; // под m_
    bool gpuBroken_ = false;             // ошибка видеопроцессора — этот декодер дальше копией (поток приёма)
    std::atomic<int> kbps_{0};
    std::atomic<int> viewers_{0};
    std::atomic<bool> audioOn_{false};
    std::atomic<bool> hasAudio_{false};
    std::atomic<int> failures_{0};
    std::atomic<int> drops_{0};
    std::atomic<int> lagDrops_{0};
    std::atomic<int> stalls_{0};
    bool noVideo_ = false; // последняя попытка: «на канале нет видео» (камеры нет / канал выключен)
    std::atomic<bool> watch_{false};          // сторож «нет новых кадров» включён
    std::atomic<int64_t> lastFrameUs_{0};
    std::atomic<double> pos_{-1.0};
    bool forceSoftware_ = false;

    mutable std::mutex m_;
    FramePtr frame_;
    QString status_;
    QString codecInfo_;

    // Запись (поля rec* кроме флагов используются только потоком приёма)
    std::atomic<bool> recWanted_{false};
    std::atomic<qint64> recStartedMs_{0};
    QString recBase_;     // под m_
    QString recFile_;     // под m_
    int recPart_ = 0;
    AVFormatContext *recCtx_ = nullptr;
    int recV_ = -1, recA_ = -1;
    int64_t recStartUs_ = INT64_MIN;
    int64_t recLastDts_[2] = {INT64_MIN, INT64_MIN};
    bool recSideA_ = false; // звук в файле — из отдельного потока HTTP (MJPEG-камера)
    std::atomic<int> sideState_{0}; // звук HTTP: 0 — нет, 1 — ищется / подключается, 2 — параметры известны
    int64_t recWaitUs_ = 0;         // с какого момента запись ждёт подключения звука HTTP

    // Звук MJPEG-камеры для записи: параметры дорожки и пакеты (время — мкс по часам av_gettime)
    std::mutex sideM_;
    AVCodecParameters *sidePar_ = nullptr;
    std::deque<AVPacket *> sideQ_;

    std::mutex pcmM_;
    std::map<int, PcmSink> pcm_;
    int nextPcm_ = 1;
    std::atomic<bool> hasPcm_{false};

    std::mutex sinkM_;
    std::map<int, PacketSink> sinks_;
    int nextSink_ = 1;
    std::atomic<bool> hasSinks_{false};
    std::atomic<int> session_{0};

    friend int decoderInterruptCb(void *);
};
