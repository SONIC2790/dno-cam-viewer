#pragma once
#include "DeviceDetails.h"

#include <QDialog>

class DeviceStore;
class QLabel;
class QPushButton;
class QTabWidget;
class QTableWidget;

// Окно «Свойства»: модель, версии ПО, каналы и форматы потоков, диски, сеть, время и NTP.
// Немодальное, одно окно на устройство.
class DevicePropertiesDialog : public QDialog {
    Q_OBJECT
public:
    static void showFor(DeviceStore *store, const QString &deviceId, bool canEdit, QWidget *parent);
    // Своё имя канала (только на этом компьютере). camId — «<устройство>/<канал>»
    static void renameChannel(DeviceStore *store, const QString &camId, QWidget *parent);

    DevicePropertiesDialog(DeviceStore *store, const QString &deviceId, bool canEdit, QWidget *parent = nullptr);
    ~DevicePropertiesDialog() override;

private:
    void refresh();
    void fill(const DeviceDetails &d);
    void fillChannels();
    void probeStreams();
    QString reportText() const;
    void updateHeader();

    DeviceStore *store_;
    QString id_;
    bool canEdit_;
    DeviceDetails det_;
    bool loaded_ = false;
    QLabel *title_, *subtitle_, *status_, *banner_;
    QTabWidget *tabs_;
    QTableWidget *general_, *channels_, *disks_, *network_;
    QPushButton *refreshBtn_, *rtspBtn_, *copyBtn_;
    int generation_ = 0; // устаревшие ответы проверки RTSP отбрасываются
};
