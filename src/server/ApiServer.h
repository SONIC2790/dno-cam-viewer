#pragma once
#include <QDateTime>
#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <QUrlQuery>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

class QTcpServer;
class QTcpSocket;
class ServerCore;
class Storage;

// API службы записи: HTTP только на 127.0.0.1 (программа на этом же компьютере; веб-интерфейс программы
// ходит сюда через программу). Вход — пароль службы → токен (Authorization: Bearer). Запросы с заголовком
// Origin (из браузера) и с чужим Host отклоняются: веб-страница не может управлять службой.
//   POST /api/setup {password}            — задать пароль (только пока он не задан)
//   POST /api/login {password}            → {token}
//   GET  /api/status                      — запись камер, диски, ошибки
//   GET  /api/config                      — задания, камеры (без паролей), диски
//   PUT  /api/tasks {tasks, cams}         — задания и камеры к ним (с паролями)
//   PUT  /api/cams {cams}                 — обновить адреса/пароли уже известных камер
//   PUT  /api/volumes {volumes}           — пул дисков
//   POST /api/control {action, cam}       — stopAll | stopCam | resume
//   GET  /api/day?cam=&date=гггг-мм-дд    — отрезки записи и события за сутки
//   GET  /api/days?cam=&from=&to=         — дни, в которые есть записи
//   GET  /api/play?cam=&from=&to=         — записанное видео потоком Matroska с момента from (местное время)
class ApiServer : public QObject {
    Q_OBJECT
public:
    ApiServer(ServerCore *core, Storage *storage, QObject *parent = nullptr);
    bool listen(quint16 port, QString *error);
    int playbacks() const;

    struct Request {
        QByteArray method;
        QString path;
        QUrlQuery query;
        QHash<QByteArray, QByteArray> headers;
        QByteArray body;
    };

private:
    void onConnection();
    void onReadyRead(QTcpSocket *s);
    void handle(QTcpSocket *s, const Request &r);
    bool authorized(const Request &r);
    QString newToken();
    void play(QTcpSocket *s, const Request &r);

    ServerCore *core_;
    Storage *storage_;
    QTcpServer *server_;
    quint16 port_ = 0;
    QHash<QString, qint64> tokens_; // токен → действует до
    int fails_ = 0;
    qint64 blockedUntil_ = 0;
};

// Выдача записи потоком: файлы камеры подряд с момента from, без перекодирования, единая шкала времени
// (разрывы между кусками — скачок времени, проигрыватель программы его пропускает).
class PlaybackSession : public QObject {
    Q_OBJECT
public:
    PlaybackSession(QTcpSocket *s, Storage *storage, const QString &camKey, const QDateTime &from, const QDateTime &to,
                    QObject *parent);
    ~PlaybackSession() override;
    static int count();
    // Запись очередного куска потока (вызывает FFmpeg из потока выдачи; ждёт, пока сокет разгрузится)
    int write(const uint8_t *buf, int size);

private:
    void run();
    void pump();


    QPointer<QTcpSocket> sock_;
    Storage *storage_;
    QString camKey_;
    QDateTime from_, to_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> done_{false};
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<QByteArray> q_;
    qint64 qBytes_ = 0;
    QTimer timer_;
};
