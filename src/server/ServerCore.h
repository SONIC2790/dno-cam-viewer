#pragma once
#include "ServerConfig.h"

#include <QElapsedTimer>
#include <QHash>
#include <QSet>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QTimer>

#include <atomic>
#include <map>
#include <memory>
#include <thread>

class ApiServer;
class CamRecorder;
class EventListener;
class ExportJob;
class MotionDetector;
class Storage;

// Служба записи: задания → какие камеры писать сейчас и как; запись, детекторы, события камер,
// обслуживание дисков (перезапись по кругу, срок хранения, проверка), API для программы.
class ServerCore : public QObject {
    Q_OBJECT
public:
    explicit ServerCore(const QString &dataDir, QObject *parent = nullptr);
    ~ServerCore() override;

    bool start(QString *error);
    void shutdown(); // дописать файлы и остановиться

    // Для API
    bool hasPassword() const { return !cfg_.passHash.isEmpty(); }
    bool checkPassword(const QString &p) const { return cfg_.checkPassword(p); }
    void setPassword(const QString &p);
    QJsonObject statusJson() const;
    QJsonObject configJson() const;
    QString setTasks(const QJsonArray &tasks, const QJsonArray &cams);
    int updateCams(const QJsonArray &cams);
    QString setVolumes(const QJsonArray &volumes);
    void control(const QString &action, const QString &camId);

private:
    struct Want { // что нужно делать с камерой сейчас (по первому подходящему заданию)
        const RecordTask *task = nullptr;
        const ServerCam *cam = nullptr;
    };
    struct Rec {
        QString taskId;
        QString spec;                          // параметры записи; изменились — перезапуск
        std::unique_ptr<CamRecorder> rec;      // без перекодирования
        ExportJob *job = nullptr;              // со сжатием (перекодирование)
        QString jobFile;
        qint64 jobStartMs = 0, jobEndMs = 0, jobRetryMs = 0;
        QString jobError;
        QElapsedTimer writeProgress;
        QString watchedFile;
        qint64 watchedSize = 0;
        quint64 watchedPackets = 0;
        qint64 lastWriteMs = 0;
        bool watchAlert = false;
        std::unique_ptr<MotionDetector> det;
        bool cameraEvents = false;
        int postSec = 15;
        // источники событий: ключ → активно до (мс)
        QHash<QString, qint64> sources;
        bool motionOn = false;
        qint64 motionStartMs = 0;
        char motionKind = 'm';
        qint64 lastMotionMs = 0;
    };

    void tick();
    void motionTick();
    void checkRecording(const ServerCam &cam, Rec &r, qint64 now);
    void recordingEvent(const ServerCam &cam, bool failed, const QString &reason, qint64 now);
    void maintain(bool full);
    void save();
    void rebuildListeners();
    void onDeviceEvent(EventListener *l, int channel, char kind, bool active, bool pulse);
    void onSource(const QString &camId, const QString &source, char kind, bool active, qint64 untilMs);
    void stopRec(const QString &camId);
    void startJob(const QString &camId, Rec &r, const RecordTask &t, const ServerCam &c);
    bool pausedNow(const QString &camId, qint64 nowMs) const;
    QHash<QString, int> keepDays() const;

    QString dataDir_;
    QString cfgFile_;
    ServerConfig cfg_;
    std::unique_ptr<Storage> storage_;
    ApiServer *api_ = nullptr;
    std::map<QString, Rec> recs_; // по id камеры
    QHash<QString, EventListener *> listeners_; // по EventListener::keyOf
    QHash<QString, qint64> paused_; // остановлено вручную: камера → до (мс), 0 — до «Возобновить»
    QJsonArray recordingEvents_;
    QSet<QString> interrupted_;
    QTimer tick_, motionTimer_, maintTimer_, refreshTimer_;
    std::atomic<bool> maintRunning_{false};
    std::thread maintThread_;
    bool down_ = false;
    qint64 startedMs_ = 0;
};
