#pragma once
#include <QMainWindow>
#include <QMap>
#include <QPointer>

class ArchivePage;
class IncidentLog;
class RecServer;
class PtzPanel;
class WebServer;
class DevicesPage;
class MonitorWindow;
class QScreen;
class DeviceStore;
class DeviceTree;
class ProbeQueue;
class StatusMonitor;
class VideoGrid;
class QButtonGroup;
class QComboBox;
class QLabel;
class QSplitter;
class QStackedWidget;
class QToolButton;
class QSystemTrayIcon;
class QAction;
class QWidget;

class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    explicit MainWindow(DeviceStore *store, QWidget *parent = nullptr);
    // Встроенная страница просмотра клиента использует те же виды и дополнительные мониторы.
    void suspendClient(bool hidden);
    void stopClient();
    int manualRecordingCount() const;
    void clientSettings(bool monitors = false);
    void toggleClientPanel() { setPanelHidden(!panelHidden_); }
    VideoGrid *clientGrid() const { return grid_; }
signals:
    void clientArchive(const QString &id);
    void clientFullscreen();
    void clientPreferencesChanged();
    void clientLocalModeRequested();
public:
    void setUser(const QString &name, const QString &role); // вход выполнен (или защита выключена)
    // Автозапуск: сразу в трей, окно не показывается. При защите паролем вход — при открытии окна из трея
    void startInTray();
    Q_INVOKABLE void restoreViewer(QString path);
    static bool closeToTray();          // «Закрыть» прячет в трей (настройка, по умолчанию да)
    static void setCloseToTray(bool on);
    void saveWindowSettings();

protected:
    void closeEvent(QCloseEvent *e) override;
    void keyPressEvent(QKeyEvent *e) override;
    bool eventFilter(QObject *o, QEvent *e) override;

private:
    void initClient();
    QWidget *buildHeader();
    QWidget *buildLivePage();
    QWidget *buildBottomBar();
    void refreshViews();
    void switchView(const QString &id);
    void saveCurrentView();
    void setLayoutName(const QString &name);
    void toggleFullscreen();
    void updateHeaderInfo();
    void applyRole();
    bool isAdmin() const;
    void lockScreen();
    void switchUser();
    void openSettings(bool monitorsTab = false, bool recordingTab = false);
    void showFolderBlocked(const QString &preferred, const QString &used);

    // ---- Доп. экраны (несколько мониторов) ----
public:
    static QString screenTitle(QScreen *s);           // «DELL U2419H · 1920×1080»
private:
    void wireGrid(VideoGrid *g);                      // общие связи сетки (свойства, имена, архив…)
    bool viewBusy(const QString &viewId, const QString &exceptScreen = QString()) const;
    QString freeViewFor(const QString &screen, const QString &preferred);
    void openMonitor(QScreen *screen, const QString &viewId = QString());
    void closeMonitor(const QString &screen, bool byApp);
    void applyMonitorConfig();                        // при запуске и после настроек
    void fillScreensMenu(class QMenu *m);
    QMap<QString, QPointer<MonitorWindow>> monitorWins_;

    IncidentLog *incidents_;
    QToolButton *incidentsButton_;
    DeviceStore *store_;
    ProbeQueue *probes_;
    StatusMonitor *monitor_;
    QWidget *header_;
    class QAbstractButton *devicesTab_ = nullptr;
    QStackedWidget *stack_;
    QSplitter *splitter_;
    QWidget *leftPanel_;
    QWidget *bottomBar_;
    DeviceTree *tree_;
    VideoGrid *grid_;
    DevicesPage *devicesPage_;
    ArchivePage *archivePage_;
    RecServer *scheduler_ = nullptr; // связь со службой записи
    PtzPanel *ptzPanel_ = nullptr;          // окно PTZ (одно на программу)
    WebServer *web_ = nullptr;              // веб-интерфейс
    QString webSig_;
    void applyWebSettings(bool showErrors);
    void showPtz(const QString &camId);
    QToolButton *schedBtn_ = nullptr;      // индикатор «Запись: N» в заголовке
    void updateSchedBtn();
    void fillSchedMenu(class QMenu *m);
    // Трей
    void setupTray();
    void hideToTray();
    void showFromTray();
    void switchWorkspace();
    bool switchingWorkspace_ = false;
    void quitApp(); // настоящий выход (меню трея)
    QSystemTrayIcon *tray_ = nullptr;
    QAction *trayStatus_ = nullptr;
    bool quitting_ = false;
    bool needLogin_ = false;  // окно спрятано при включённой защите — при открытии спросить пароль
    bool trayHintShown_ = false;
    QComboBox *viewBox_;
    QButtonGroup *layoutGroup_;
    QLabel *clock_;
    QLabel *headerInfo_;
    QLabel *streamsInfo_;
    bool loadingView_ = false;
    qint64 statsHoldUntil_ = 0;
    QString user_, role_;
    QToolButton *userBtn_ = nullptr;
    QToolButton *settingsBtn_ = nullptr;
    QToolButton *panelBtn_ = nullptr; // свернуть / развернуть список устройств
    bool panelHidden_ = false;
    void setPanelHidden(bool hidden);
    QToolButton *exportsBtn_ = nullptr; // окно выгрузок (появляется после первого задания)
    bool locked_ = false;
    bool exitConfirmed_ = false;
    qint64 lastActivity_ = 0;
};
