#pragma once
#include "Model.h"
#include "RemoteSession.h"

#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QTimer>
#include <functional>

// Конфигурация: группы, устройства, виды. JSON-файл в каталоге настроек пользователя.
class DeviceStore : public QObject {
    Q_OBJECT
public:
    explicit DeviceStore(QObject *parent = nullptr);

    // Серверная копия живёт только в памяти, отдельно от локальной конфигурации.
    void loadRemote(RemoteSession *session, bool archive);
    QString clientKey() const;
    bool saveClient();
    void loadClient();
    QString exportDir() const;
    void setExportDir(const QString &dir) { exportDir_ = dir; scheduleSave(); }
    RemoteSession *remote() const { return remote_; }
    QString configPath() const { return path_; }
    bool load();
    bool save();
    bool saveDialogSettings(const std::function<void()> &apply);
    void scheduleSave();
    QJsonObject portableConfig() const;
    bool writeImportedConfig(QJsonObject root);

    // Перенос на другой компьютер: всё дерево — группы (с иерархией), устройства со своими именами каналов, виды.
    // id групп и устройств сохраняются, поэтому ссылки видов остаются валидны. Пароли — зашифрованы паролем файла
    // (пустой passphrase — без паролей; на другом ПК ключ этого компьютера не подходит, поэтому только так).
    QByteArray exportTree(const QString &passphrase) const;
    struct ImportStat {
        int devices = 0, groups = 0, views = 0, skipped = 0, noPass = 0;
    };
    // passphrase пуст — зашифрованные пароли не восстанавливаются (их на другом ПК вводят заново).
    // wrongPass = true — passphrase не подошёл: импорт не выполнен, спросить пароль и повторить.
    bool importTree(const QByteArray &data, const QString &passphrase, ImportStat *stat, bool *wrongPass, QString *error);
    static bool looksLikeTree(const QByteArray &head);
    static bool treeHasPasswords(const QByteArray &data); // есть ли в файле зашифрованные пароли

    // Группы
    const QVector<GroupInfo> &groups() const { return groups_; }
    const GroupInfo *group(const QString &id) const;
    QString groupPath(const QString &id) const; // «Здание 1 / Этаж 2»
    QString addGroup(const QString &name, const QString &parentId);
    void renameGroup(const QString &id, const QString &name);
    void moveGroup(const QString &id, const QString &newParent);
    void removeGroup(const QString &id); // устройства переходят в родительскую группу
    bool isDescendant(const QString &groupId, const QString &ancestorId) const;

    // Устройства
    const QVector<DeviceInfo> &devices() const { return devices_; }
    const DeviceInfo *device(const QString &id) const;
    const DeviceInfo *deviceByHost(const QString &host) const;
    bool saveRemoteDevice(DeviceInfo device,bool remove);
    QString addDevice(DeviceInfo d);
    void updateDevice(const DeviceInfo &d);
    void moveDevice(const QString &id, const QString &groupId);
    void removeDevices(const QVector<QString> &ids);
    QVector<QString> devicesInGroup(const QString &groupId, bool recursive) const;
    // Своё имя канала — хранится только на этом компьютере, на регистраторе не меняется. Пустое — сброс.
    void setChannelAlias(const QString &deviceId, int channel, const QString &name);
    // Сколько паролей не удалось расшифровать при загрузке (настройки перенесены с другого компьютера)
    int lostPasswords() const { return lostPasswords_; }

    // Каналы
    bool channel(const QString &channelId, CameraInfo *out) const;
    QVector<QString> channelsOfDevice(const QString &deviceId) const;
    QVector<QString> channelsInGroup(const QString &groupId) const;

    // Состояние связи (не сохраняется)
    enum class Online { Unknown, Online, Offline };
    Online online(const QString &deviceId) const { return online_.value(deviceId, Online::Unknown); }
    void setOnline(const QString &deviceId, bool on);
    int onlineCount() const;

    // Виды
    QVector<ViewInfo> &views() { return views_; }
    ViewInfo *view(const QString &id);
    QString addView(const QString &name, const QString &layout);
    void removeView(const QString &id);
    QString currentViewId() const { return currentView_; }
    void setCurrentViewId(const QString &id) { currentView_ = id; scheduleSave(); }

    // Настройки
    QString hwDecode() const { return hwDecode_; }
    void setHwDecode(const QString &v) { hwDecode_ = v; scheduleSave(); }
    int mainStreamThreshold() const { return mainThreshold_; }
    void setMainStreamThreshold(int v) { mainThreshold_ = v; scheduleSave(); }
    QString recordDir() const;   // по умолчанию «Видео/DNO.CAM Viewer»
    QString snapshotDir() const; // по умолчанию «Изображения/DNO.CAM Viewer»
    void setRecordDir(const QString &d) { recordDir_ = d; scheduleSave(); }
    void setSnapshotDir(const QString &d) { snapshotDir_ = d; scheduleSave(); }

    // Мониторы: на каком мониторе главное окно и какие доп. экраны (с каким видом) открывать.
    // Монитор определяется по имени системы (Windows: \.\DISPLAY2) — оно не меняется, пока монитор в том же разъёме.
    struct MonitorCfg {
        QString screen;        // QScreen::name()
        QString title;         // для показа: модель и разрешение на момент настройки
        QString viewId;        // вид на этом мониторе
        bool autoOpen = false; // открывать доп. экран при запуске / подключении монитора
    };
    const QVector<MonitorCfg> &monitors() const { return monitors_; }
    const MonitorCfg *monitor(const QString &screen) const;
    void setMonitor(const MonitorCfg &m);       // добавить или заменить по screen
    void setMonitors(const QVector<MonitorCfg> &list) { monitors_ = list; scheduleSave(); }
    QString mainScreen() const { return mainScreen_; } // монитор главного окна (пусто — где было)
    void setMainScreen(const QString &s) { mainScreen_ = s; scheduleSave(); }

    // Запись по расписанию
    const QVector<RecordTask> &recordTasks() const { return recordTasks_; }
    void setRecordTasks(const QVector<RecordTask> &list);

    // Пользователи и доступ
    struct User {
        QString name;
        QString role; // "admin" | "operator"
        QString salt; // base64
        QString hash; // base64, PBKDF2-HMAC-SHA256
        // Права на каналы (у администратора — всегда все). Новые камеры ограниченному пользователю не видны,
        // пока их не отметят.
        bool allCams = true; // живое видео (и PTZ, звук, ручная запись) — все каналы
        QStringList cams;    // иначе — только эти каналы (channelId)
        bool allArch = true; // архив (и выгрузка из архива) — все каналы
        QStringList arch;    // иначе — только эти
    };
    enum class Right { Live, Archive, Any }; // Any — хотя бы одно из прав (показ в списке устройств)
    // Может ли пользователь смотреть канал (в программе и в вебе).
    // Пустое имя — вход не выполнялся (защита выключена): всё. Неизвестный пользователь — ничего.
    bool canSee(const QString &user, const QString &channelId, Right r = Right::Any) const;
    // Кто вошёл в программу: от него зависят список устройств, плитки, архив (visible).
    void setViewer(const QString &user);
    QString viewer() const { return viewer_; }
    // При защите и без входа (автозапуск в трей до ввода пароля) не видно ничего
    bool visible(const QString &channelId, Right r = Right::Any) const
    {
        if (remote_) {
            const bool arch = r == Right::Archive || (r == Right::Any && archiveTree_);
            return (arch ? remote_->archive : remote_->live).contains(channelId);
        }
        return !securityEnabled() || (!viewer_.isEmpty() && canSee(viewer_, channelId, r));
    }
    // Автовход: при запуске программа входит под этим пользователем без пароля (пусто — окно входа)
    QString autoLoginUser() const { return autoLogin_; }
    void setAutoLoginUser(const QString &u) { autoLogin_ = u; scheduleSave(); }
    const User *user(const QString &name) const;
    // Защита файла настроек от правки вне программы (подпись раздела доступа, см. verifiedSecurity)
    bool securityRestored() const { return securityRestored_; } // правку отменили — сохранённые настройки
    bool securityTampered() const { return securityTampered_; } // восстановить не из чего — не запускаться
    QVector<User> &users() { return users_; }
    const QVector<User> &users() const { return users_; }
    bool securityEnabled() const { return securityOn_ && !users_.isEmpty(); } // вход в программу по паролю
    bool securityOn() const { return securityOn_; }                           // галочка «Защищать программу»
    bool hasUsers() const { return !users_.isEmpty(); }                        // есть кому входить в веб-интерфейс
    void setSecurityEnabled(bool on) { securityOn_ = on; scheduleSave(); }
    bool exitNeedsAdmin() const { return exitNeedsAdmin_; }
    void setExitNeedsAdmin(bool on) { exitNeedsAdmin_ = on; scheduleSave(); }
    bool lockOnTray() const { return lockOnTray_; }
    void setLockOnTray(bool on) { lockOnTray_ = on; scheduleSave(); }
    int autoLockMinutes() const { return autoLockMin_; }
    void setAutoLockMinutes(int m) { autoLockMin_ = m; scheduleSave(); }
    QString lastUser() const { return lastUser_; }
    void setLastUser(const QString &u) { lastUser_ = u; scheduleSave(); }

signals:
    void devicesChanged();                     // состав / группы / имена
    void deviceUpdated(const QString &id);     // параметры конкретного устройства
    void onlineChanged(const QString &id);
    void namesChanged(const QString &id);      // локальные имена каналов (без переподключения)
    void recordTasksChanged();                 // задания записи по расписанию
    void accessChanged();                      // сменился вошедший пользователь или его список каналов

private:
    RemoteSession *remote_ = nullptr;
    bool archiveTree_ = false;
    QString exportDir_;
    QString path_;
    QVector<GroupInfo> groups_;
    QVector<DeviceInfo> devices_;
    QVector<ViewInfo> views_;
    QHash<QString, Online> online_;
    QString currentView_;
    QString hwDecode_ = "auto";
    int mainThreshold_ = 540;
    QString recordDir_, snapshotDir_;
    QVector<User> users_;
    bool securityOn_ = false;
    bool exitNeedsAdmin_ = false;
    bool lockOnTray_ = true;
    int autoLockMin_ = 0;
    QString lastUser_;
    QString viewer_;
    bool securityRestored_ = false;
    bool securityTampered_ = false;
    bool needResave_ = false;
    QJsonObject verifiedSecurity(const QJsonObject &fileSec);
    QJsonObject configJson(bool portable) const;
    bool writeConfig(QJsonObject root);
    static constexpr const char *kSealKey = "security/seal";
    static constexpr const char *kSealedKey = "security/sealed";
    QString autoLogin_;
    int lostPasswords_ = 0;
    QVector<MonitorCfg> monitors_;
    QString mainScreen_;
    QVector<RecordTask> recordTasks_;
    QTimer saveTimer_;
};
