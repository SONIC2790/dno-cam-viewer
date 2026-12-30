#pragma once
#include <QHash>
#include <QObject>
#include <QSet>
#include <QStringList>
#include <QTimer>

class DeviceStore;

// Разбор диапазонов: "192.168.1.1-254", "192.168.1.0/24", "192.168.1.64", через запятую/пробел/перевод строки.
QStringList expandIpRanges(const QString &text, QString *error = nullptr, int limit = 65536);

// Асинхронная проверка TCP-портов у множества адресов.
class PortScanner : public QObject {
    Q_OBJECT
public:
    explicit PortScanner(QObject *parent = nullptr);
    void start(const QStringList &hosts, const QList<int> &ports, int timeoutMs = 800, int parallel = 256);
    void stop();
    bool running() const { return running_; }

signals:
    void hostDone(const QString &host, const QList<int> &openPorts); // только хосты с открытыми портами
    void progress(int done, int total);
    void finished();

private:
    struct Job {
        QString host;
        int port;
    };
    void pump();
    QVector<Job> queue_;
    int next_ = 0;
    int inFlight_ = 0;
    int doneJobs_ = 0;
    int timeout_ = 800;
    int parallel_ = 256;
    int portsPerHost_ = 1;
    bool running_ = false;
    QHash<QString, QList<int>> open_;
    QHash<QString, int> remaining_;
};

// Периодическая проверка «в сети / не в сети» (TCP-подключение к RTSP-порту).
class StatusMonitor : public QObject {
    Q_OBJECT
public:
    StatusMonitor(DeviceStore *store, QObject *parent = nullptr);
    void checkNow();

private:
    DeviceStore *store_;
    QTimer timer_;
    bool busy_ = false;
};
