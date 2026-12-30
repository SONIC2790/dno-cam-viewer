#pragma once
#include <QJsonObject>
#include <QTimer>
struct RemoteSession;
#include "Model.h"

#include <QObject>
#include <QVector>

#include <functional>

class OnvifClient;

// Управление поворотной камерой (PTZ) одного канала.
// Dahua (и OEM): /cgi-bin/ptz.cgi; Hikvision: ISAPI PTZCtrl; остальные — ONVIF PTZ (ContinuousMove / Stop / пресеты).
// Если протокол производителя не ответил — пробуем ONVIF. Команды идут строго по очереди (стоп не обгонит старт);
// несколько движений подряд схлопываются в последнее.
class PtzClient : public QObject {
    Q_OBJECT
public:
    enum class Kind { None, Dahua, Hik, Onvif, Xiaomi };
    struct Preset {
        QString token; // номер (Dahua/Hik) или токен ONVIF
        QString name;
    };

    PtzClient(const DeviceInfo &dev, int channel, QObject *parent = nullptr);
    ~PtzClient() override;

    void useServer(RemoteSession *server,const QString &id);
    void probe(); // проверить поддержку → ready()
    Kind kind() const { return kind_; }
    QString kindName() const;
    bool hasFocus() const { return kind_ == Kind::Dahua; }
    const QVector<Preset> &presets() const { return presets_; }

    // pan: -1 влево / 1 вправо, tilt: 1 вверх / -1 вниз, zoom: 1 приблизить / -1 отдалить; всё 0 — стоп.
    // speed 1…8
    void move(int pan, int tilt, int zoom, int speed);
    void focus(int dir, int speed); // -1 ближе, 1 дальше, 0 — стоп (Dahua)
    void stop() { move(0, 0, 0, 1); }
    void gotoPreset(const QString &token);
    void savePreset(const QString &token, const QString &name); // token пусто — новый (ONVIF)
    void refreshPresets();

    // Кэш «есть ли PTZ у канала» на время работы программы: 1 — есть, 0 — нет, -1 — не проверяли
    static int known(const QString &camId);

signals:
    void ready(bool supported, const QString &message);
    void presetsChanged();
    void failed(const QString &message); // команда не прошла

private:
    using Reply = std::function<void(int http, const QByteArray &body)>;
    void http(const QByteArray &verb, const QString &path, const QByteArray &body, Reply cb);
    void enqueue(std::function<void()> cmd, bool isMove = false);
    void next();
    void done(bool supported, const QString &msg);

    void probeDahua();
    void probeHik();
    void probeOnvif();
    void xiaomiMotor(const QString &direction, Reply cb);
    void onvifProfiles();
    void cmdFinished(int http, const QString &what);

    void serverCommand(QByteArray action, QJsonObject data, bool repeat = false);
    RemoteSession *server_ = nullptr;
    QTimer *repeat_ = nullptr;
    DeviceInfo dev_;
    int channel_;
    QString camId_;
    Kind kind_ = Kind::None;
    QVector<Preset> presets_;
    // Очередь команд
    QVector<std::function<void()>> queue_;
    int pendingMoveIdx_ = -1; // индекс ещё не отправленного движения в очереди (для схлопывания)
    bool busy_ = false;
    QString dahuaCode_;   // последняя запущенная команда Dahua (её и останавливаем)
    bool authFailed_ = false;
    // ONVIF
    OnvifClient *onvif_ = nullptr;
    QString ptzUrl_, mediaUrl_, profile_;
    bool probed_ = false;
};
