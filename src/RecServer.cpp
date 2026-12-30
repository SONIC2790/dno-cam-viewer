#include "RecServer.h"
#include "Crypto.h"
#include "DeviceStore.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QMutex>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QSet>
#include <QSettings>
#include <QUrlQuery>

#ifdef Q_OS_WIN
#include <windows.h>
#include <shellapi.h>
#endif

namespace {
RecServer *g_instance = nullptr;
QMutex g_tokenM;
QByteArray g_token;
quint16 g_port = 8095;

QString settingPass()
{
    return Crypto::unprotectLocal(QSettings().value("recserver/pass").toString());
}

void storePass(const QString &p) { QSettings().setValue("recserver/pass", Crypto::protectLocal(p)); }

QString randomPassword()
{
    const char *alphabet = "ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnpqrstuvwxyz23456789";
    const QByteArray r = Crypto::randomBytes(24);
    QString s;
    for (char c : r)
        s += QChar(alphabet[static_cast<unsigned char>(c) % 56]);
    return s;
}

#ifdef Q_OS_WIN
QString recorderExe() { return QCoreApplication::applicationDirPath() + "/dnocam-recorder.exe"; }

bool runElevated(const QString &exe, const QString &args, QString *error)
{
    const std::wstring file = QDir::toNativeSeparators(exe).toStdWString();
    const std::wstring params = args.toStdWString();
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = file.c_str();
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei)) {
        if (error)
            *error = GetLastError() == ERROR_CANCELLED ? QObject::tr("Отменено") : QObject::tr("Не удалось запустить %1").arg(exe);
        return false;
    }
    WaitForSingleObject(sei.hProcess, 60000);
    DWORD code = 1;
    GetExitCodeProcess(sei.hProcess, &code);
    CloseHandle(sei.hProcess);
    if (code != 0 && error)
        *error = QObject::tr("Служба не установлена или не запустилась (код %1)").arg(code);
    return code == 0;
}
#endif
} // namespace

RecServer::RecServer(DeviceStore *store, QObject *parent)
    : QObject(parent), store_(store), nam_(new QNetworkAccessManager(this))
{
    g_instance = this;
    g_port = quint16(QSettings().value("recserver/port", 8095).toInt());
    timer_.setInterval(4000);
    connect(&timer_, &QTimer::timeout, this, &RecServer::poll);
    timer_.start();
    camsTimer_.setSingleShot(true);
    camsTimer_.setInterval(3000);
    connect(&camsTimer_, &QTimer::timeout, this, &RecServer::pushCams);
    // Адрес или пароль камеры поменяли в программе — сообщить службе
    connect(store_, &DeviceStore::devicesChanged, this, [this] { camsTimer_.start(); });
    connect(store_, &DeviceStore::deviceUpdated, this, [this] { camsTimer_.start(); });
    connect(store_, &DeviceStore::namesChanged, this, [this] { camsTimer_.start(); });
    if (available())
        QTimer::singleShot(300, this, &RecServer::poll);
    else
        timer_.stop(); // вариант «Просмотр»: службы нет — не опрашиваем
}

RecServer::~RecServer()
{
    if (g_instance == this)
        g_instance = nullptr;
}

RecServer *RecServer::instance() { return g_instance; }

quint16 RecServer::port() const { return g_port; }

QString RecServer::stateText() const
{
    switch (state_) {
    case State::Online:
        return tr("работает");
    case State::NeedPassword:
        return tr("нужен пароль службы");
    case State::Offline: {
        const int s = serviceState();
        if (s == -1)
            return tr("служба не установлена");
        if (s == 0)
            return tr("служба остановлена");
        return tr("не отвечает");
    }
    default:
        return tr("подключение…");
    }
}

void RecServer::setState(State s)
{
    if (state_ == s)
        return;
    state_ = s;
    if (s != State::Online) {
        QMutexLocker l(&g_tokenM);
        g_token.clear();
        recording_.clear();
    }
    emit changed();
}

void RecServer::call(const QByteArray &method, const QString &path, const QJsonObject &body, Cb cb, bool auth)
{
    QNetworkRequest req(QUrl(QString("http://127.0.0.1:%1%2").arg(g_port).arg(path)));
    req.setTransferTimeout(10000);
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    if (auth) {
        QMutexLocker l(&g_tokenM);
        req.setRawHeader("Authorization", "Bearer " + g_token);
    }
    const QByteArray data = body.isEmpty() ? QByteArray() : QJsonDocument(body).toJson(QJsonDocument::Compact);
    QNetworkReply *rep = nam_->sendCustomRequest(req, method, data);
    connect(rep, &QNetworkReply::finished, this, [this, rep, cb, auth] {
        rep->deleteLater();
        const int http = rep->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QJsonObject o = QJsonDocument::fromJson(rep->readAll()).object();
        if (http == 0) {
            setState(State::Offline);
            cb(0, QJsonObject{{"error", tr("Служба записи не отвечает")}});
            return;
        }
        if (http == 401 && auth) { // токен устарел (служба перезапускалась) — войти заново
            {
                QMutexLocker l(&g_tokenM);
                g_token.clear();
            }
            QTimer::singleShot(0, this, &RecServer::login);
        }
        cb(http, o);
    });
}

void RecServer::login()
{
    if (loggingIn_)
        return;
    loggingIn_ = true;
    QString pass = settingPass();
    call("POST", "/api/login", QJsonObject{{"password", pass}}, [this, pass](int http, const QJsonObject &o) mutable {
        if (http == 409 && o["setup"].toBool()) {
            // Первое подключение: пароль службы создаёт программа (если своего ещё нет)
            if (pass.isEmpty()) {
                pass = randomPassword();
                storePass(pass);
            }
            call("POST", "/api/setup", QJsonObject{{"password", pass}}, [this](int http2, const QJsonObject &o2) {
                loggingIn_ = false;
                if (http2 == 200) {
                    {
                        QMutexLocker l(&g_tokenM);
                        g_token = o2["token"].toString().toLatin1();
                    }
                    setState(State::Online);
                    poll();
                }
            }, false);
            return;
        }
        loggingIn_ = false;
        if (http == 200) {
            {
                QMutexLocker l(&g_tokenM);
                g_token = o["token"].toString().toLatin1();
            }
            setState(State::Online);
            poll();
        } else if (http == 401 || http == 429) {
            lastError_ = o["error"].toString();
            setState(State::NeedPassword);
        }
    }, false);
}

void RecServer::poll()
{
    bool haveToken;
    {
        QMutexLocker l(&g_tokenM);
        haveToken = !g_token.isEmpty();
    }
    if (!haveToken) {
        if (state_ != State::NeedPassword)
            login();
        return;
    }
    call("GET", "/api/status", {}, [this](int http, const QJsonObject &o) {
        if (http != 200)
            return;
        status_ = o;
        recording_.clear();
        for (const auto &v : o["cams"].toArray())
            if (v.toObject()["state"].toString() == "recording")
                recording_.insert(v.toObject()["id"].toString());
        emit changed();
        emit statusUpdated();
        if (config_.isEmpty())
            fetchConfig();
    });
}

void RecServer::refresh()
{
    if (state_ == State::NeedPassword)
        setState(State::Unknown);
    poll();
    fetchConfig();
}

void RecServer::fetchConfig()
{
    call("GET", "/api/config", {}, [this](int http, const QJsonObject &o) {
        if (http != 200)
            return;
        config_ = o;
        emit configChanged();
        migrateTasks();
    });
}

QVector<RecordTask> RecServer::tasks() const
{
    QVector<RecordTask> out;
    for (const auto &v : config_["tasks"].toArray())
        out.push_back(RecordTask::fromJson(v.toObject()));
    return out;
}

bool RecServer::records(const QString &camId) const
{
    for (const auto &v : config_["cams"].toArray())
        if (v.toObject()["id"].toString() == camId)
            return true;
    return false;
}

// Задания прежней записи по расписанию (в программе) переносятся в службу один раз
void RecServer::migrateTasks()
{
    if (migrated_)
        return;
    migrated_ = true;
    const QByteArray pending = QSettings().value("recserver/pendingRestore").toByteArray();
    if (!pending.isEmpty()) {
        const auto restore = QJsonDocument::fromJson(pending).object();
        if (!restore.value("tasks").isArray() || !restore.value("volumes").isArray()) {
            QSettings().setValue("recserver/restoreError", tr("Некорректные данные службы записи."));
            return;
        }
        QVector<RecordTask> restoredTasks;
        for (const auto &v : restore.value("tasks").toArray())
            restoredTasks.push_back(RecordTask::fromJson(v.toObject()));
        saveVolumes(restore.value("volumes").toArray(), [this, restoredTasks](const QString &err) {
            if (!err.isEmpty()) {
                QSettings().setValue("recserver/restoreError", err);
                return;
            }
            saveTasks(restoredTasks, [this](const QString &error) {
                QSettings s;
                if (!error.isEmpty()) {
                    s.setValue("recserver/restoreError", error);
                    return;
                }
                s.remove("recserver/pendingRestore");
                s.remove("recserver/restoreError");
                store_->setRecordTasks({});
            });
        });
        return;
    }
    const QVector<RecordTask> old = store_->recordTasks();
    if (old.isEmpty() || !config_["tasks"].toArray().isEmpty())
        return;
    saveTasks(old, [this](const QString &err) {
        if (err.isEmpty())
            store_->setRecordTasks({});
    });
}

QJsonObject RecServer::camJson(const QString &camId) const
{
    QString devId;
    int ch = 1;
    if (!parseChannelId(camId, &devId, &ch))
        return {};
    const DeviceInfo *d = store_->device(devId);
    if (!d)
        return {};
    QString name = channelTitle(*d, ch);
    if (name.isEmpty())
        name = d->channels <= 1 ? d->name : tr("Канал %1").arg(ch);
    return QJsonObject{{"id", camId},
                       {"name", name},
                       {"device", d->name},
                       {"mainUrl", buildStreamUrl(*d, ch, true)},
                       {"subUrl", buildStreamUrl(*d, ch, false)},
                       {"tcp", d->tcp},
                       {"vendor", d->vendor},
                       {"host", d->host},
                       {"httpPort", d->httpPort},
                       {"user", d->user},
                       {"password", d->password},
                       {"channel", ch}};
}

void RecServer::saveTasks(const QVector<RecordTask> &tasks, std::function<void(const QString &)> done)
{
    QJsonArray ta, ca;
    QSet<QString> cams;
    for (const auto &t : tasks) {
        ta.append(t.toJson());
        for (const QString &c : t.cameras)
            cams.insert(c);
    }
    for (const QString &c : cams) {
        const QJsonObject o = camJson(c);
        if (!o.isEmpty())
            ca.append(o);
    }
    call("PUT", "/api/tasks", QJsonObject{{"tasks", ta}, {"cams", ca}}, [this, done](int http, const QJsonObject &o) {
        if (http == 200)
            fetchConfig();
        if (done)
            done(http == 200 ? QString() : o["error"].toString(tr("Служба записи не отвечает")));
    });
}

void RecServer::pushCams()
{
    if (state_ != State::Online)
        return;
    QJsonArray ca;
    for (const auto &v : config_["cams"].toArray()) {
        const QJsonObject o = camJson(v.toObject()["id"].toString());
        if (!o.isEmpty())
            ca.append(o);
    }
    if (ca.isEmpty())
        return;
    call("PUT", "/api/cams", QJsonObject{{"cams", ca}}, [this](int http, const QJsonObject &o) {
        if (http == 200 && o["updated"].toInt() > 0)
            fetchConfig();
    });
}

void RecServer::saveVolumes(const QJsonArray &volumes, std::function<void(const QString &)> done)
{
    call("PUT", "/api/volumes", QJsonObject{{"volumes", volumes}}, [this, done](int http, const QJsonObject &o) {
        if (http == 200) {
            fetchConfig();
            QTimer::singleShot(1500, this, &RecServer::poll);
        }
        if (done)
            done(http == 200 ? QString() : o["error"].toString(tr("Служба записи не отвечает")));
    });
}

void RecServer::changePassword(const QString &newPassword, std::function<void(const QString &)> done)
{
    call("POST", "/api/password", QJsonObject{{"password", newPassword}}, [newPassword, done](int http, const QJsonObject &o) {
        if (http == 200) {
            storePass(newPassword);
            QMutexLocker l(&g_tokenM);
            g_token = o["token"].toString().toLatin1();
        }
        if (done)
            done(http == 200 ? QString() : o["error"].toString(tr("Служба записи не отвечает")));
    });
}

void RecServer::setPassword(const QString &password)
{
    storePass(password);
    setState(State::Unknown);
    login();
}

// ---------------- Как у прежней записи по расписанию ----------------

int RecServer::activeCount() const
{
    int n = 0;
    for (const auto &v : status_["cams"].toArray())
        n += v.toObject()["state"].toString() == "recording" ? 1 : 0;
    return n;
}

QStringList RecServer::activeNames() const
{
    QStringList out;
    for (const auto &v : status_["cams"].toArray()) {
        const QJsonObject o = v.toObject();
        if (o["state"].toString() == "recording")
            out << o["name"].toString();
    }
    out.sort();
    return out;
}

QVector<QPair<QString, QString>> RecServer::active() const
{
    QVector<QPair<QString, QString>> out;
    for (const auto &v : status_["cams"].toArray()) {
        const QJsonObject o = v.toObject();
        out.push_back({o["id"].toString(), o["name"].toString()});
    }
    return out;
}

QStringList RecServer::problems() const
{
    QStringList out;
    if (state_ == State::NeedPassword)
        out << tr("Служба записи: неверный пароль службы (Настройки → «Сервер записи»)");
    else if (state_ == State::Offline && (!config_.isEmpty() || serviceState() >= 0))
        out << tr("Служба записи: %1").arg(stateText());
    for (const auto &v : status_["problems"].toArray())
        out << v.toString();
    return out;
}

QStringList RecServer::pausedNames() const
{
    QStringList out;
    for (const auto &v : status_["paused"].toArray())
        out << v.toObject()["name"].toString();
    return out;
}

void RecServer::stopAll()
{
    call("POST", "/api/control", QJsonObject{{"action", "stopAll"}}, [this](int, const QJsonObject &) { poll(); });
}

void RecServer::stopCamera(const QString &camId)
{
    call("POST", "/api/control", QJsonObject{{"action", "stopCam"}, {"cam", camId}}, [this](int, const QJsonObject &) { poll(); });
}

void RecServer::resumeAll()
{
    call("POST", "/api/control", QJsonObject{{"action", "resume"}}, [this](int, const QJsonObject &) { poll(); });
}

// ---------------- Архив ----------------

void RecServer::days(const QString &camId, const QDate &from, const QDate &to, std::function<void(bool, const QVector<QDate> &)> done)
{
    QUrlQuery q;
    q.addQueryItem("cam", camId);
    q.addQueryItem("from", from.toString(Qt::ISODate));
    q.addQueryItem("to", to.toString(Qt::ISODate));
    call("GET", "/api/days?" + q.toString(QUrl::FullyEncoded), {}, [done](int http, const QJsonObject &o) {
        QVector<QDate> result;
        const bool ok = http == 200 && o.value("days").isArray();
        if (ok) {
            for (const auto &v : o.value("days").toArray())
                result << QDate::fromString(v.toString(), Qt::ISODate);
        }
        done(ok, result);
    });
}

void RecServer::day(const QString &camId, const QDate &d, std::function<void(const QVector<RecordSegment> &, const QString &)> done)
{
    QUrlQuery q;
    q.addQueryItem("cam", QString::fromLatin1(QUrl::toPercentEncoding(camId)));
    q.addQueryItem("date", d.toString("yyyy-MM-dd"));
    call("GET", "/api/day?" + q.toString(QUrl::FullyEncoded), {}, [done](int http, const QJsonObject &o) {
        QVector<RecordSegment> segs;
        if (http != 200) {
            done(segs, o["error"].toString(tr("Служба записи не отвечает")));
            return;
        }
        auto kindOf = [](const QString &k) {
            if (k == "a")
                return RecordSegment::Alarm;
            if (k == "m" || k == "d")
                return RecordSegment::Motion;
            return RecordSegment::Continuous;
        };
        for (const auto &v : o["segments"].toArray()) {
            const QJsonObject s = v.toObject();
            segs.push_back({QDateTime::fromString(s["s"].toString(), "yyyy-MM-ddTHH:mm:ss"),
                            QDateTime::fromString(s["e"].toString(), "yyyy-MM-ddTHH:mm:ss"), kindOf(s["k"].toString())});
        }
        for (const auto &v : o["events"].toArray()) { // движение при постоянной записи — поверх
            const QJsonObject s = v.toObject();
            segs.push_back({QDateTime::fromString(s["s"].toString(), "yyyy-MM-ddTHH:mm:ss"),
                            QDateTime::fromString(s["e"].toString(), "yyyy-MM-ddTHH:mm:ss"), kindOf(s["k"].toString())});
        }
        done(segs, QString());
    });
}

QString RecServer::playUrl(const QString &camId, const QDateTime &from, const QDateTime &to) const
{
    // Склейкой, не arg(): в закодированном id камеры есть «%2F», arg() принял бы его за подстановку
    QString u = QString("http://127.0.0.1:%1/api/play?cam=").arg(g_port) +
                QString::fromLatin1(QUrl::toPercentEncoding(camId)) + "&from=" + from.toString("yyyy-MM-ddTHH:mm:ss");
    if (to.isValid())
        u += "&to=" + to.toString("yyyy-MM-ddTHH:mm:ss");
    return u;
}

bool RecServer::isPlayUrl(const QString &url)
{
    return url.startsWith(QString("http://127.0.0.1:%1/api/").arg(g_port));
}

QByteArray RecServer::authHeaders()
{
    QMutexLocker l(&g_tokenM);
    return g_token.isEmpty() ? QByteArray() : "Authorization: Bearer " + g_token + "\r\n";
}

// ---------------- Служба на этом компьютере ----------------

int RecServer::serviceState()
{
#ifdef Q_OS_WIN
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm)
        return -1;
    SC_HANDLE svc = OpenServiceW(scm, L"DnoCamRecorder", SERVICE_QUERY_STATUS);
    int st = -1;
    if (svc) {
        SERVICE_STATUS s{};
        st = QueryServiceStatus(svc, &s) && s.dwCurrentState == SERVICE_RUNNING ? 1 : 0;
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
    return st;
#else
    QProcess p;
    p.start("systemctl", {"is-active", "dnocam-recorder.service"});
    if (!p.waitForFinished(3000))
        return -1;
    const QString out = QString::fromLatin1(p.readAllStandardOutput()).trimmed();
    if (out == "active")
        return 1;
    QProcess e;
    e.start("systemctl", {"cat", "dnocam-recorder.service"});
    e.waitForFinished(3000);
    return e.exitCode() == 0 ? 0 : -1;
#endif
}

bool RecServer::available()
{
    static int cached = -1; // вариант установки за время работы программы не меняется
    if (cached < 0) {
#ifdef Q_OS_WIN
        cached = QFileInfo::exists(recorderExe()) || serviceState() >= 0 ? 1 : 0;
#else
        cached = QFileInfo::exists("/usr/bin/dnocam-recorder") || QFileInfo::exists(QCoreApplication::applicationDirPath() + "/dnocam-recorder")
                     ? 1 : 0;
#endif
    }
    return cached == 1;
}

bool RecServer::installService(QWidget *, QString *error)
{
#ifdef Q_OS_WIN
    if (!QFileInfo::exists(recorderExe())) {
        if (error)
            *error = tr("Не найден %1").arg(QDir::toNativeSeparators(recorderExe()));
        return false;
    }
    return runElevated(recorderExe(), "--install", error);
#else
    const int rc = QProcess::execute("pkexec", {"systemctl", "enable", "--now", "dnocam-recorder.service"});
    if (rc != 0 && error)
        *error = tr("Не удалось включить службу (systemctl, код %1). Установите пакет dnocam-viewer заново.").arg(rc);
    return rc == 0;
#endif
}

bool RecServer::startService(QWidget *parent, QString *error)
{
#ifdef Q_OS_WIN
    Q_UNUSED(parent)
    return runElevated(recorderExe(), "--start", error);
#else
    Q_UNUSED(parent)
    const int rc = QProcess::execute("pkexec", {"systemctl", "start", "dnocam-recorder.service"});
    if (rc != 0 && error)
        *error = tr("Не удалось запустить службу (код %1)").arg(rc);
    return rc == 0;
#endif
}
