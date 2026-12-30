#pragma once
#include <QHash>
#include <QJsonDocument>
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <QUrlQuery>

#include <memory>

class DeviceStore;
class PtzClient;
class QTcpServer;
class QTcpSocket;
class StreamDecoder;
class TlsServer;

// Веб-интерфейс: программа сама работает веб-сервером (HTTP). Страница (resources/web) — живое видео сеткой,
// архив, PTZ; вход — пользователи программы (Настройки → Безопасность).
// Видео в браузер: поток с камеры без перекодирования, упакованный во фрагментированный MP4 (Media Source
// Extensions). Подключения к камерам общие с программой (StreamManager). Если браузер не умеет кодек
// (H.265 в части браузеров) — кадры JPEG.
class WebServer : public QObject {
    Q_OBJECT
public:
    explicit WebServer(DeviceStore *store, QObject *parent = nullptr);
    ~WebServer() override;

    bool start(quint16 port, QString *error);
    void stop();
    bool isRunning() const;
    quint16 port() const { return port_; }
    bool isHttps() const { return tls_ != nullptr; }
    static QStringList localUrls(quint16 port); // http://<адрес>:<порт>/ для подсказки в настройках

    // Настройки (на этом компьютере)
    static bool enabledSetting();
    static quint16 portSetting();
    static void saveSettings(bool enabled, quint16 port);

    void setLocalSettingsOpen(bool open) { localSettingsOpen_ = open; }
signals:
    void displaySettingsChanged(bool info, bool stretch);
public:
    struct Request {
        QByteArray method;
        QString path;
        QUrlQuery query;
        QHash<QByteArray, QByteArray> headers; // имена в нижнем регистре
        QByteArray body;
        QString peer;
    };

private:
    struct Session {
        QString user, role;
        qint64 expiresMs = 0;
        bool recorderOnly = false;
        QString passwordHash;
    };
    struct FrameHold {
        std::shared_ptr<StreamDecoder> dec;
        qint64 lastMs = 0;
    };

    bool localSettingsOpen_ = false, savingTasks_ = false;
    void adminDevices(QTcpSocket *s, const Request &r);
    void adminDisks(QTcpSocket *socket);
    void adminUsers(QTcpSocket *s, const Request &r, const QString &user);
    void adminSettings(QTcpSocket *s, const Request &r, const QString &user);
    void onConnection();
    void handle(QTcpSocket *s, const Request &r);
    const Session *session(const Request &r);
    void apiLogin(QTcpSocket *s, const Request &r);
    void apiTree(QTcpSocket *s, const QString &user);
    void apiViews(QTcpSocket *s, const QString &user,bool deviceBookmarks);
    void apiFrame(QTcpSocket *s, const Request &r);
    void apiArchiveDay(QTcpSocket *s, const Request &r);
    void apiStream(QTcpSocket *s, const Request &r, bool archive);
    void apiAudio(QTcpSocket *s, const Request &r);
    void apiPtz(QTcpSocket *s, const Request &r, const QString &what);
    PtzClient *ptzFor(const QString &camId);
    void staticFile(QTcpSocket *s, const QString &path);

    DeviceStore *store_;
    QTcpServer *server_ = nullptr;
    TlsServer *tls_ = nullptr; // HTTPS: внешний порт — TLS, этот сервер — только на 127.0.0.1
    quint16 port_ = 0;
    QByteArray cookieFlags() const;
    QHash<QString, Session> sessions_;
    QHash<QString, QPair<int, qint64>> fails_; // адрес → (неудачных входов, заблокирован до)
    QHash<QString, QPointer<PtzClient>> ptz_;
    QHash<QString, qint64> ptzUntil_; // движение без подтверждения от браузера дольше — стоп
    QHash<QString, FrameHold> frames_;
    QTimer housekeeping_;
};
