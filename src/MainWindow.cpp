#include "MainWindow.h"
#include "Auth.h"
#include "SettingsDialog.h"
#include "SystemLoad.h"
#include "DeviceProbe.h"
#include "DeviceStore.h"
#include "DevicePropertiesDialog.h"
#include "DeviceTree.h"
#include "DevicesPage.h"
#include "ArchivePage.h"
#include "NetTools.h"
#include "StreamDecoder.h"
#include "StreamManager.h"
#include "Theme.h"
#include "VideoGrid.h"
#include "MonitorWindow.h"
#include "IncidentLog.h"
#include "RecServer.h"
#include "RemoteViewer.h"
#include "DiskHealth.h"
#include "PtzPanel.h"
#include "WebServer.h"
#include "TlsServer.h"
#include "StreamLog.h"

#include <QApplication>
#include <QButtonGroup>
#include <QCloseEvent>
#include <QComboBox>
#include <QDateTime>
#include <QGuiApplication>
#include <QScreen>
#include <QWindow>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QSessionManager>
#include <QSettings>
#include <QSystemTrayIcon>
#include <QFileInfo>
#include <QSplitter>
#include <QStackedWidget>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

static QToolButton *iconBtn(const QString &icon, const QString &tip, QWidget *parent, bool checkable = false)
{
    auto *b = new QToolButton(parent);
    b->setIcon(Theme::icon(icon));
    b->setIconSize(QSize(20, 20));
    b->setToolTip(tip);
    b->setCheckable(checkable);
    b->setAutoRaise(true);
    return b;
}

MainWindow::MainWindow(DeviceStore *store, QWidget *parent) : QMainWindow(parent), store_(store)
{
    if (store_->remote()) {
        initClient();
        return;
    }
    setWindowTitle("DNO.CAM Viewer");
    resize(1600, 920);

    probes_ = new ProbeQueue(store_, this);
    monitor_ = new StatusMonitor(store_, this);

    header_ = buildHeader();
    stack_ = new QStackedWidget;
    stack_->addWidget(buildLivePage());
    scheduler_ = new RecServer(store_, this);
    incidents_ = new IncidentLog(store_, scheduler_, this);
    archivePage_ = new ArchivePage(store_);
    stack_->addWidget(archivePage_);
    connect(stack_, &QStackedWidget::currentChanged, this, [this](int i) {
        if (i == 1) {
            grid_->muteAudio();
            for (const auto &window : monitorWins_)
                if (window)
                    window->grid()->muteAudio();
        }
        archivePage_->setActive(i == 1);
    });
    devicesPage_ = new DevicesPage(store_, probes_);
    stack_->addWidget(devicesPage_);

    auto *central = new QWidget;
    auto *cl = new QVBoxLayout(central);
    cl->setContentsMargins(0, 0, 0, 0);
    cl->setSpacing(0);
    cl->addWidget(header_);
    cl->addWidget(stack_, 1);
    setCentralWidget(central);

    // Связи
    connect(tree_, &DeviceTree::showChannels, this, [this](const QVector<QString> &ids) {
        const int start = ids.size() == 1 && grid_->selectedCell() >= 0 ? grid_->selectedCell() : grid_->firstFreeCell();
        grid_->placeCameras(ids, start);
    });
    connect(tree_, &DeviceTree::addDevice, devicesPage_, &DevicesPage::addDevice);
    connect(tree_, &DeviceTree::editDevice, devicesPage_, &DevicesPage::editDevice);
    connect(grid_, &VideoGrid::cellsChanged, this, &MainWindow::saveCurrentView);
    connect(grid_, &VideoGrid::stats, this, [this](int streams, int playing) {
        if (QDateTime::currentMSecsSinceEpoch() < statsHoldUntil_)
            return; // пока показываем сообщение о снимке/записи
        streamsInfo_->setText(tr("Потоков: %1 · с видео: %2").arg(streams).arg(playing));
    });
    connect(store_, &DeviceStore::deviceUpdated, grid_, &VideoGrid::reloadDevice);
    // Своё имя канала: только перерисовать подписи, без переподключения
    connect(store_, &DeviceStore::namesChanged, grid_, [this] { grid_->update(); });
    connect(grid_, &VideoGrid::propertiesRequested, this, [this](const QString &camId) {
        QString devId;
        int ch = 0;
        if (parseChannelId(camId, &devId, &ch))
            DevicePropertiesDialog::showFor(store_, devId, isAdmin(), this);
    });
    connect(grid_, &VideoGrid::renameRequested, this,
            [this](const QString &camId) { DevicePropertiesDialog::renameChannel(store_, camId, this); });
    connect(grid_, &VideoGrid::ptzRequested, this, &MainWindow::showPtz);
    connect(grid_, &VideoGrid::fullscreenRequested, this, [this] {
        if (!isFullScreen())
            toggleFullscreen();
    });
    connect(grid_, &VideoGrid::folderBlocked, this, &MainWindow::showFolderBlocked);
    connect(grid_, &VideoGrid::archiveRequested, this, [this](const QString &camId) {
        if (isFullScreen())
            toggleFullscreen();
        stack_->setCurrentIndex(1);
        archivePage_->openCamera(camId);
    });
    // Вкладки в заголовке следуют за страницей (переходы из меню, полноэкранный режим)
    connect(stack_, &QStackedWidget::currentChanged, this, [this](int i) {
        if (auto *g = devicesTab_ ? devicesTab_->group() : nullptr)
            if (QAbstractButton *b = g->button(i))
                b->setChecked(true);
    });
    connect(archivePage_, &ArchivePage::folderBlocked, this, &MainWindow::showFolderBlocked);
    // Фоновая проверка дисков регистраторов и службы записи: значок на плитках и в списке устройств
    auto *disks = new DiskHealth(store_, this);
    connect(disks, &DiskHealth::changed, this, [this] {
        grid_->update();
        for (const auto &w : monitorWins_)
            if (w)
                w->grid()->update();
        tree_->refreshDisks();
    });
    connect(scheduler_, &RecServer::changed, this, &MainWindow::updateSchedBtn);
    setupTray();
    web_ = new WebServer(store_, this);
    connect(web_, &WebServer::displaySettingsChanged, this, [this](bool info, bool stretch) {
        grid_->setShowInfo(info);
        grid_->setStretch(stretch);
        for (auto b : bottomBar_->findChildren<QToolButton *>())
            if (b->property("displayInfo").toBool()) b->setChecked(info);
        for (auto &w : monitorWins_) if (w) {
            w->grid()->setShowInfo(info);
            w->grid()->setStretch(stretch);
        }
    });
    QTimer::singleShot(0, this, [this] { applyWebSettings(false); });
    // Выход из Windows / выключение: не прятать в трей и не мешать завершению; файлы записи дописать
    connect(qApp, &QGuiApplication::commitDataRequest, this, [this](QSessionManager &) {
        quitting_ = true;
        exitConfirmed_ = true;
    });
    connect(qApp, &QCoreApplication::aboutToQuit, this, [this] { scheduler_->shutdown(); });
    connect(exportsBtn_, &QToolButton::clicked, archivePage_, &ArchivePage::showExports);
    connect(archivePage_, &ArchivePage::exportsChanged, this, [this](int active, int total) {
        exportsBtn_->setVisible(total > 0);
        exportsBtn_->setText(active > 0 ? tr("Выгрузка: %1").arg(active) : QString());
        exportsBtn_->setIcon(Theme::icon("export", active > 0 ? Theme::kAccent : Theme::kText));
        exportsBtn_->setToolTip(active > 0 ? tr("Идёт выгрузка архива (заданий: %1) — открыть окно заданий").arg(active)
                                           : tr("Выгрузка архива завершена — открыть окно заданий"));
    });
    connect(grid_, &VideoGrid::message, this, [this](const QString &text) {
        streamsInfo_->setText(text);
        streamsInfo_->setToolTip(text);
        statsHoldUntil_ = QDateTime::currentMSecsSinceEpoch() + 6000;
    });
    connect(store_, &DeviceStore::onlineChanged, this, &MainWindow::updateHeaderInfo);
    connect(store_, &DeviceStore::devicesChanged, this, &MainWindow::updateHeaderInfo);

    auto *clockTimer = new QTimer(this);
    connect(clockTimer, &QTimer::timeout, this,
            [this] { clock_->setText(QDateTime::currentDateTime().toString("dd.MM.yyyy  HH:mm:ss")); });
    clockTimer->start(1000);
    clock_->setText(QDateTime::currentDateTime().toString("dd.MM.yyyy  HH:mm:ss"));

    QSettings s;
    restoreGeometry(s.value("window/geometry").toByteArray());
    splitter_->restoreState(s.value("window/splitter").toByteArray());
    grid_->setShowInfo(s.value("grid/showInfo", false).toBool());
    grid_->setStretch(s.value("grid/stretch", true).toBool());
    connect(grid_, &VideoGrid::stretchChanged, this, [](bool on) { QSettings().setValue("grid/stretch", on); });

    refreshViews();
    switchView(store_->currentViewId());
    updateHeaderInfo();
    // Мониторы: главное окно на заданный монитор, доп. экраны — по настройкам; подключили/отключили монитор
    QTimer::singleShot(0, this, &MainWindow::applyMonitorConfig);
    connect(qApp, &QGuiApplication::screenAdded, this, [this](QScreen *) { applyMonitorConfig(); });
    connect(qApp, &QGuiApplication::screenRemoved, this, [this](QScreen *s) {
        const QString name = s->name();
        QTimer::singleShot(0, this, [this, name] { closeMonitor(name, true); });
    });
    // Нет устройств — сразу на страницу устройств (только администратору)
    if (store_->devices().isEmpty())
        QTimer::singleShot(0, this, [this] {
            if (isAdmin())
                devicesTab_->click();
        });

    // Автоблокировка при бездействии
    lastActivity_ = QDateTime::currentMSecsSinceEpoch();
    qApp->installEventFilter(this);
    auto *idle = new QTimer(this);
    connect(idle, &QTimer::timeout, this, [this] {
        const int min = store_->autoLockMinutes();
        if (min > 0 && store_->securityEnabled() && !locked_ &&
            QDateTime::currentMSecsSinceEpoch() - lastActivity_ > qint64(min) * 60000)
        {
            if (isVisible())
                lockScreen();
            else
                needLogin_ = true; // в трее: пароль спросим при открытии окна
        }
    });
    idle->start(5000);
    applyRole();

    auto *fsAction = new QAction(this);
    fsAction->setShortcut(QKeySequence(Qt::Key_F11));
    connect(fsAction, &QAction::triggered, this, &MainWindow::toggleFullscreen);
    addAction(fsAction);

    auto *panelAction = new QAction(this);
    panelAction->setShortcut(QKeySequence(Qt::CTRL + Qt::Key_B));
    connect(panelAction, &QAction::triggered, this, [this] {
        if (!isFullScreen())
            setPanelHidden(!panelHidden_);
    });
    addAction(panelAction);
    setPanelHidden(QSettings().value("window/panelHidden", false).toBool());
}

void MainWindow::setPanelHidden(bool hidden)
{
    panelHidden_ = hidden;
    if (!isFullScreen())
        leftPanel_->setVisible(!hidden);
    panelBtn_->setIcon(Theme::icon(hidden ? "panel_show" : "panel_hide"));
    panelBtn_->setToolTip(hidden ? tr("Показать список устройств (Ctrl+B)") : tr("Скрыть список устройств (Ctrl+B)"));
    QSettings().setValue(store_->clientKey()+"window/panelHidden", hidden);
}

QWidget *MainWindow::buildHeader()
{
    auto *h = new QWidget;
    h->setObjectName("Header");
    h->setFixedHeight(50);
    auto *l = new QHBoxLayout(h);
    l->setContentsMargins(16, 0, 10, 0);
    l->setSpacing(0);

    auto *logo = new QLabel("DNO.CAM <b>VIEWER</b>");
    logo->setObjectName("Logo");
    logo->setTextFormat(Qt::RichText);
    l->addWidget(logo);
    l->addSpacing(40);

    auto *tabs = new QButtonGroup(h);
    const QStringList names = {tr("Просмотр"), tr("Архив"), tr("Устройства")};
    for (int i = 0; i < names.size(); ++i) {
        auto *b = new QToolButton;
        b->setObjectName("HeaderTab");
        b->setText(names[i]);
        b->setCheckable(true);
        b->setFixedHeight(50);
        b->setChecked(i == 0);
        tabs->addButton(b, i);
        l->addWidget(b);
    }
    devicesTab_ = tabs->button(2);
    connect(tabs, &QButtonGroup::idClicked, this, [this](int id) { stack_->setCurrentIndex(id); });

    l->addStretch();
    headerInfo_ = new QLabel;
    headerInfo_->setObjectName("HeaderInfo");
    l->addWidget(headerInfo_);
    l->addSpacing(24);
    clock_ = new QLabel;
    clock_->setObjectName("Clock");
    l->addWidget(clock_);
    l->addSpacing(16);
    userBtn_ = new QToolButton(h);
    userBtn_->setObjectName("HeaderBtn");
    userBtn_->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    userBtn_->setPopupMode(QToolButton::InstantPopup);
    userBtn_->setIconSize(QSize(18, 18));
    auto *um = new QMenu(userBtn_);
    um->addAction(Theme::icon("user"), tr("Сменить пользователя…"), this, &MainWindow::switchUser);
    um->addAction(Theme::icon("lock"), tr("Заблокировать"), this, &MainWindow::lockScreen);
    userBtn_->setMenu(um);
    l->addWidget(userBtn_);
    // Выгрузки архива: окно заданий можно закрыть — открыть снова отсюда
    exportsBtn_ = new QToolButton(h);
    exportsBtn_->setObjectName("HeaderBtn");
    exportsBtn_->setIcon(Theme::icon("export"));
    exportsBtn_->setIconSize(QSize(20, 20));
    exportsBtn_->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    exportsBtn_->setAutoRaise(true);
    exportsBtn_->setVisible(false);
    l->addWidget(exportsBtn_);
    // Запись по расписанию: виден, пока что-то пишется или не удаётся начать запись
    schedBtn_ = new QToolButton(h);
    schedBtn_->setObjectName("HeaderBtn");
    schedBtn_->setIconSize(QSize(20, 20));
    schedBtn_->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    schedBtn_->setAutoRaise(true);
    schedBtn_->setVisible(false);
    schedBtn_->setPopupMode(QToolButton::InstantPopup);
    auto *sm = new QMenu(schedBtn_);
    connect(sm, &QMenu::aboutToShow, this, [this, sm] { fillSchedMenu(sm); });
    schedBtn_->setMenu(sm);
    l->addWidget(schedBtn_);
    settingsBtn_ = iconBtn("settings", tr("Настройки"), h);
    settingsBtn_->setObjectName("HeaderBtn");
    connect(settingsBtn_, &QToolButton::clicked, this, [this] { openSettings(); });
    l->addWidget(settingsBtn_);
    incidentsButton_ = new QToolButton(h);
    incidentsButton_->setText(tr("Журнал сбоев"));
    incidentsButton_->setAutoRaise(true);
    connect(incidentsButton_, &QToolButton::clicked, this, [this] {
        if (isAdmin())
            incidents_->show(this);
    });
    l->addWidget(incidentsButton_);
    l->addWidget(createSystemLoadButton(h));
    auto *fs = iconBtn("fullscreen", tr("Во весь экран (F11)"), h);
    fs->setObjectName("HeaderBtn");
    connect(fs, &QToolButton::clicked, this, &MainWindow::toggleFullscreen);
    l->addWidget(fs);
    return h;
}

QWidget *MainWindow::buildLivePage()
{
    auto *page = new QWidget;

    // Левая панель: поиск + дерево
    leftPanel_ = new QWidget;
    auto *ll = new QVBoxLayout(leftPanel_);
    ll->setContentsMargins(8, 8, 4, 8);
    ll->setSpacing(6);
    auto *search = new QLineEdit;
    search->setPlaceholderText(tr("Поиск устройства или канала"));
    search->setClearButtonEnabled(true);
    search->addAction(Theme::icon("search", Theme::kTextDim), QLineEdit::LeadingPosition);
    tree_ = new DeviceTree(store_);
    connect(search, &QLineEdit::textChanged, tree_, &DeviceTree::setFilter);
    ll->addWidget(search);
    ll->addWidget(tree_, 1);

    grid_ = new VideoGrid(store_);
    bottomBar_ = buildBottomBar();
    auto *right = new QWidget;
    auto *rl = new QVBoxLayout(right);
    rl->setContentsMargins(0, 0, 0, 0);
    rl->setSpacing(0);
    rl->addWidget(grid_, 1);
    rl->addWidget(bottomBar_);

    splitter_ = new QSplitter;
    splitter_->addWidget(leftPanel_);
    splitter_->addWidget(right);
    splitter_->setStretchFactor(1, 1);
    splitter_->setSizes({270, 1330});
    splitter_->setChildrenCollapsible(false);
    leftPanel_->setMinimumWidth(200);

    auto *pl = new QVBoxLayout(page);
    pl->setContentsMargins(0, 0, 0, 0);
    pl->addWidget(splitter_);
    return page;
}

QWidget *MainWindow::buildBottomBar()
{
    auto *bar = new QWidget;
    bar->setObjectName("BottomBar");
    bar->setFixedHeight(44);
    auto *l = new QHBoxLayout(bar);
    l->setContentsMargins(10, 4, 10, 4);
    l->setSpacing(2);

    // Свернуть / развернуть список устройств (Ctrl+B)
    panelBtn_ = iconBtn("panel_hide", QString(), bar);
    connect(panelBtn_, &QToolButton::clicked, this, [this] { setPanelHidden(!panelHidden_); });
    l->addWidget(panelBtn_);
    l->addSpacing(6);

    // Виды
    auto *viewIcon = new QLabel;
    viewIcon->setPixmap(Theme::icon("view", Theme::kTextDim).pixmap(18, 18));
    l->addWidget(viewIcon);
    l->addSpacing(4);
    viewBox_ = new QComboBox;
    viewBox_->setMinimumWidth(150);
    viewBox_->setToolTip(tr("Вид — сохранённая раскладка с камерами"));
    connect(viewBox_, QOverload<int>::of(&QComboBox::activated), this,
            [this](int i) { switchView(viewBox_->itemData(i).toString()); });
    l->addWidget(viewBox_);
    auto *viewMenuBtn = iconBtn("settings", tr("Виды: создать, переименовать, удалить"), bar);
    viewMenuBtn->setPopupMode(QToolButton::InstantPopup);
    auto *vm = new QMenu(viewMenuBtn);
    vm->addAction(Theme::icon("add"), tr("Новый вид…"), this, [this] {
        bool ok = false;
        const QString name = QInputDialog::getText(this, tr("Новый вид"), tr("Название:"), QLineEdit::Normal,
                                                   tr("Вид %1").arg(store_->views().size() + 1), &ok);
        if (!ok || name.trimmed().isEmpty())
            return;
        const QString id = store_->addView(name.trimmed(), grid_->layoutName());
        refreshViews();
        switchView(id);
    });
    vm->addAction(Theme::icon("edit"), tr("Переименовать…"), this, [this] {
        ViewInfo *v = store_->view(store_->currentViewId());
        if (!v)
            return;
        bool ok = false;
        const QString name =
            QInputDialog::getText(this, tr("Переименовать вид"), tr("Название:"), QLineEdit::Normal, v->name, &ok);
        if (ok && !name.trimmed().isEmpty()) {
            v->name = name.trimmed();
            store_->scheduleSave();
            refreshViews();
        }
    });
    vm->addAction(Theme::icon("trash"), tr("Удалить вид"), this, [this] {
        ViewInfo *v = store_->view(store_->currentViewId());
        if (!v || QMessageBox::question(this, tr("Удаление вида"), tr("Удалить вид «%1»?").arg(v->name)) !=
                      QMessageBox::Yes)
            return;
        store_->removeView(v->id);
        refreshViews();
        switchView(store_->currentViewId());
    });
    viewMenuBtn->setMenu(vm);
    l->addWidget(viewMenuBtn);

    auto sep = [&] {
        auto *s = new QWidget;
        s->setFixedSize(1, 24);
        s->setStyleSheet("background:#3a3e45;");
        l->addSpacing(8);
        l->addWidget(s);
        l->addSpacing(8);
    };
    sep();

    // Раскладки — значками
    layoutGroup_ = new QButtonGroup(this);
    layoutGroup_->setExclusive(true);
    const QStringList quick = {"1x1", "2x2", "1+5", "1+7", "3x3", "2+8", "1+12", "4x4", "5x5", "8x4", "6x6", "8x8"};
    for (const QString &name : quick) {
        const LayoutTemplate t = LayoutTemplate::byName(name);
        auto *b = new QToolButton;
        b->setObjectName("LayoutBtn");
        b->setIcon(Theme::layoutIcon(t, 20));
        b->setIconSize(QSize(20, 20));
        b->setCheckable(true);
        b->setAutoRaise(true);
        b->setToolTip(tr("%1 — %2 окон").arg(name).arg(t.cells.size()));
        b->setProperty("layout", name);
        layoutGroup_->addButton(b);
        l->addWidget(b);
    }
    auto *more = new QToolButton;
    more->setText("…");
    more->setToolTip(tr("Другие раскладки"));
    more->setPopupMode(QToolButton::InstantPopup);
    auto *mm = new QMenu(more);
    for (const auto &t : LayoutTemplate::presets())
        if (!quick.contains(t.name))
            mm->addAction(Theme::layoutIcon(t, 18), QString("%1 (%2)").arg(t.name).arg(t.cells.size()), this,
                          [this, n = t.name] { setLayoutName(n); });
    mm->addSeparator();
    mm->addAction(tr("Своя сетка…"), this, [this] {
        bool ok = false;
        const QString s = QInputDialog::getText(this, tr("Своя сетка"), tr("Столбцы x строки (например 6x4):"),
                                                QLineEdit::Normal, "6x4", &ok);
        if (ok && s.contains('x'))
            setLayoutName(s.trimmed());
    });
    more->setMenu(mm);
    l->addWidget(more);
    connect(layoutGroup_, QOverload<QAbstractButton *>::of(&QButtonGroup::buttonClicked), this,
            [this](QAbstractButton *b) { setLayoutName(b->property("layout").toString()); });

    l->addStretch();
    streamsInfo_ = new QLabel;
    streamsInfo_->setObjectName("Hint");
    l->addWidget(streamsInfo_);
    sep();

    auto *screens = iconBtn("view", tr("Доп. экраны: свои раскладки на других мониторах"), bar);
    screens->setPopupMode(QToolButton::InstantPopup);
    auto *sm = new QMenu(screens);
    connect(sm, &QMenu::aboutToShow, this, [this, sm] { fillScreensMenu(sm); });
    screens->setMenu(sm);
    l->addWidget(screens);
    auto *info = iconBtn("info", tr("Сведения о потоке на плитках"), bar, true);
    info->setProperty("displayInfo", true);
    info->setChecked(QSettings().value(store_->clientKey()+"grid/showInfo", store_->remote() && store_->remote()->settings["showInfo"].toBool()).toBool());
    connect(info, &QToolButton::toggled, this, [this](bool on) {
        grid_->setShowInfo(on);
        QSettings().setValue(store_->clientKey()+"grid/showInfo", on);
    });
    auto *gpu = iconBtn("gpu", tr("Декодирование на видеокарте: %1").arg(StreamDecoder::hwSummary()), bar, true);
    gpu->setChecked(store_->hwDecode() != "off");
    connect(gpu, &QToolButton::toggled, this, [this](bool on) {
        store_->setHwDecode(on ? "auto" : "off");
        StreamManager::instance().setHwDecode(on);
        grid_->restartAll();
    });
    auto *clear = iconBtn("clear", tr("Очистить сетку"), bar);
    connect(clear, &QToolButton::clicked, this, [this] { grid_->clearAll(); });
    auto *fs = iconBtn("fullscreen", tr("Во весь экран (F11)"), bar);
    connect(fs, &QToolButton::clicked, this, &MainWindow::toggleFullscreen);
    for (auto *b : {info, gpu, clear, fs})
        l->addWidget(b);
    return bar;
}

void MainWindow::setLayoutName(const QString &name)
{
    grid_->setLayoutName(name);
    for (auto *b : layoutGroup_->buttons())
        if (b->property("layout").toString() == name)
            b->setChecked(true);
    if (!layoutGroup_->checkedButton() || layoutGroup_->checkedButton()->property("layout").toString() != name) {
        layoutGroup_->setExclusive(false);
        for (auto *b : layoutGroup_->buttons())
            b->setChecked(false);
        layoutGroup_->setExclusive(true);
    }
}

void MainWindow::updateHeaderInfo()
{
    int channels = 0;
    for (const auto &d : store_->devices())
        channels += store_->channelsOfDevice(d.id).size(); // только доступные вошедшему пользователю
    headerInfo_->setText(tr("Устройств онлайн: <b style='color:#2ecc40'>%1</b> / %2   ·   Каналов: %3")
                             .arg(store_->onlineCount())
                             .arg(store_->devices().size())
                             .arg(channels));
}

void MainWindow::refreshViews()
{
    viewBox_->clear();
    for (const auto &v : store_->views())
        viewBox_->addItem(v.name, v.id);
    viewBox_->setCurrentIndex(viewBox_->findData(store_->currentViewId()));
}

void MainWindow::switchView(const QString &id)
{
    ViewInfo *v = store_->view(id);
    if (!v)
        return;
    if (viewBusy(id)) {
        QMessageBox::information(this, tr("Вид открыт"), tr("Вид «%1» открыт на доп. экране. Выберите другой вид "
                                                             "или закройте доп. экран.").arg(v->name));
        viewBox_->setCurrentIndex(viewBox_->findData(store_->currentViewId()));
        return;
    }
    store_->setCurrentViewId(id);
    loadingView_ = true;
    grid_->loadView(*v);
    loadingView_ = false;
    viewBox_->setCurrentIndex(viewBox_->findData(id));
    setLayoutName(grid_->layoutName());
}

void MainWindow::saveCurrentView()
{
    if (loadingView_)
        return;
    if (ViewInfo *v = store_->view(store_->currentViewId())) {
        v->layout = grid_->layoutName();
        v->cells = grid_->cells();
        v->streams = grid_->streamModes();
        store_->scheduleSave();
    }
}

void MainWindow::toggleFullscreen()
{
    if (store_->remote()) {
        emit clientFullscreen();
        for (auto w : monitorWins_) if (w) w->setFullscreen(window()->isFullScreen());
        return;
    }
    const bool full = !isFullScreen();
    if (!full)
        grid_->muteAudio(); // выход из полноэкранного режима — звук не продолжаем
    if (full)
        stack_->setCurrentIndex(0);
    header_->setVisible(!full);
    leftPanel_->setVisible(!full && !panelHidden_);
    bottomBar_->setVisible(!full);
    if (full)
        Theme::fullScreenFriendly(this);
    full ? showFullScreen() : showNormal();
    for (const auto &w : monitorWins_)
        if (w)
            w->setFullscreen(full);
}

void MainWindow::keyPressEvent(QKeyEvent *e)
{
    if (e->key() == Qt::Key_Escape && isFullScreen())
        toggleFullscreen();
    else
        QMainWindow::keyPressEvent(e);
}

void MainWindow::closeEvent(QCloseEvent *e)
{
    if (store_->remote()) return QMainWindow::closeEvent(e);
    // «Закрыть» — в трей: программа и запись по расписанию продолжают работать
    if (!quitting_ && tray_ && closeToTray()) {
        e->ignore();
        hideToTray();
        return;
    }
    if (store_->securityEnabled() && store_->exitNeedsAdmin() && !exitConfirmed_) {
        LoginDialog d(store_, tr("Выход из программы"), true, this);
        if (d.exec() != QDialog::Accepted) {
            e->ignore();
            return;
        }
        exitConfirmed_ = true;
    }
    if (const int n = archivePage_->exportsActive()) {
        const auto r = QMessageBox::question(this, tr("Выход"),
                                             tr("Идёт экспорт архива (заданий: %1). Прервать и выйти?").arg(n),
                                             QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (r != QMessageBox::Yes) {
            e->ignore();
            return;
        }
    }
    if (const int n = manualRecordingCount()) {
        const auto r = QMessageBox::question(this, tr("Выход"),
                                             tr("Идёт ручная запись (%1). Остановить запись и выйти?").arg(n),
                                             QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (r != QMessageBox::Yes) {
            e->ignore();
            return;
        }
        grid_->stopAllRecordings();
        for (const auto &w : monitorWins_)
            if (w)
                w->grid()->stopAllRecordings();
    }
    if (switchingWorkspace_ && !RemoteViewer::saveMode(true,this)) {
        e->ignore();
        return;
    }
    if (isFullScreen())
        toggleFullscreen();
    // Доп. экраны закрываются вместе с программой (настройка «открывать при запуске» сохраняется)
    for (const QString &name : monitorWins_.keys())
        closeMonitor(name, true);
    if (QScreen *sc = windowHandle() ? windowHandle()->screen() : nullptr)
        store_->setMainScreen(sc->name());
    saveWindowSettings();
    scheduler_->shutdown(); // дописать файлы записи по расписанию
    saveCurrentView();
    store_->save();
    if (tray_)
        tray_->hide();
    QMainWindow::closeEvent(e);
    qApp->exit(switchingWorkspace_ ? RemoteViewer::ModeChanged : 0);
}

void MainWindow::saveWindowSettings()
{
    QSettings settings;
    settings.setValue("window/geometry", saveGeometry());
    settings.setValue("window/splitter", splitter_->saveState());
}

// ---------------- Трей ----------------

bool MainWindow::closeToTray() { return QSettings().value("app/closeToTray", true).toBool(); }
void MainWindow::setCloseToTray(bool on) { QSettings().setValue("app/closeToTray", on); }

void MainWindow::setupTray()
{
    if (!QSystemTrayIcon::isSystemTrayAvailable())
        return;
    tray_ = new QSystemTrayIcon(QApplication::windowIcon(), this);
    tray_->setToolTip("DNO.CAM Viewer");
    auto *m = new QMenu(this);
    m->addAction(Theme::icon("view"), tr("Открыть DNO.CAM Viewer"), this, &MainWindow::showFromTray);
    m->addSeparator();
    auto *recMenu = new QMenu(tr("Запись по расписанию"), m);
    recMenu->setIcon(Theme::icon("rec"));
    connect(recMenu, &QMenu::aboutToShow, this, [this, recMenu] { fillSchedMenu(recMenu); });
    trayStatus_ = m->addMenu(recMenu);
    m->addSeparator();
    m->addAction(Theme::icon("close"), tr("Выход"), this, &MainWindow::quitApp);
    tray_->setContextMenu(m);
    connect(tray_, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason r) {
        if (r == QSystemTrayIcon::Trigger || r == QSystemTrayIcon::DoubleClick)
            showFromTray();
    });
    connect(tray_, &QSystemTrayIcon::messageClicked, this, &MainWindow::showFromTray);
    auto status = [this] {
        const int n = scheduler_->activeCount();
        const QString st = n > 0 ? tr("Запись по расписанию: %1 кам.").arg(n) : tr("Запись по расписанию: нет");
        trayStatus_->setText(st);
        trayStatus_->setEnabled(n > 0 || !scheduler_->pausedNames().isEmpty());
        tray_->setToolTip("DNO.CAM Viewer\n" + st);
    };
    connect(scheduler_, &RecServer::changed, this, status);
    status();
    tray_->show();
    qApp->setQuitOnLastWindowClosed(false); // выход — только явно (меню трея или «Закрыть» без трея)
}

void MainWindow::hideToTray()
{
    grid_->setSuspended(true);
    for (const auto &w : monitorWins_)
        if (w) {
            w->grid()->setSuspended(true);
            w->hide();
        }
    hide();
    if (store_->securityEnabled() && store_->lockOnTray())
        needLogin_ = true;
    if (!trayHintShown_ && tray_) {
        trayHintShown_ = true;
        tray_->showMessage("DNO.CAM Viewer",
                           tr("Программа работает в фоне, запись по расписанию продолжается. "
                              "Открыть — щелчок по значку, выход — правой кнопкой → «Выход»."),
                           QSystemTrayIcon::Information, 6000);
    }
}

void MainWindow::restoreViewer(QString path)
{
    if (quitting_) return;
    showFromTray();
    if (isVisible() && !needLogin_ && isAdmin() && path.endsWith(".dnocam", Qt::CaseInsensitive)
        && QFileInfo(path).isFile())
        DevicesPage::importTreeFile(store_, this, path);
}

void MainWindow::showFromTray()
{
    if (isVisible() && !isMinimized()) {
        raise();
        activateWindow();
        return;
    }
    if (needLogin_ && store_->securityEnabled()) {
        LoginDialog d(store_, tr("Вход"), false, nullptr);
        if (d.exec() != QDialog::Accepted)
            return;
        setUser(d.userName(), d.role());
    }
    needLogin_ = false;
    lastActivity_ = QDateTime::currentMSecsSinceEpoch();
    grid_->setSuspended(false);
    if (isMinimized())
        showNormal();
    show();
    raise();
    activateWindow();
    for (const auto &w : monitorWins_)
        if (w) {
            w->grid()->setSuspended(false);
            w->show();
        }
}

void MainWindow::startInTray()
{
    if (!tray_) { // трея нет (Linux без панели) — просто свернуть; при защите — сразу экран входа
        showMinimized();
        if (store_->securityEnabled() && user_.isEmpty()) // при автовходе пароль не спрашиваем
            QTimer::singleShot(0, this, &MainWindow::lockScreen);
        return;
    }
    needLogin_ = store_->securityEnabled() && user_.isEmpty();
    hideToTray();
    trayHintShown_ = true; // при автозапуске без всплывающих подсказок
}

int MainWindow::manualRecordingCount() const
{
    int count = grid_->recordingCount();
    for (auto window : monitorWins_)
        if (window) count += window->grid()->recordingCount();
    return count;
}

void MainWindow::switchWorkspace()
{
    if (web_ && web_->isRunning() && QMessageBox::question(this,tr("Рабочее место"),
            tr("На этом компьютере работает сервер DNO.CAM. При переключении подключения к нему закроются. "
               "Переключиться на удалённое рабочее место?"),
            QMessageBox::Yes | QMessageBox::No,QMessageBox::No)!=QMessageBox::Yes)
        return;
    switchingWorkspace_ = true;
    quitApp();
    switchingWorkspace_ = false;
}

void MainWindow::quitApp()
{
    quitting_ = true;
    close();
    quitting_ = false; // выход отменили (пароль, идёт выгрузка)
}

// ---------------- Пользователи и доступ ----------------

bool MainWindow::isAdmin() const { return !store_->securityEnabled() || Auth::isAdmin(role_); }

void MainWindow::setUser(const QString &name, const QString &role)
{
    user_ = name;
    role_ = role;
    applyRole();
}

void MainWindow::applyRole()
{
    if (store_->viewer() != user_)
        store_->setViewer(user_); // список устройств, плитки и архив — только доступные каналы
    updateHeaderInfo();
    const bool sec = store_->securityEnabled();
    const bool admin = isAdmin();
    userBtn_->setVisible(sec && !user_.isEmpty());
    userBtn_->setText(user_);
    userBtn_->setIcon(Theme::icon("user", Auth::isAdmin(role_) ? Theme::kAccent : Theme::kText));
    userBtn_->setToolTip(Auth::roleTitle(role_));
    settingsBtn_->setVisible(admin);
    incidentsButton_->setVisible(admin);
    devicesTab_->setVisible(admin);
    archivePage_->setEditable(admin);
    tree_->setEditable(admin);
    grid_->setEditable(admin);
    for (const auto &w : monitorWins_)
        if (w)
            w->grid()->setEditable(admin);
    if (!admin && stack_->currentIndex() == 2) { // «Устройства» оператору недоступны
        stack_->setCurrentIndex(0);
        if (auto *g = devicesTab_->group())
            g->button(0)->setChecked(true);
    }
}

bool MainWindow::eventFilter(QObject *o, QEvent *e)
{
    switch (e->type()) {
    case QEvent::MouseButtonPress:
    case QEvent::MouseMove:
    case QEvent::KeyPress:
    case QEvent::Wheel:
        lastActivity_ = QDateTime::currentMSecsSinceEpoch();
        break;
    default:
        break;
    }
    return QMainWindow::eventFilter(o, e);
}

void MainWindow::lockScreen()
{
    if (!store_->securityEnabled() || locked_)
        return;
    locked_ = true;
    centralWidget()->setVisible(false); // видео не показываем, пока не войдут
    setWindowTitle(tr("Заблокировано"));
    for (;;) {
        LoginDialog d(store_, tr("Программа заблокирована"), false, this);
        if (d.exec() == QDialog::Accepted) {
            setUser(d.userName(), d.role());
            break;
        }
    }
    centralWidget()->setVisible(true);
    setWindowTitle("DNO.CAM Viewer");
    locked_ = false;
    lastActivity_ = QDateTime::currentMSecsSinceEpoch();
}

void MainWindow::switchUser()
{
    LoginDialog d(store_, tr("Смена пользователя"), false, this);
    if (d.exec() == QDialog::Accepted)
        setUser(d.userName(), d.role());
}

// Сервер: запустить / остановить / перезапустить на новом порту по настройкам
void MainWindow::applyWebSettings(bool showErrors)
{
    const bool on = WebServer::enabledSetting();
    const quint16 port = WebServer::portSetting();
    if (!on) {
        web_->stop();
        return;
    }
    // Перезапуск только при изменении порта, HTTPS или сертификата
    const QString sig = QString("%1|%2|%3|%4").arg(port).arg(TlsServer::httpsSetting()).arg(TlsServer::pfxSetting(),
                                                                                          QSettings().value("web/pfxPass").toString());
    if (web_->isRunning() && webSig_ == sig)
        return;
    webSig_ = sig;
    QString err;
    if (!web_->start(port, &err)) {
        StreamLog::write(QString("Сервер: не удалось открыть порт %1 — %2").arg(port).arg(err));
        if (showErrors)
            QMessageBox::warning(this, tr("Сервер"),
                                 tr("Не удалось запустить сервер на порту %1: %2\n\nВозможно, порт занят другой программой — "
                                    "выберите другой.").arg(port).arg(err));
    }
}

void MainWindow::showPtz(const QString &camId)
{
    if (!ptzPanel_)
        ptzPanel_ = new PtzPanel(store_, this);
    ptzPanel_->setCamera(camId);
    if (!ptzPanel_->isVisible()) {
        // У правого края окна, откуда вызвали (главное окно или доп. экран)
        QWidget *from = QApplication::activeWindow() ? QApplication::activeWindow() : this;
        const QRect g = from->geometry();
        ptzPanel_->adjustSize();
        ptzPanel_->move(g.right() - ptzPanel_->width() - 40, g.top() + 120);
    }
    ptzPanel_->show();
    ptzPanel_->raise();
    ptzPanel_->activateWindow();
}

// Меню записи (служба записи): остановить всё / одну камеру, возобновить, настройки
void MainWindow::fillSchedMenu(QMenu *m)
{
    m->clear();
    const auto act = scheduler_->active();
    const QStringList paused = scheduler_->pausedNames();
    const bool admin = isAdmin();
    if (!act.isEmpty()) {
        QAction *all = m->addAction(Theme::icon("rec", Theme::kDanger), tr("Остановить запись"), this, [this] {
            scheduler_->stopAll();
        });
        all->setEnabled(admin);
        if (act.size() > 1) {
            QMenu *one = m->addMenu(tr("Остановить камеру"));
            one->setEnabled(admin);
            for (const auto &a : act) {
                const QString id = a.first;
                one->addAction(a.second, this, [this, id] { scheduler_->stopCamera(id); });
            }
        }
    }
    if (!paused.isEmpty()) {
        QAction *res = m->addAction(Theme::icon("play"), tr("Возобновить запись (остановлено: %1)").arg(paused.size()), this,
                                    [this] { scheduler_->resumeAll(); });
        res->setToolTip(paused.join(", "));
        res->setEnabled(admin);
    }
    if (!admin)
        m->addAction(tr("Останавливать запись может администратор"))->setEnabled(false);
    m->addSeparator();
    QAction *s = m->addAction(Theme::icon("settings"), tr("Настройки записи…"), this, [this] { openSettings(false, true); });
    s->setEnabled(admin);
}

void MainWindow::updateSchedBtn()
{
    const int n = scheduler_->activeCount();
    const QStringList probs = scheduler_->problems();
    const QStringList paused = scheduler_->pausedNames();
    schedBtn_->setVisible(n > 0 || !probs.isEmpty() || !paused.isEmpty());
    schedBtn_->setIcon(Theme::icon("rec", n > 0 ? Theme::kDanger : Theme::kTextDim));
    schedBtn_->setText(!probs.isEmpty() ? (n > 0 ? tr("Запись: %1 · сбой").arg(n) : tr("Запись: ошибка"))
                                       : n > 0 ? tr("Запись: %1").arg(n) : tr("Запись остановлена"));
    QString tip = n > 0 ? tr("Служба записи пишет: %1").arg(scheduler_->activeNames().join(", "))
                        : tr("Сейчас ничего не пишется");
    if (!probs.isEmpty())
        tip += QChar('\n') + tr("Проблемы:") + QChar('\n') + probs.join(QChar('\n'));
    if (!paused.isEmpty())
        tip += QChar('\n') + tr("Остановлено вручную: %1").arg(paused.join(", "));
    tip += QChar('\n') + tr("Нажмите — остановить / возобновить запись");
    schedBtn_->setToolTip(tip);
}

void MainWindow::openSettings(bool monitorsTab, bool recordingTab)
{
    if (store_->remote()) return clientSettings(monitorsTab);
    if (!isAdmin())
        return;
    const bool wasSecure = store_->securityEnabled();
    const QString hwBefore = store_->hwDecode();
    SettingsDialog d(store_, user_, this);
    if (monitorsTab)
        d.showMonitorsTab();
    if (recordingTab)
        d.showRecordingTab();
    d.setRecordStatus(scheduler_->activeNames(), scheduler_->problems());
    d.setWebStatus(web_->isRunning(), web_->port());
    web_->setLocalSettingsOpen(true);
    const int result = d.exec();
    web_->setLocalSettingsOpen(false);
    if (result==SettingsDialog::SwitchWorkspace) return switchWorkspace();
    if (result != QDialog::Accepted)
        return;
    if (store_->hwDecode() != hwBefore) {
        grid_->restartAll();
        for (const auto &w : monitorWins_)
            if (w)
                w->grid()->restartAll();
    }
    grid_->update();
    const QString shownView = viewBox_->currentData().toString();
    refreshViews();
    if (store_->currentViewId() != shownView)
        switchView(store_->currentViewId()); // главному окну назначили другой вид (без лишнего переподключения)
    applyMonitorConfig();
    applyWebSettings(true);
    // Защиту только что включили — текущий сеанс становится сеансом администратора
    if (!wasSecure && store_->securityEnabled() && user_.isEmpty()) {
        for (const auto &u : store_->users())
            if (Auth::isAdmin(u.role)) {
                setUser(u.name, u.role);
                break;
            }
    }
    if (!store_->securityEnabled()) {
        user_.clear();
        role_.clear();
    } else {
        // пользователя могли удалить или сменить ему роль
        bool found = false;
        for (const auto &u : store_->users())
            if (u.name == user_) {
                role_ = u.role;
                found = true;
            }
        if (!found)
            user_.clear();
    }
    applyRole();
}

// =================== Доп. экраны ===================

QString MainWindow::screenTitle(QScreen *s)
{
    if (!s)
        return QString();
    const QSize px = s->size() * s->devicePixelRatio();
    QString name = (s->manufacturer() + " " + s->model()).trimmed();
    if (name.isEmpty())
        name = s->name();
    return QString("%1 · %2×%3").arg(name).arg(px.width()).arg(px.height());
}

void MainWindow::wireGrid(VideoGrid *g)
{
    connect(store_, &DeviceStore::deviceUpdated, g, &VideoGrid::reloadDevice);
    connect(store_, &DeviceStore::namesChanged, g, [g] { g->update(); });
    connect(g, &VideoGrid::propertiesRequested, this, [this](const QString &camId) {
        QString devId;
        int ch = 0;
        if (parseChannelId(camId, &devId, &ch))
            DevicePropertiesDialog::showFor(store_, devId, isAdmin(), this);
    });
    connect(g, &VideoGrid::renameRequested, this,
            [this](const QString &camId) { DevicePropertiesDialog::renameChannel(store_, camId, this); });
    connect(g, &VideoGrid::ptzRequested, this, &MainWindow::showPtz);
    connect(g, &VideoGrid::archiveRequested, this, [this](const QString &camId) {
        if (store_->remote()) {
            window()->show();
            window()->raise();
            emit clientArchive(camId);
            return;
        }
        if (isFullScreen())
            toggleFullscreen();
        else
            showNormal();
        raise();
        activateWindow();
        stack_->setCurrentIndex(1);
        archivePage_->openCamera(camId);
    });
    connect(g, &VideoGrid::folderBlocked, this, &MainWindow::showFolderBlocked);
    connect(g, &VideoGrid::message, this, [this](const QString &text) {
        streamsInfo_->setText(text);
        streamsInfo_->setToolTip(text);
        statsHoldUntil_ = QDateTime::currentMSecsSinceEpoch() + 6000;
    });
    g->setShowInfo(QSettings().value(store_->clientKey()+"grid/showInfo", store_->remote() && store_->remote()->settings["showInfo"].toBool()).toBool());
    g->setStretch(QSettings().value(store_->clientKey()+"grid/stretch", !store_->remote() || store_->remote()->settings["stretch"].toBool(true)).toBool());
    g->setEditable(!store_->remote() && isAdmin());
}

bool MainWindow::viewBusy(const QString &viewId, const QString &exceptScreen) const
{
    for (auto it = monitorWins_.begin(); it != monitorWins_.end(); ++it)
        if (it.key() != exceptScreen && it.value() && it.value()->viewId() == viewId)
            return true;
    return false;
}

// Вид для доп. экрана: заданный, если свободен; иначе новый «Монитор N»
QString MainWindow::freeViewFor(const QString &screen, const QString &preferred)
{
    auto freeOk = [&](const QString &id) {
        return !id.isEmpty() && store_->view(id) && id != store_->currentViewId() && !viewBusy(id, screen);
    };
    if (freeOk(preferred))
        return preferred;
    int n = 2;
    const auto screens = QGuiApplication::screens();
    for (int i = 0; i < screens.size(); ++i)
        if (screens[i]->name() == screen)
            n = i + 1;
    return store_->addView(tr("Монитор %1").arg(n), "2x2");
}

void MainWindow::openMonitor(QScreen *screen, const QString &viewId)
{
    if (!screen)
        return;
    const QString name = screen->name();
    if (MonitorWindow *w = monitorWins_.value(name)) {
        if (isVisible())
            w->showOnScreen(screen);
        return;
    }
    const DeviceStore::MonitorCfg *cfg = store_->monitor(name);
    const QString view = freeViewFor(name, viewId.isEmpty() && cfg ? cfg->viewId : viewId);
    auto *w = new MonitorWindow(store_, name, view, [this, name](const QString &id) {
        return id == store_->currentViewId() || viewBusy(id, name);
    });
    wireGrid(w->grid());
    connect(w, &MonitorWindow::fullscreenRequested, this, &MainWindow::toggleFullscreen);
    monitorWins_.insert(name, w);
    // Запомнить: этот экран открыт, с этим видом
    store_->setMonitor({name, screenTitle(screen), view, true});
    connect(w, &MonitorWindow::viewChanged, this, [this](const QString &scr, const QString &id) {
        if (const DeviceStore::MonitorCfg *c = store_->monitor(scr)) {
            DeviceStore::MonitorCfg m = *c;
            m.viewId = id;
            store_->setMonitor(m);
        }
        refreshViews();
        for (const auto &o : monitorWins_)
            if (o)
                o->refreshViews();
    });
    connect(w, &MonitorWindow::closedByUser, this, [this](const QString &scr) {
        if (const DeviceStore::MonitorCfg *c = store_->monitor(scr)) {
            DeviceStore::MonitorCfg m = *c;
            m.autoOpen = false; // закрыли сами — при следующем запуске не открывать
            store_->setMonitor(m);
        }
        monitorWins_.remove(scr);
        for (const auto &o : monitorWins_)
            if (o)
                o->refreshViews();
    });
    w->showOnScreen(screen);
    w->setFullscreen(window()->isFullScreen());
    if (!window()->isVisible() && (tray_ || store_->remote())) { // программа в трее — доп. экран откроется вместе с главным окном
        w->grid()->setSuspended(true);
        w->hide();
    }
    for (const auto &o : monitorWins_)
        if (o)
            o->refreshViews();
}

void MainWindow::closeMonitor(const QString &screen, bool byApp)
{
    MonitorWindow *w = monitorWins_.value(screen);
    monitorWins_.remove(screen);
    if (!w)
        return;
    w->closingByApp_ = byApp;
    w->close();
}

void MainWindow::applyMonitorConfig()
{
    const auto screens = QGuiApplication::screens();
    // Главное окно — на заданный монитор (если он подключён и окно не там)
    const QString mainName = store_->mainScreen();
    for (QScreen *s : screens)
        if (s->name() == mainName && window()->isVisible() && window()->windowHandle() && window()->windowHandle()->screen() != s) {
            const bool full = window()->isFullScreen(), max = window()->isMaximized();
            if (full || max)
                window()->showNormal();
            window()->windowHandle()->setScreen(s);
            const QRect g = s->availableGeometry();
            window()->move(g.topLeft() + QPoint(40, 40));
            if (full) {
                Theme::fullScreenFriendly(window());
                window()->showFullScreen();
            } else
                window()->showMaximized();
        }
    // Доп. экраны
    for (const auto &m : store_->monitors()) {
        QScreen *sc = nullptr;
        for (QScreen *s : screens)
            if (s->name() == m.screen)
                sc = s;
        const bool isMainScreen = window()->windowHandle() && sc && window()->windowHandle()->screen() == sc;
        if (m.autoOpen && sc && !isMainScreen) {
            if (!monitorWins_.value(m.screen))
                openMonitor(sc, m.viewId);
            else if (monitorWins_.value(m.screen)->viewId() != m.viewId && !viewBusy(m.viewId, m.screen) &&
                     store_->view(m.viewId))
                monitorWins_.value(m.screen)->switchView(m.viewId);
        } else if ((!m.autoOpen || isMainScreen) && monitorWins_.value(m.screen)) {
            closeMonitor(m.screen, true);
        }
    }
}

void MainWindow::fillScreensMenu(QMenu *m)
{
    m->clear();
    const auto screens = QGuiApplication::screens();
    QScreen *mine = window()->windowHandle() ? window()->windowHandle()->screen() : nullptr;
    for (int i = 0; i < screens.size(); ++i) {
        QScreen *s = screens[i];
        const QString name = s->name();
        const QString label = tr("Монитор %1: %2").arg(i + 1).arg(screenTitle(s));
        if (s == mine) {
            m->addAction(Theme::icon("view", Theme::kTextDim), label + tr(" — главное окно"))->setEnabled(false);
            continue;
        }
        QAction *a = m->addAction(Theme::icon("view"), label);
        a->setCheckable(true);
        a->setChecked(monitorWins_.value(name) != nullptr);
        connect(a, &QAction::triggered, this, [this, s, name](bool on) {
            if (on) {
                openMonitor(s);
            } else {
                if (const DeviceStore::MonitorCfg *c = store_->monitor(name)) {
                    DeviceStore::MonitorCfg cfg = *c;
                    cfg.autoOpen = false;
                    store_->setMonitor(cfg);
                }
                closeMonitor(name, true);
            }
        });
    }
    if (screens.size() < 2) {
        m->addSeparator();
        m->addAction(tr("Подключён один монитор"))->setEnabled(false);
        // Для одного монитора — доп. экран в обычном окне (например, для второго вида рядом)
        m->addAction(Theme::icon("add"), tr("Открыть доп. экран в окне"), this, [this, mine] {
            if (!mine)
                return;
            openMonitor(mine);
            if (!window()->isFullScreen())
                if (MonitorWindow *w = monitorWins_.value(mine->name()))
                    w->showNormal();
            // На мониторе главного окна доп. экран при запуске не открываем
            if (const DeviceStore::MonitorCfg *c = store_->monitor(mine->name())) {
                DeviceStore::MonitorCfg cfg = *c;
                cfg.autoOpen = false;
                store_->setMonitor(cfg);
            }
        });
    }
    m->addSeparator();
    m->addAction(Theme::icon("settings"), tr("Настроить мониторы…"), this, [this] { openSettings(true); });
}

void MainWindow::showFolderBlocked(const QString &preferred, const QString &used)
{
        static bool shown = false; // объясняем один раз за сеанс
        if (shown)
            return;
        shown = true;
        QMessageBox::warning(
            this, tr("Нет доступа к папке"),
            tr("Windows не разрешает программе сохранять файлы в папку:\n%1\n\n"
               "Обычно это «Контролируемый доступ к папкам» Защитника Windows. Файлы сохранены сюда:\n%2\n\n"
               "Чтобы сохранять в нужную папку: выберите другую папку в Настройках или разрешите "
               "DNO.CAM Viewer в «Безопасность Windows → Защита от вирусов и угроз → Защита от программ-шантажистов → "
               "Разрешить работу приложения через контролируемый доступ к папкам».")
                .arg(preferred, used));
    }

void MainWindow::initClient()
{
    setWindowFlags(Qt::Widget);
    setCentralWidget(buildLivePage());
    splitter_->restoreState(QSettings().value(store_->clientKey()+"window/splitter").toByteArray());
    tree_->setEditable(false);
    StreamManager::instance().setHwDecode(store_->hwDecode() != "off");
    wireGrid(grid_);
    connect(tree_, &DeviceTree::showChannels, this, [this](const QVector<QString> &ids) {
        const int start = ids.size() == 1 && grid_->selectedCell() >= 0 ? grid_->selectedCell() : grid_->firstFreeCell();
        grid_->placeCameras(ids, qMax(0,start));
    });
    connect(grid_, &VideoGrid::cellsChanged,this,&MainWindow::saveCurrentView);
    connect(grid_, &VideoGrid::stats,this,[this](int streams,int playing) {
        if (QDateTime::currentMSecsSinceEpoch() >= statsHoldUntil_)
            streamsInfo_->setText(tr("Потоков: %1 · с видео: %2").arg(streams).arg(playing));
    });
    connect(grid_, &VideoGrid::stretchChanged,this,[this](bool on) {
        QSettings().setValue(store_->clientKey()+"grid/stretch",on);
    });
    connect(grid_, &VideoGrid::fullscreenRequested,this,&MainWindow::toggleFullscreen);
    setPanelHidden(QSettings().value(store_->clientKey()+"window/panelHidden",false).toBool());
    refreshViews();
    switchView(store_->currentViewId());
    QTimer::singleShot(0,this,&MainWindow::applyMonitorConfig);
    connect(qApp,&QGuiApplication::screenAdded,this,[this]{ applyMonitorConfig(); });
    connect(qApp,&QGuiApplication::screenRemoved,this,[this](QScreen *s){ closeMonitor(s->name(),true); });
}

void MainWindow::suspendClient(bool hidden)
{
    grid_->setSuspended(hidden || !isVisible());
    for (auto w : monitorWins_) if (w) {
        w->grid()->setSuspended(hidden);
        w->setVisible(!hidden);
    }
    if (hidden && ptzPanel_) ptzPanel_->hide();
}

void MainWindow::stopClient()
{
    if (!store_->remote()) return;
    saveCurrentView();
    QSettings().setValue(store_->clientKey()+"window/splitter",splitter_->saveState());
    suspendClient(true);
    if (ptzPanel_) {
        delete ptzPanel_;
        ptzPanel_ = nullptr;
    }
    for (auto w : monitorWins_) if (w) {
        w->closingByApp_ = true;
        w->grid()->stopAllRecordings();
        delete w.data();
    }
    monitorWins_.clear();
    grid_->stopAllRecordings();
    store_->save();
}

void MainWindow::clientSettings(bool monitors)
{
    if (!store_->remote()) return;
    auto d = new SettingsDialog(store_, store_->viewer(), this);
    d->setAttribute(Qt::WA_DeleteOnClose);
    connect(d,&QDialog::finished,this,[this](int result) {
        if (result==SettingsDialog::SwitchWorkspace) emit clientLocalModeRequested();
    });
    if (monitors) d->showMonitorsTab();
    connect(d,&QDialog::accepted,this,[this] {
        refreshViews();
        applyMonitorConfig();
        switchView(store_->currentViewId());
        for (auto w : monitorWins_) if (w) w->grid()->restartAll();
        emit clientPreferencesChanged();
    });
    d->open();
}
