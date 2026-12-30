#pragma once
#include "DnoArchiveSdk.h"
#include <QObject>
#include <QString>
#include <QVector>
#include <QUrl>
#include <QDateTime>

#include <atomic>
#include <functional>
#include <thread>

// Качество экспорта
enum class ExportQuality {
    Original, // без перекодирования видео (быстро, без потерь)
    Good,     // H.264, исходное разрешение, умеренный битрейт
    Strong,   // H.264, до 720p, ~0,8 Мбит/с
    Max       // H.264, до 480p, ~0,35 Мбит/с
};

struct ExportRequest {
    using Reader = std::function<int(uint8_t *, int)>;
    std::function<Reader(const std::atomic<bool> &, QString &)> remote;
    std::function<QString(const QString &, const std::atomic<bool> &)> analyze;
    QString name;          // для списка заданий («Склад — Канал 1»)
    QString url;           // источник
    QString format;        // формат источника («dhav» для выгрузки Dahua), пусто — определить
    QString fallbackUrl;    // обычное воспроизведение при отказе прямой выгрузки
    QVector<QPair<int, QByteArray>> downloads; // начало файла относительно выбора (с) и XML ISAPI
    bool namedIsapiFile = false; // выгрузка конкретного файла целиком по playbackURI
    QVector<QDateTime> dahuaStarts; // границы файлов из существующего поиска архива
    DnoArchiveSdk::Request nativeDownload;
    bool nativeOnly = false;
    QUrl hikDevice; // только в памяти, не выводить в журнал
    int hikChannel = 0;
    bool sdkAfterDirect = false; // сначала точный HTTP/ISAPI, затем SDK, затем воспроизведение
    QDateTime hikFrom, hikTo;
    bool accelerate = true; // прямое скачивание и RTSP без ограничения темпа
    bool realtime = false; // запись живого потока службы
    double durationSec = 0;
    QString outFile;       // полный путь с расширением (.mp4 / .mkv)
    ExportQuality quality = ExportQuality::Original;
    bool audio = true;
    bool live = false;     // запись живого потока: файл пишется фрагментами (читается, даже если запись оборвалась)
    bool tcp = true;       // RTSP по TCP (иначе UDP — как в настройках устройства)
    QByteArray headers;    // HTTP-заголовки источника (служба записи: авторизация)
};

// Выгрузка фрагмента архива в файл в отдельном потоке: приём -> (декодирование -> масштаб -> H.264) -> MP4.
class ExportJob : public QObject {
    Q_OBJECT
public:
    explicit ExportJob(const ExportRequest &req, QObject *parent = nullptr);
    ~ExportJob() override;

    const ExportRequest &request() const { return req_; }
    void start();
    void disablePrefetch() { req_.dahuaStarts.clear(); } // до запуска задания
    void cancel() { cancel_ = true; }        // прервать, файл удаляется
    void finish() { finish_ = true; }        // остановить и сохранить то, что записано (запись по расписанию)
    bool running() const { return running_.load(); }
    // После finished: конец реально полученного видео относительно начала анализа.
    qint64 analyzedVideoMs() const { return analyzedVideoMs_; }
    double transferRate() const { return rate_.load(); }
    quint64 videoPackets() const { return videoPackets_.load(); }

    static QString encoderSummary(); // какой кодер H.264 будет использован
    // Задание упало потому, что ни один кодер H.264 не открылся (сборка без кодера, драйвер/рантайм видеокарты
    // не подходит). Служба записи по этому флагу переходит на запись копией.
    bool encoderMissing() const { return encoderMissing_.load(); }

signals:
    void progress(double fraction, const QString &info);
    void finished(bool ok, const QString &message);

private:
    QString run(const QString &path, bool fastRtsp = false, const QString &sdkFile = {}, qint64 sdkStart = 0); // пусто — успех, иначе текст ошибки
    void report(double fraction, const QString &info);

    ExportRequest req_;
    QString fallbackNote_;
    bool nativeInput_ = false;
    bool retrySource_ = false;
    bool keepPartial_ = false; // только корректно закрытый неполный файл Dahua
    std::thread thread_;
    std::atomic<bool> cancel_{false};
    std::atomic<bool> finish_{false};
    std::atomic<double> rate_{0};
    std::atomic<bool> running_{false};
    std::atomic<bool> encoderMissing_{false};
    std::atomic<quint64> videoPackets_{0};
    qint64 analyzedVideoMs_ = 0;
    qint64 lastReportMs_ = 0;
    friend int exportInterruptCb(void *);
};
