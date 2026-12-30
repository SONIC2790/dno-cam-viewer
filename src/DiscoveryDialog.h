#pragma once
#include <QDialog>
#include <QHash>

class DeviceStore;
class ProbeQueue;
class PortScanner;
class HttpFingerprint;
class LanDiscovery;
struct FoundDevice;
class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;
class QTableWidget;

// Сканер сети: сразу при открытии ищет все камеры и регистраторы —
//  - фирменными протоколами (Dahua DHDiscover, Hikvision SADP) и ONVIF WS-Discovery;
//  - перебором адресов своих подсетей (и указанных диапазонов) по портам производителей
//    37777 Dahua, 8000 Hikvision, 34567 XMeye, 6036 TVT, 554 RTSP, 80 HTTP, 8899 ONVIF;
//  - производитель хостов только с HTTP/RTSP определяется по веб-интерфейсу.
class DiscoveryDialog : public QDialog {
    Q_OBJECT
public:
    DiscoveryDialog(DeviceStore *store, ProbeQueue *probes, QWidget *parent = nullptr);

private:
    void startAll();
    void stopAll();
    void checkDone();
    int rowOf(const QString &host) const;
    int ensureRow(const QString &host);
    void mergeFound(const FoundDevice &d);
    void setVendor(int row, const QString &vendor, bool weak = false);
    void setVendorManual(const QList<int> &rows, const QString &vendor); // выбран вручную — поиск не перетирает
    void addPorts(int row, const QList<int> &ports);
    void addSelected();
    void updateStatus();
    void probeHost(const QString &host);

    DeviceStore *store_;
    ProbeQueue *probes_;
    PortScanner *scanner_;
    HttpFingerprint *fingerprint_;
    LanDiscovery *lan_ = nullptr;
    bool lanRunning_ = false;
    bool scanRunning_ = false;
    struct Probe {
        QList<int> ports;
        int next = 0;
    };
    QHash<QString, Probe> pendingHttp_;

    QLineEdit *ranges_;
    QTableWidget *table_;
    QProgressBar *progress_;
    QLabel *status_;
    QLineEdit *user_;
    QLineEdit *pass_;
    QComboBox *group_;
    QComboBox *vendor_; // общий производитель для добавляемых (пусто — как определил поиск)
    QCheckBox *detect_;
    QPushButton *scanBtn_;
};
