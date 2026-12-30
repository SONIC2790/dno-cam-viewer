#pragma once
#include "DeviceProbe.h"
#include "Model.h"

#include <QDialog>

#include <functional>

class DeviceStore;
class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;
class QWidget;

// Добавление / изменение устройства (камера, регистратор) — по образцу SmartPSS «Вручную».
class DeviceDialog : public QDialog {
    Q_OBJECT
public:
    DeviceDialog(DeviceStore *store, const DeviceInfo &dev, bool isNew, QWidget *parent = nullptr);

    DeviceInfo device() const;

signals:
    void saveAndContinue(const DeviceInfo &d); // «Сохранить и продолжить»

private:
    void vendorChanged();
    void updatePreview();
    void runDetect(bool thenAccept, bool thenContinue);
    void runStreamTest();
    // После «Определить»: замер TCP и UDP на основном потоке, выбор транспорта, затем done
    void pickTransport(std::function<void()> done);
    void applyDetectedPorts(const ProbeResult &r);
    bool lanHost() const; // адрес из частной сети (10/8, 172.16/12, 192.168/16)
    bool validate();

    DeviceStore *store_;
    DeviceInfo base_;
    bool isNew_;
    bool detected_ = false;
    bool fromAuto_ = false; // определяли из «Автоматически» — следующее устройство тоже автоматически
    ProbeResult lastProbe_;

    QLineEdit *name_;
    QComboBox *vendor_;
    QLabel *vendorNote_;
    QLineEdit *host_;
    QSpinBox *port_;
    QSpinBox *rtspPort_;
    QSpinBox *httpPort_;
    QComboBox *group_;
    QLineEdit *user_;
    QLineEdit *pass_;
    QComboBox *type_;
    QSpinBox *channels_;
    QComboBox *transport_;
    QCheckBox *trust_;
    QWidget *customBox_;
    QLineEdit *customMain_;
    QLineEdit *customSub_;
    QLabel *infoLabel_;
    QLabel *preview_;
    QLabel *status_;
    QPushButton *detectBtn_;
    QPushButton *okBtn_;
    QPushButton *contBtn_ = nullptr;
};
