#pragma once

#include <QJsonArray>
#include <QObject>
#include <QSet>

class DeviceStore;
class RecServer;
class QWidget;

class IncidentLog : public QObject {
    Q_OBJECT

public:
    IncidentLog(DeviceStore *store, RecServer *server, QObject *parent);
    void show(QWidget *parent);

private:
    void append(const QString &deviceId, const QString &deviceName, const QString &message);
    void save();

    QJsonArray entries_;
    QSet<QString> seenDevices_;
    QSet<QString> recordingFailures_;
    QString lastRecordingEvent_;
    bool serviceSeen_ = false;
    bool serviceOffline_ = false;
};
