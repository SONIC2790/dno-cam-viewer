#include "ServerCore.h"
#include "ApiServer.h"
#include "CamRecorder.h"
#include "EventListener.h"
#include "Storage.h"
#include "../Export.h"

#include <atomic>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QSet>
#include <QJsonDocument>
#include <QSaveFile>
#include <QUuid>

#include <algorithm>
#include <climits>

namespace {
constexpr int kTickMs = 3000;
constexpr int kNoWriteMs = 45000;
constexpr int kRecordingEvents = 250;
constexpr qint64 kPulseMs = 3000;            // событие без «конца» держится 3 с (повторы продлевают)
constexpr qint64 kOpenEventMs = 10 * 60000;  // «начало» без «конца» (оборвалась связь) — не дольше 10 минут
qint64 nowMs() { return QDateTime::currentMSecsSinceEpoch(); }

QString modeName(int m)
{
    switch (m) {
    case RecordTask::CameraMotion: return "движение (камера)";
    case RecordTask::Analysis: return "движение (детектор)";
    case RecordTask::AnyMotion: return "движение (камера + детектор)";
    default: return "постоянно";
    }
}

// Сжатие недоступно: кодер H.264 не открылся (нет в сборке FFmpeg, нет NVENC/драйвера, Media Foundation не работает).
// Ставится по первому такому отказу ExportJob — дальше все задания со сжатием пишутся копией, иначе запись не велась бы
// вовсе (ExportJob падал бы каждые 30 с). Сбрасывается перезапуском службы.
std::atomic<bool> g_noEncoder{false};
} // namespace

ServerCore::ServerCore(const QString &dataDir, QObject *parent)
    : QObject(parent), dataDir_(dataDir), cfgFile_(dataDir + "/recorder.json")
{
}

ServerCore::~ServerCore() { shutdown(); }

bool ServerCore::start(QString *error)
{
    QString e;
    if (!cfg_.load(cfgFile_, &e)) {
        RecLog::write(QString("Не удалось прочитать %1: %2").arg(cfgFile_, e));
        QFile::copy(cfgFile_, cfgFile_ + ".bad"); // повреждённые настройки — сохранить для разбора, начать с чистых
        cfg_ = ServerConfig();
    }
    QFile eventsFile(dataDir_ + "/recording-events.json");
    if (eventsFile.open(QIODevice::ReadOnly)) {
        recordingEvents_ = QJsonDocument::fromJson(eventsFile.readAll()).array();
        for (const auto &value : recordingEvents_) {
            const auto event = value.toObject();
            const QString channel = event.value("channel").toString();
            if (event.value("failed").toBool())
                interrupted_.insert(channel);
            else
                interrupted_.remove(channel);
        }
    }
    storage_ = std::make_unique<Storage>(dataDir_);
    storage_->setVolumes(cfg_.volumes);
    api_ = new ApiServer(this, storage_.get(), this);
    if (!api_->listen(quint16(cfg_.port), &e)) {
        if (error)
            *error = QString("API 127.0.0.1:%1: %2").arg(cfg_.port).arg(e);
        return false;
    }
    startedMs_ = nowMs();
    RecLog::write(QString("Служба записи запущена: %1 камер в заданиях, %2 заданий, API 127.0.0.1:%3")
                      .arg(cfg_.cams.size()).arg(cfg_.tasks.size()).arg(cfg_.port));
    tick_.setInterval(kTickMs);
    connect(&tick_, &QTimer::timeout, this, &ServerCore::tick);
    tick_.start();
    motionTimer_.setInterval(1000);
    connect(&motionTimer_, &QTimer::timeout, this, &ServerCore::motionTick);
    motionTimer_.start();
    maintTimer_.setInterval(60000);
    connect(&maintTimer_, &QTimer::timeout, this, [this] { maintain(false); });
    maintTimer_.start();
    refreshTimer_.setInterval(30000);
    connect(&refreshTimer_, &QTimer::timeout, this, [this] { storage_->refresh(); });
    refreshTimer_.start();
    rebuildListeners();
    QTimer::singleShot(500, this, &ServerCore::tick);
    QTimer::singleShot(5000, this, [this] { maintain(true); });
    return true;
}

void ServerCore::shutdown()
{
    if (down_)
        return;
    down_ = true;
    tick_.stop();
    motionTimer_.stop();
    maintTimer_.stop();
    refreshTimer_.stop();
    // API первым: потоки выдачи записи читают хранилище — остановить их до того, как оно будет удалено
    delete api_;
    api_ = nullptr;
    qDeleteAll(listeners_);
    listeners_.clear();
    QStringList ids;
    for (const auto &kv : recs_)
        ids << kv.first;
    for (const QString &id : ids)
        stopRec(id);
    // задания со сжатием дописывают файл сами — дождаться
    for (ExportJob *j : findChildren<ExportJob *>()) {
        j->finish();
        delete j;
    }
    if (maintThread_.joinable())
        maintThread_.join();
    RecLog::write("Служба записи остановлена");
}

void ServerCore::save()
{
    QString e;
    if (!cfg_.save(cfgFile_, &e))
        RecLog::write(QString("Не удалось сохранить настройки: %1").arg(e));
}

void ServerCore::setPassword(const QString &p)
{
    cfg_.setPassword(p);
    save();
}

bool ServerCore::pausedNow(const QString &camId, qint64 now) const
{
    auto it = paused_.constFind(camId);
    return it != paused_.constEnd() && (it.value() == 0 || now < it.value());
}

QHash<QString, int> ServerCore::keepDays() const
{
    QHash<QString, int> out; // -1 — какое-то задание хранит без срока
    for (const auto &t : cfg_.tasks)
        for (const QString &c : t.cameras) {
            const QString k = Storage::camKey(c);
            const int cur = out.value(k, -2);
            if (cur == -1)
                continue;
            out[k] = t.keepDays <= 0 ? -1 : std::max(cur, t.keepDays);
        }
    for (auto it = out.begin(); it != out.end(); ++it)
        if (it.value() < 0)
            it.value() = 0;
    return out;
}

// ---------------- Расписание ----------------

void ServerCore::tick()
{
    if (down_)
        return;
    const QDateTime now = QDateTime::currentDateTime();
    const qint64 ms = now.toMSecsSinceEpoch();
    QHash<QString, Want> want;
    for (const auto &t : cfg_.tasks) {
        if (!t.activeAt(now))
            continue;
        for (const QString &id : t.cameras) {
            if (want.contains(id) || pausedNow(id, ms))
                continue;
            const ServerCam *c = cfg_.cam(id);
            if (c && !c->mainUrl.isEmpty())
                want.insert(id, {&t, c});
        }
    }
    // Остановить то, что больше не нужно
    QStringList drop;
    for (const auto &kv : recs_)
        if (!want.contains(kv.first))
            drop << kv.first;
    for (const QString &id : drop) {
        RecLog::write(QString("%1: запись остановлена (расписание / вручную)").arg(recs_[id].rec ? recs_[id].rec->config().name : id));
        stopRec(id);
    }
    // Запустить / обновить
    for (auto it = want.cbegin(); it != want.cend(); ++it) {
        const QString &id = it.key();
        const RecordTask &t = *it.value().task;
        const ServerCam &c = *it.value().cam;
        const QString url = (t.mainStream || c.subUrl.isEmpty()) ? c.mainUrl : c.subUrl;
        const bool wantTranscode = t.quality > 0 && t.mode == RecordTask::Continuous;
        const bool transcode = wantTranscode && !g_noEncoder.load();
        const QString detUrl = t.analysis() ? (c.subUrl.isEmpty() ? c.mainUrl : c.subUrl) : QString();
        const QString spec = QStringList{url, QString::number(c.tcp), QString::number(t.mode), QString::number(t.preSec),
                                         QString::number(t.segmentMin), QString::number(transcode ? t.quality : 0),
                                         QString::number(t.sensitivity), detUrl, c.name}
                                 .join('|');
        Rec &r = recs_[id];
        if (r.spec != spec) {
            r.writeProgress.invalidate();
            r.watchedFile.clear();
            r.watchedSize = 0;
            r.watchedPackets = 0;
            const bool restart = !r.spec.isEmpty();
            r.rec.reset();
            r.det.reset();
            if (r.job) {
                r.job->finish();
                r.job = nullptr;
            }
            r.spec = spec;
            r.taskId = t.id;
            r.jobRetryMs = 0;
            if (!transcode) {
                CamRecorder::Config cc;
                cc.camId = id;
                cc.camKey = Storage::camKey(id);
                cc.name = c.device.isEmpty() ? c.name : c.device + " — " + c.name;
                cc.url = url;
                cc.tcp = c.tcp;
                cc.continuous = t.mode == RecordTask::Continuous;
                cc.preSec = t.preSec;
                cc.segmentSec = t.segmentMin * 60;
                r.rec = std::make_unique<CamRecorder>(cc, storage_.get());
            }
            if (!detUrl.isEmpty()) {
                QPointer<ServerCore> self(this);
                r.det = std::make_unique<MotionDetector>(detUrl, c.tcp, t.sensitivity, [self, id](bool m) {
                    QMetaObject::invokeMethod(self.data(), [self, id, m] {
                        if (self)
                            self->onSource(id, "det", 'd', m, m ? nowMs() + kOpenEventMs : 0);
                    }, Qt::QueuedConnection);
                });
            }
            RecLog::write(QString("%1 %2: %3%4, %5, поток %6")
                              .arg(c.device.isEmpty() ? c.name : c.device + " — " + c.name)
                              .arg(restart ? "— запись перезапущена" : "— запись начата")
                              .arg(modeName(t.mode))
                              .arg(transcode ? QString(", сжатие %1").arg(t.quality) : QString())
                              .arg(maskedUrl(url))
                              .arg(t.mainStream ? "основной" : "дополнительный"));
        }
        r.postSec = t.postSec;
        r.cameraEvents = t.cameraEvents();
        if (transcode) {
            if (!r.job && ms >= r.jobRetryMs)
                startJob(id, r, t, c);
        }
        checkRecording(c, r, ms);
    }
    if (storage_->needsUrgentCleanup())
        maintain(false);
}

void ServerCore::checkRecording(const ServerCam &cam, Rec &r, qint64 now)
{
    const bool expected = !r.rec || r.rec->expectsWriting(now);
    if (!expected) {
        r.writeProgress.invalidate();
        r.watchAlert = false;
        return;
    }
    if (!r.writeProgress.isValid())
        r.writeProgress.start();

    const auto status = r.rec ? r.rec->status() : CamRecorder::Status{};
    const QString file = r.rec ? status.file : r.job ? r.jobFile : QString();
    const quint64 packets = r.rec ? r.rec->videoPackets() : r.job ? r.job->videoPackets() : 0;
    const qint64 size = file.isEmpty() ? 0 : QFileInfo(file).size();
    if (file != r.watchedFile) {
        r.watchedFile = file;
        r.watchedSize = 0;
        r.watchedPackets = 0;
    }
    if (size > r.watchedSize && packets > r.watchedPackets) {
        r.watchedPackets = packets;
        r.watchedSize = size;
        r.lastWriteMs = now;
        r.writeProgress.restart();
        r.watchAlert = false;
        if (interrupted_.contains(cam.id))
            recordingEvent(cam, false, tr("Запись восстановлена"), now);
        return;
    }

    const bool reportedError = r.rec ? (status.state == "error" ||
                                        (status.state == "connecting" && !status.error.isEmpty()))
                                     : !r.job && !r.jobError.isEmpty();
    if (reportedError || r.writeProgress.hasExpired(kNoWriteMs)) {
        r.watchAlert = true;
        if (!interrupted_.contains(cam.id))
            recordingEvent(cam, true, reportedError ? tr("Сбой записи") : tr("В файл не поступает новое видео"), now);
    }
}

void ServerCore::recordingEvent(const ServerCam &cam, bool failed, const QString &reason, qint64 now)
{
    if (failed)
        interrupted_.insert(cam.id);
    else
        interrupted_.remove(cam.id);
    const QString name = cam.device.isEmpty() ? cam.name : cam.device;
    const QString text = tr("%1 — %2").arg(cam.name, reason);
    RecLog::write(tr("Автоконтроль: %1 · %2").arg(name, text));
    recordingEvents_.append(QJsonObject{{"key", QUuid::createUuid().toString(QUuid::WithoutBraces)},
                                         {"channel", cam.id}, {"id", cam.id.section('/', 0, 0)},
                                         {"name", name}, {"event", text}, {"failed", failed},
                                         {"time", QDateTime::fromMSecsSinceEpoch(now, Qt::UTC).toString(Qt::ISODateWithMs)}});
    if (recordingEvents_.size() > kRecordingEvents)
        recordingEvents_.removeFirst();
    QSaveFile file(dataDir_ + "/recording-events.json");
    const QByteArray data = QJsonDocument(recordingEvents_).toJson(QJsonDocument::Compact);
    if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size() || !file.commit())
        RecLog::write(tr("Не удалось сохранить события автоконтроля: %1").arg(file.errorString()));
}

void ServerCore::startJob(const QString &camId, Rec &r, const RecordTask &t, const ServerCam &c)
{
    const QDateTime now = QDateTime::currentDateTime();
    QString vol, err;
    const QString dir = storage_->openDir(Storage::camKey(camId), now, &vol, &err);
    if (dir.isEmpty()) {
        r.jobError = err;
        r.jobRetryMs = nowMs() + 30000;
        return;
    }
    const QString base = dir + "/" + now.toString("HH-mm-ss") + "_c";
    QString file = base + ".mp4";
    for (int n = 2; QFile::exists(file); ++n)
        file = base + QString("-%1.mp4").arg(n);
    // до конца куска, но не через полночь (файлы лежат по дням)
    const QDateTime midnight(now.date().addDays(1), QTime(0, 0));
    const int secs = int(std::min<qint64>(qint64(t.segmentMin) * 60, now.secsTo(midnight) + 1));
    ExportRequest req;
    req.name = c.name;
    req.url = (t.mainStream || c.subUrl.isEmpty()) ? c.mainUrl : c.subUrl;
    req.realtime = true;
    req.live = true;
    req.tcp = c.tcp;
    req.durationSec = std::max(5, secs);
    req.quality = ExportQuality(std::clamp(t.quality, 0, 3));
    req.audio = true;
    req.outFile = file;
    auto *job = new ExportJob(req, this);
    r.job = job;
    r.jobFile = file;
    r.jobStartMs = nowMs();
    storage_->setActive(file, true);
    connect(job, &ExportJob::finished, this, [this, camId, job, file](bool ok, const QString &msg) {
        storage_->setActive(file, false);
        if (QFileInfo(file).size() == 0)
            QFile::remove(file);
        auto it = recs_.find(camId);
        if (it != recs_.end() && it->second.job == job) {
            it->second.job = nullptr;
            if (!ok && job->encoderMissing()) {
                // кодер не открылся — переходим на запись копией сразу, без паузы 30 с
                RecLog::write(QString("%1: %2").arg(job->request().name, msg));
                if (!g_noEncoder.exchange(true))
                    RecLog::write(QStringLiteral("Сжатие недоступно на этом компьютере — задания со сжатием пишутся "
                                                 "без перекодирования (копией)"));
                it->second.jobError.clear();
                it->second.jobRetryMs = 0;
                QTimer::singleShot(0, this, &ServerCore::tick);
            } else if (!ok) {
                it->second.jobError = msg;
                it->second.jobRetryMs = nowMs() + 30000;
                RecLog::write(QString("%1: %2").arg(job->request().name, msg));
            } else {
                it->second.jobError.clear();
                it->second.jobRetryMs = 0;
                QTimer::singleShot(0, this, &ServerCore::tick); // следующий кусок без паузы
            }
        }
        job->deleteLater();
    });
    job->start();
}

void ServerCore::stopRec(const QString &camId)
{
    auto it = recs_.find(camId);
    if (it == recs_.end())
        return;
    Rec &r = it->second;
    if (r.motionOn) {
        EventMark e;
        e.start = QDateTime::fromMSecsSinceEpoch(r.motionStartMs);
        e.end = QDateTime::fromMSecsSinceEpoch(std::max(r.lastMotionMs, r.motionStartMs + 1000));
        e.kind = r.motionKind;
        storage_->appendEvent(Storage::camKey(camId), e);
    }
    r.det.reset();
    r.rec.reset(); // дописывает и закрывает файл
    if (r.job)
        r.job->finish(); // допишет сам; finished уберёт задание
    recs_.erase(it);
}

// ---------------- События ----------------

void ServerCore::rebuildListeners()
{
    QHash<QString, EventListener::Target> need;
    for (const auto &t : cfg_.tasks) {
        if (!t.enabled || !t.cameraEvents())
            continue;
        for (const QString &id : t.cameras)
            if (const ServerCam *c = cfg_.cam(id))
                if (!c->host.isEmpty())
                    need.insert(EventListener::keyOf(*c), EventListener::targetOf(*c));
    }
    for (auto it = listeners_.begin(); it != listeners_.end();) {
        const bool keep = need.contains(it.key()) && it.value()->property("pass").toString() == need[it.key()].password;
        if (!keep) {
            delete it.value();
            it = listeners_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = need.cbegin(); it != need.cend(); ++it) {
        if (listeners_.contains(it.key()))
            continue;
        auto *l = new EventListener(it.value(), this);
        l->setProperty("pass", it.value().password);
        l->setProperty("key", it.key());
        connect(l, &EventListener::event, this,
                [this, l](int ch, char kind, bool active, bool pulse) { onDeviceEvent(l, ch, kind, active, pulse); });
        listeners_.insert(it.key(), l);
    }
}

void ServerCore::onDeviceEvent(EventListener *l, int channel, char kind, bool active, bool pulse)
{
    const QString key = l->property("key").toString();
    QVector<const ServerCam *> cams;
    for (const auto &c : cfg_.cams)
        if (EventListener::keyOf(c) == key)
            cams.push_back(&c);
    const qint64 until = active ? nowMs() + (pulse ? kPulseMs : kOpenEventMs) : 0;
    for (const ServerCam *c : cams) {
        // одна камера на устройстве — номер канала в событии не важен (у ONVIF он часто условный)
        if (cams.size() > 1 && channel > 0 && c->channel != channel)
            continue;
        auto it = recs_.find(c->id);
        if (it == recs_.end() || !it->second.cameraEvents)
            continue;
        onSource(c->id, QString("cam:%1").arg(QChar(kind)), kind, active, until);
    }
}

void ServerCore::onSource(const QString &camId, const QString &source, char kind, bool active, qint64 untilMs)
{
    auto it = recs_.find(camId);
    if (it == recs_.end())
        return;
    Rec &r = it->second;
    if (active) {
        r.sources[source] = untilMs;
        // вид куска: тревога важнее движения с камеры, оно — важнее детектора
        auto rank = [](char k) { return k == 'a' ? 3 : k == 'm' ? 2 : 1; };
        if (!r.motionOn || rank(kind) > rank(r.motionKind))
            r.motionKind = kind;
    } else {
        r.sources.remove(source);
    }
    motionTick();
}

void ServerCore::motionTick()
{
    const qint64 now = nowMs();
    for (auto &kv : recs_) {
        Rec &r = kv.second;
        bool active = false;
        for (auto it = r.sources.begin(); it != r.sources.end();) {
            if (it.value() <= now) {
                it = r.sources.erase(it);
            } else {
                active = true;
                ++it;
            }
        }
        if (active) {
            r.lastMotionMs = now;
            if (!r.motionOn) {
                r.motionOn = true;
                r.motionStartMs = now;
            }
            if (r.rec)
                r.rec->hold(now + qint64(r.postSec) * 1000, r.motionKind);
        } else if (r.motionOn) {
            r.motionOn = false;
            EventMark e;
            e.start = QDateTime::fromMSecsSinceEpoch(r.motionStartMs);
            e.end = QDateTime::fromMSecsSinceEpoch(std::max(r.lastMotionMs, r.motionStartMs + 1000));
            e.kind = r.motionKind;
            storage_->appendEvent(Storage::camKey(kv.first), e);
            r.motionKind = 'm';
        }
    }
}

// ---------------- Диски ----------------

void ServerCore::maintain(bool full)
{
    if (maintRunning_.exchange(true))
        return;
    if (maintThread_.joinable())
        maintThread_.join();
    const QHash<QString, int> keep = keepDays();
    Storage *st = storage_.get();
    maintThread_ = std::thread([this, st, keep, full] {
        st->maintain(keep, full);
        maintRunning_ = false;
    });
}

// ---------------- API ----------------

QJsonObject ServerCore::statusJson() const
{
    const qint64 now = nowMs();
    QJsonArray cams;
    QStringList problems;
    QSet<QString> listed;
    for (const auto &kv : recs_) {
        const Rec &r = kv.second;
        const ServerCam *c = cfg_.cam(kv.first);
        QJsonObject o{{"id", kv.first}, {"name", c ? c->name : kv.first}, {"device", c ? c->device : QString()},
                      {"motion", r.motionOn}, {"task", r.taskId}};
        if (r.rec) {
            const CamRecorder::Status s = r.rec->status();
            o.insert("state", s.state);
            o.insert("error", s.error);
            o.insert("file", QDir::toNativeSeparators(s.file));
            o.insert("since", double(s.sinceMs));
            o.insert("kbps", s.kbps);
            o.insert("codec", s.codec);
            if (s.state == "error" || (s.state == "connecting" && !s.error.isEmpty()))
                problems << QString("%1: %2").arg(c ? c->name : kv.first, s.error);
        } else {
            o.insert("state", r.job ? "recording" : "error");
            o.insert("error", r.jobError);
            o.insert("file", QDir::toNativeSeparators(r.job ? r.jobFile : QString()));
            o.insert("since", double(r.job ? r.jobStartMs : 0));
            o.insert("transcode", true);
            if (!r.job && !r.jobError.isEmpty())
                problems << QString("%1: %2").arg(c ? c->name : kv.first, r.jobError);
        }
        o.insert("lastVideoWrite", double(r.lastWriteMs));
        o.insert("writeAlert", r.watchAlert);
        if (r.watchAlert) {
            o.insert("state", "error");
            const auto last = QDateTime::fromMSecsSinceEpoch(r.lastWriteMs);
            const QString detail = r.lastWriteMs > 0
                ? tr("Автоконтроль: последнее обновление записи %1").arg(last.toString("dd.MM.yyyy HH:mm:ss"))
                : tr("Автоконтроль: поступление видео в файл не подтверждено");
            problems << QString("%1: %2").arg(c ? c->name : kv.first, detail);
        }
        if (r.det && !r.det->error().isEmpty())
            o.insert("detectorError", r.det->error());
        cams.append(o);
        listed.insert(kv.first);
    }
    QJsonArray paused;
    for (auto it = paused_.cbegin(); it != paused_.cend(); ++it)
        if (pausedNow(it.key(), now)) {
            const ServerCam *c = cfg_.cam(it.key());
            paused.append(QJsonObject{{"id", it.key()}, {"name", c ? c->name : it.key()}, {"until", double(it.value())}});
        }
    QJsonArray vols;
    bool diskProblem = false;
    for (const VolumeStatus &v : storage_->status()) {
        vols.append(v.toJson());
        if (v.enabled && v.state != "ok") {
            diskProblem = true;
            problems << QObject::tr("Диск %1: %2").arg(QDir::toNativeSeparators(v.path), v.error);
        }
        if (v.smart == 1)
            problems << QObject::tr("Диск %1: %2").arg(QDir::toNativeSeparators(v.path), v.smartText);
    }
    QJsonArray events;
    for (auto it = listeners_.cbegin(); it != listeners_.cend(); ++it)
        events.append(QJsonObject{{"device", it.value()->property("key").toString().section('|', 1, 1)},
                                  {"kind", it.value()->kindName()},
                                  {"error", it.value()->error()}});
    return QJsonObject{{"version", APP_VERSION},
                       {"started", double(startedMs_)},
                       {"now", QDateTime::currentDateTime().toString("yyyy-MM-ddTHH:mm:ss")},
                       {"cams", cams},
                       {"paused", paused},
                       {"volumes", vols},
                       {"diskProblem", diskProblem},
                       {"bytesPerDay", double(storage_->bytesPerDay())},
                       {"daysCapacity", storage_->daysCapacity()},
                       {"events", events},
                       {"recordingEvents", recordingEvents_},
                       {"problems", QJsonArray::fromStringList(problems)},
                       {"playbacks", api_ ? api_->playbacks() : 0},
                       {"dataDir", QDir::toNativeSeparators(dataDir_)}};
}

QJsonObject ServerCore::configJson() const
{
    QJsonArray tasks, cams, vols;
    for (const auto &t : cfg_.tasks)
        tasks.append(t.toJson());
    for (const auto &c : cfg_.cams)
        cams.append(c.toJson(false));
    for (const auto &v : cfg_.volumes)
        vols.append(v.toJson());
    return QJsonObject{{"port", cfg_.port}, {"tasks", tasks}, {"cams", cams}, {"volumes", vols},
                       {"defaultRecords", QDir::toNativeSeparators(defaultRecordsDir())}};
}

QString ServerCore::setTasks(const QJsonArray &tasks, const QJsonArray &cams)
{
    QVector<RecordTask> tl;
    QSet<QString> used;
    for (const auto &v : tasks) {
        const RecordTask t = RecordTask::fromJson(v.toObject());
        if (t.id.isEmpty())
            return QObject::tr("Задание без id");
        tl.push_back(t);
        for (const QString &c : t.cameras)
            used.insert(c);
    }
    QVector<ServerCam> cl;
    for (const auto &v : cams) {
        ServerCam c = ServerCam::fromJson(v.toObject(), false);
        if (c.id.isEmpty() || !used.contains(c.id))
            continue;
        if (c.mainUrl.isEmpty()) // программа не прислала адрес — оставить известный
            if (const ServerCam *old = cfg_.cam(c.id)) {
                c.mainUrl = old->mainUrl;
                c.subUrl = old->subUrl;
                c.password = old->password;
            }
        cl.push_back(c);
    }
    for (const QString &id : used) { // камеры заданий, о которых программа не сообщила — старые сведения
        bool have = false;
        for (const auto &c : cl)
            have = have || c.id == id;
        if (!have)
            if (const ServerCam *old = cfg_.cam(id))
                cl.push_back(*old);
    }
    cfg_.tasks = tl;
    cfg_.cams = cl;
    save();
    RecLog::write(QString("Задания обновлены: %1 заданий, %2 камер").arg(tl.size()).arg(cl.size()));
    rebuildListeners();
    QTimer::singleShot(0, this, &ServerCore::tick);
    return QString();
}

int ServerCore::updateCams(const QJsonArray &cams)
{
    int changed = 0;
    for (const auto &v : cams) {
        const ServerCam in = ServerCam::fromJson(v.toObject(), false);
        for (auto &c : cfg_.cams)
            if (c.id == in.id && !in.mainUrl.isEmpty()) {
                if (c.toJson(false) != in.toJson(false) || !c.sameSecrets(in)) {
                    c = in;
                    ++changed;
                }
            }
    }
    if (changed) {
        save();
        rebuildListeners();
        QTimer::singleShot(0, this, &ServerCore::tick);
        RecLog::write(QString("Обновлены сведения о камерах: %1").arg(changed));
    }
    return changed;
}

QString ServerCore::setVolumes(const QJsonArray &volumes)
{
    QVector<StorageVolume> vl;
    QSet<QString> seen;
    for (const auto &v : volumes) {
        const StorageVolume s = StorageVolume::fromJson(v.toObject());
        if (s.path.isEmpty() || seen.contains(s.path.toLower()))
            continue;
        seen.insert(s.path.toLower());
        bool known = false;
        for (const auto &o : cfg_.volumes)
            known = known || o.path == s.path;
        QString e;
        if (!known && !Storage::initVolume(s.path, &e))
            return e;
        vl.push_back(s);
    }
    cfg_.volumes = vl;
    save();
    storage_->setVolumes(vl);
    RecLog::write(QString("Пул дисков: %1").arg(vl.isEmpty() ? QString("по умолчанию") : QString::number(vl.size())));
    QTimer::singleShot(1000, this, [this] { maintain(true); });
    return QString();
}

void ServerCore::control(const QString &action, const QString &camId)
{
    const QDateTime now = QDateTime::currentDateTime();
    auto pauseOne = [&](const QString &id) {
        qint64 until = 0;
        for (const auto &t : cfg_.tasks)
            if (t.activeAt(now) && t.cameras.contains(id)) {
                const bool allDay = t.fromMin == t.toMin || (t.fromMin == 0 && t.toMin >= 24 * 60);
                until = allDay ? 0 : now.toMSecsSinceEpoch() + qint64(t.secondsLeft(now)) * 1000;
                break;
            }
        paused_.insert(id, until);
    };
    if (action == "stopAll") {
        QStringList ids;
        for (const auto &kv : recs_)
            ids << kv.first;
        for (const QString &id : ids)
            pauseOne(id);
        RecLog::write("Запись остановлена вручную (все камеры)");
    } else if (action == "stopCam" && !camId.isEmpty()) {
        pauseOne(camId);
        RecLog::write(QString("Запись остановлена вручную: %1").arg(camId));
    } else if (action == "resume") {
        paused_.clear();
        RecLog::write("Запись возобновлена");
    }
    tick();
}
