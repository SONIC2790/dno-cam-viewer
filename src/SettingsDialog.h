#pragma once
#include "DeviceStore.h"

#include <QDialog>

class QCheckBox;
class QLabel;
class QLineEdit;
class QSpinBox;
class QTableWidget;
class QTabWidget;

// Настройки программы (только для администратора): общие и безопасность.
class SettingsDialog : public QDialog {
    Q_OBJECT
public:
    SettingsDialog(DeviceStore *store, const QString &currentUser, QWidget *parent = nullptr);
    static constexpr int SwitchWorkspace = 2;
    void accept() override;
    void showMonitorsTab(); // открыть сразу на вкладке «Мониторы»
    void showRecordingTab(); // открыть сразу на вкладке «Сервер записи»
    // Что пишется сейчас (из планировщика) — показывается на вкладке записи
    void setRecordStatus(const QStringList &active, const QStringList &problems);
    void setWebStatus(bool running, quint16 port);

private:
    void loadServerSettings(class QDialogButtonBox *buttons);
    std::function<bool()> saveServerSettings_;
    QLabel *remoteStatus_ = nullptr;
    QWidget *buildGeneral();
    void exportConfiguration();
    void importConfiguration();
    QWidget *buildSecurity();
    QWidget *buildAbout();
    QWidget *buildMonitors();
    QWidget *buildRecording();
    QWidget *buildWeb();
    void updateWebHint();
    void refreshRecTasks();
    void editRecTask(int row); // -1 — новое
    bool collectMonitors(QVector<DeviceStore::MonitorCfg> &list, QString &screenName, QString &viewId);
    void refreshUsers();
    void addUser();
    void changePassword();
    void changeRole();
    void removeUser();
    void editCams();
    int totalChannels() const;
    int adminCount() const;
    QString selectedUser() const;

    DeviceStore *store_;
    QString currentUser_;
    QVector<DeviceStore::User> users_; // редактируемая копия

    QLineEdit *recDir_;
    QLineEdit *exportDir_ = nullptr;
    QLineEdit *snapDir_;
    QSpinBox *threshold_;
    QCheckBox *hw_;
    QCheckBox *autostart_;
    QCheckBox *tray_;
    QCheckBox *secOn_;
    QCheckBox *exitAdmin_;
    QCheckBox *lockOnTray_;
    QSpinBox *autoLock_;
    class QComboBox *autoLogin_ = nullptr;
    QTableWidget *table_;
    QTableWidget *monTable_ = nullptr;
    QTabWidget *tabs_ = nullptr;
    int monitorsTab_ = -1;
    int recordingTab_ = -1;
    QTableWidget *recTable_ = nullptr;
    QLabel *recStatus_ = nullptr;
    QVector<RecordTask> recTasks_; // редактируемая копия
    bool recDirty_ = false;         // задания меняли — передать службе при «Сохранить»
    QLabel *srvState_ = nullptr;
    class QPushButton *srvInstall_ = nullptr;
    QTableWidget *volTable_ = nullptr;
    QLabel *volInfo_ = nullptr;
    void refreshServer();
    void fillVolumeTable(const QJsonArray &volumes,bool defaultOnly);
    QHash<QString, QString> remotePasswords_;
    void addVolume();
    void editReserve();
    void removeVolume();
    class QJsonArray currentVolumes() const;
    QCheckBox *webOn_ = nullptr;
    QSpinBox *webPort_ = nullptr;
    QLabel *webUrls_ = nullptr;
    QLabel *webState_ = nullptr;
    QCheckBox *webHttps_ = nullptr;
    QLineEdit *webPfx_ = nullptr;
    QLineEdit *webPfxPass_ = nullptr;
    QLabel *webCert_ = nullptr;
    void updateCertInfo();
};
