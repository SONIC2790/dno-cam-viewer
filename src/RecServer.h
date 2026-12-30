#pragma once
#include "Archive.h"
#include "Model.h"

#include <QDate>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QSet>
#include <QTimer>

#include <functional>

class DeviceStore;
class QNetworkAccessManager;
class QWidget;

// Связь программы со службой записи (src/server, API на 127.0.0.1:8095).
// Пароль службы программа создаёт сама при первом подключении и хранит зашифрованным (настройки этого
// пользователя Windows / Linux). Задания и диски хранит служба; программа их показывает и меняет.
// Адреса и пароли камер из заданий программа передаёт службе и обновляет, когда они меняются в программе.
class RecServer : public QObject {
    Q_OBJECT
public:
    enum class State { Unknown, Offline, NeedPassword, Online };

    explicit RecServer(DeviceStore *store, QObject *parent = nullptr);
    ~RecServer() override;
    static RecServer *instance();

    State state() const { return state_; }
    QString stateText() const;
    const QJsonObject &status() const { return status_; }
    const QJsonObject &config() const { return config_; }
    QVector<RecordTask> tasks() const;
    bool records(const QString &camId) const; // камера есть в заданиях службы
    bool isRecording(const QString &camId) const { return recording_.contains(camId); } // пишется прямо сейчас
    static bool recordingNow(const QString &camId) { return instance() && instance()->isRecording(camId); }
    quint16 port() const;

    // Как у прежней записи по расписанию (индикатор в заголовке, меню, трей)
    int activeCount() const;
    QStringList activeNames() const;
    QStringList problems() const;
    QStringList pausedNames() const;
    QVector<QPair<QString, QString>> active() const;
    void stopAll();
    void stopCamera(const QString &camId);
    void resumeAll();
    void shutdown() {}

    // Изменения (done — пустая строка при успехе)
    void saveTasks(const QVector<RecordTask> &tasks, std::function<void(const QString &)> done);
    void saveVolumes(const QJsonArray &volumes, std::function<void(const QString &)> done);
    void changePassword(const QString &newPassword, std::function<void(const QString &)> done);
    void setPassword(const QString &password); // пароль службы для входа (если задан на другом компьютере / пользователе)
    void refresh();

    // Архив службы
    void day(const QString &camId, const QDate &day, std::function<void(const QVector<RecordSegment> &, const QString &)> done);
    void days(const QString &camId, const QDate &from, const QDate &to, std::function<void(bool, const QVector<QDate> &)> done);
    QString playUrl(const QString &camId, const QDateTime &from, const QDateTime &to = QDateTime()) const;
    static bool isPlayUrl(const QString &url);
    // Заголовок авторизации для FFmpeg (опция http «headers»); вызывается из потоков приёма
    static QByteArray authHeaders();

    // Служба на этом компьютере: -1 — не установлена, 0 — остановлена, 1 — работает
    static int serviceState();
    // Установлен ли сервер записи (вариант установки «Полная»). Нет — всё, что про службу, скрыто.
    static bool available();
    // Установить / запустить (с повышением прав: UAC в Windows, pkexec в Linux)
    static bool installService(QWidget *parent, QString *error);
    static bool startService(QWidget *parent, QString *error);

signals:
    void statusUpdated();
    void changed();       // состояние, запись, диски
    void configChanged(); // задания / диски

private:
    using Cb = std::function<void(int http, const QJsonObject &body)>;
    void call(const QByteArray &method, const QString &path, const QJsonObject &body, Cb cb, bool auth = true);
    void login();
    void poll();
    void fetchConfig();
    void migrateTasks();
    void pushCams();
    QJsonObject camJson(const QString &camId) const;
    void setState(State s);

    DeviceStore *store_;
    QNetworkAccessManager *nam_;
    QTimer timer_;
    QTimer camsTimer_;
    State state_ = State::Unknown;
    QJsonObject status_, config_;
    QSet<QString> recording_;
    bool loggingIn_ = false;
    bool migrated_ = false;
    QString lastError_;
};
