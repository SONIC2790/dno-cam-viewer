#include "RemoteViewer.h"
#include "MainWindow.h"
#include "RecServer.h"
#include "Crypto.h"
#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QMenu>
#include <QShortcut>
#include <QSystemTrayIcon>
#include "ArchivePage.h"
#include "DeviceTree.h"
#include "DeviceStore.h"
#include "Theme.h"
#include "VideoGrid.h"
#include <QButtonGroup>
#include <QComboBox>
#include <QDialog>
#include <QFormLayout>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QSettings>
#include <QSplitter>
#include <QStackedWidget>
#include <QThreadPool>
#include <QTimer>
#include <QToolButton>
#include <QUuid>

namespace {
using Reply = RemoteSession::Reply;

void signOut(RemoteSession &session)
{
    if (session.cookie.isEmpty()) return;
    QThreadPool::globalInstance()->start([s = session] { s.request("/api/logout", "{}"); });
    session.cookie.clear();
}

class ServerLogin : public QDialog {
public:
    static constexpr int LocalMode = 2;
    RemoteSession session;
    explicit ServerLogin(QWidget *parent, const QString &reason, bool resume) : QDialog(parent)
    {
        setWindowTitle(tr("Подключиться к регистратору DNO.CAM"));
        auto fields = new QFormLayout(this);
        auto hint = new QLabel(tr("Укажите адрес главного компьютера и учётную запись DNO.CAM. Для доступа к записям на нём должна работать служба записи."));
        hint->setWordWrap(true);
        fields->addRow(hint);
        address->setPlaceholderText(tr("IP или имя сервера, порт 8088"));
        address->setText(QSettings().value("remote/address").toString());
        user->setText(QSettings().value("remote/user").toString());
        password->setEchoMode(QLineEdit::Password);
        fields->addRow(tr("Сервер HTTPS"), address);
        fields->addRow(tr("Пользователь"), user);
        fields->addRow(tr("Пароль"), password);
        fields->addRow(remember);
        fields->addRow(login);
        auto local = new QPushButton(tr("Работать локально"));
        local->setAutoDefault(false);
        fields->addRow(local);
        connect(local,&QPushButton::clicked,this,[this] {
            if (RemoteViewer::saveMode(false,this)) done(LocalMode);
        });
        message->setText(reason);
        message->setTextFormat(Qt::PlainText);
        message->setWordWrap(true);
        fields->addRow(message);
        connect(login, &QPushButton::clicked, this, &ServerLogin::signIn);
        login->setDefault(true);
        resize(480, 290);
        if (!address->text().isEmpty()) (user->text().isEmpty() ? user : password)->setFocus();
        if (resume && QSettings().contains("remote/session")) resumeSession();
    }
    ~ServerLogin() override { if (result() != Accepted) signOut(session); }
private:
    QLineEdit *address = new QLineEdit, *user = new QLineEdit, *password = new QLineEdit;
    QCheckBox *remember = new QCheckBox(tr("Запомнить вход на этом компьютере"));
    QPushButton *login = new QPushButton(tr("Подключиться"));
    QLabel *message = new QLabel;
    void resumeSession()
    {
        const auto blob = Crypto::unprotectLocal(QSettings().value("remote/session").toString());
        auto saved = QJsonDocument::fromJson(blob.toUtf8()).object();
        if (saved["address"].toString() != address->text() || saved["user"].toString() != user->text()) return;
        session.address = QUrl("https://" + address->text());
        session.fingerprint = saved["fingerprint"].toString().toLatin1();
        session.cookie = saved["cookie"].toString().toLatin1();
        if (session.cookie.isEmpty() || session.fingerprint.isEmpty()) return failed(tr("Войдите снова."));
        remember->setChecked(true);
        busy();
        message->setText(tr("Восстановление сеанса…"));
        session.fetch(this, "/api/state", [this](Reply r) {
            if (!r.error.isEmpty() || r.data["user"].toString() != user->text()) {
                session.cookie.clear();
                if (r.code == 401) QSettings().remove("remote/session");
                return failed(r.error.isEmpty() ? tr("Войдите снова.") : r.error);
            }
            loadProfile(r.data);
        });
    }

    void busy()
    {
        login->setEnabled(false);
        for (auto *edit : {address, user, password}) edit->setReadOnly(true);
    }

    void failed(QString error)
    {
        signOut(session);
        login->setEnabled(true);
        for (auto *edit : {address, user, password}) edit->setReadOnly(false);
        message->setText(error.isEmpty() ? tr("Сервер не передал профиль") : error);
    }

    void signIn()
    {
        if (!session.cookie.isEmpty() || !login->isEnabled()) return;
        QString host = address->text().trimmed();
        if (!host.contains("://")) host.prepend("https://");
        QUrl url(host, QUrl::StrictMode);
        if (url.scheme() != "https" || !url.isValid() || url.host().isEmpty() || !url.userInfo().isEmpty() ||
            url.hasQuery() || url.hasFragment() || url.port(8088) == 0 || url.path().size() > 1) {
            message->setText(tr("Укажите IP или имя сервера и порт HTTPS, например camera:8088."));
            return;
        }
        url.setPort(url.port(8088));
        url.setPath({});
        session = {};
        session.address = url;
        auto key = "remote/certificates/" + QString::fromLatin1(url.authority().toUtf8().toHex());
        session.fingerprint = QSettings().value(key).toByteArray();
        busy();
        message->setText(tr("Подключение…"));
        const auto body = QJsonDocument(QJsonObject{{"user",user->text().trimmed()}, {"password",password->text()}, {"recorderOnly",true}})
                              .toJson(QJsonDocument::Compact);
        session.fetch(this, "/api/login", [this, key, url](Reply r) {
            login->setEnabled(true);
            for (auto *edit : {address, user, password}) edit->setReadOnly(false);
            if (!r.fingerprint.isEmpty() && r.fingerprint != session.fingerprint) {
                QString warning = session.fingerprint.isEmpty() ? tr("Первое подключение") : tr("Сертификат изменился!");
                QPointer<ServerLogin> guard(this);
                auto answer = QMessageBox::warning(this, warning,
                    tr("Сверьте SHA-256 на вкладке «Сервер» в настройках DNO.CAM на %1.\n\n%2\n\nОтпечаток совпадает?")
                        .arg(url.authority(), QString::fromLatin1(r.fingerprint)), QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
                if (!guard) return;
                if (answer == QMessageBox::Yes && isVisible()) {
                    QSettings().setValue(key, r.fingerprint);
                    signIn();
                    return;
                }
            }
            password->clear();
            if (!r.error.isEmpty() || r.cookie.isEmpty()) {
                message->setText(r.error.isEmpty() ? tr("Сервер не выдал сеанс") : r.error);
                return;
            }
            session.cookie = r.cookie;
            loadProfile(r.data);
        }, body);
    }

    void loadProfile(const QJsonObject &identity)
    {
        session.key = QUuid::createUuid().toString();
        session.user = identity["user"].toString();
        session.role = identity["roleTitle"].toString();
        session.admin = identity["role"].toString() == "admin";
        busy();
        message->setText(tr("Загрузка прав, камер и видов…"));
        session.fetch(this, "/api/tree", [this](Reply tree) {
            if (!tree.error.isEmpty() || !tree.data["devices"].isArray()) return failed(tree.error);
            session.tree = tree.data;
            session.readChannels();
            session.fetch(this, "/api/views?deviceArchive=1", [this](Reply views) {
                if (!views.error.isEmpty() || !views.data["views"].isArray()) return failed(views.error);
                session.settings = views.data;
                QSettings prefs;
                prefs.setValue("remote/address", session.address.authority());
                prefs.setValue("remote/user", session.user);
                prefs.remove("remote/session");
                if (remember->isChecked()) {
                    auto data = QJsonDocument(QJsonObject{{"address",session.address.authority()},
                        {"user",session.user},{"fingerprint",QString::fromLatin1(session.fingerprint)},
                        {"cookie",QString::fromLatin1(session.cookie)}}).toJson(QJsonDocument::Compact);
                    auto encrypted = Crypto::protectLocal(QString::fromUtf8(data));
                    if (!encrypted.isEmpty()) prefs.setValue("remote/session", encrypted);
                }
                accept();
            });
        });
    }
};

class ClientWindow : public QMainWindow {
    Q_OBJECT
    Q_INVOKABLE void restoreViewer(QString) { restore(); }
public:
    RemoteViewer *viewer = nullptr;
    QSystemTrayIcon tray{QApplication::windowIcon()};
    QMenu menu;
    QElapsedTimer activity;
    bool exiting = false;
    bool loggingIn = false;
    ClientWindow()
    {
        resize(1400,850);
        setWindowTitle(tr("Клиент DNO.CAM"));
        auto geometry = QSettings().value("remote/geometry").toByteArray();
        if (!geometry.isEmpty()) restoreGeometry(geometry);
        if (QSystemTrayIcon::isSystemTrayAvailable()) {
            menu.addAction(tr("Открыть клиент DNO.CAM"), this, [this] { restore(); });
            menu.addAction(tr("Выход"), this, [this] { exiting = true; qApp->quit(); });
            tray.setContextMenu(&menu);
            tray.setToolTip(windowTitle());
            connect(&tray, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason why) {
                if (why == QSystemTrayIcon::Trigger || why == QSystemTrayIcon::DoubleClick) restore();
            });
            tray.show();
        }
        auto toggle = [this] { if (isFullScreen()) showNormal(); else showFullScreen(); };
        connect(new QShortcut(QKeySequence(Qt::Key_F11),this), &QShortcut::activated, this, toggle);
        connect(new QShortcut(QKeySequence(Qt::Key_Escape),this), &QShortcut::activated, this, [this] {
            if (isFullScreen()) showNormal();
        });
        connect(new QShortcut(QKeySequence(Qt::CTRL + Qt::Key_B),this), &QShortcut::activated, this, [this] {
            if (viewer) viewer->togglePanel();
        });
        qApp->installEventFilter(this);
        auto idle = new QTimer(this);
        connect(idle, &QTimer::timeout, this, [this] {
            if (viewer && viewer->autoLockMinutes() > 0 && activity.elapsed() >= 60000LL * viewer->autoLockMinutes())
                emit viewer->disconnected(tr("Сеанс завершён из-за бездействия."));
        });
        idle->start(5000);
    }
    std::function<void()> login;
    void restore()
    {
        if (loggingIn) {
            if (auto dialog = qApp->activeModalWidget()) { dialog->raise(); dialog->activateWindow(); }
            return;
        }
        if (!viewer) return login();
        if (isMinimized()) showNormal();
        show();
        viewer->suspend(false);
        raise();
        activateWindow();
    }
    bool eventFilter(QObject *o, QEvent *e) override
    {
        if (e->type() == QEvent::KeyPress || e->type() == QEvent::MouseMove ||
            e->type() == QEvent::MouseButtonPress || e->type() == QEvent::Wheel) activity.restart();
        return QMainWindow::eventFilter(o,e);
    }
    void closeEvent(QCloseEvent *event) override
    {
        if (!exiting && tray.isVisible() && MainWindow::closeToTray()) {
            event->ignore();
            if (viewer) viewer->suspend(true);
            hide();
        } else {
            event->accept();
            qApp->quit();
        }
    }
};
}

bool RemoteViewer::clientInstallation()
{
    const auto path = QCoreApplication::applicationDirPath() + "/installation.ini";
    if (QFileInfo::exists(path)) return QSettings(path, QSettings::IniFormat).value("setup/client").toBool();
    return !RecServer::available();
}

namespace {
QString modeKey(bool clientInstallation)
{
    return clientInstallation ? QStringLiteral("remote/mode") : QStringLiteral("remote/fullMode");
}
}

bool RemoteViewer::saveMode(bool server,QWidget *owner)
{
    QSettings prefs;
    prefs.setValue(modeKey(clientInstallation()),server ? "server" : "local");
    if (!server) prefs.remove("remote/session");
    prefs.sync();
    if (prefs.status()==QSettings::NoError) return true;
    QMessageBox::warning(owner,tr("Рабочее место"),tr("Не удалось сохранить режим запуска."));
    return false;
}

int RemoteViewer::chooseMode()
{
    const bool client = clientInstallation();
    auto mode = QSettings().value(modeKey(client),client ? QString() : QStringLiteral("local")).toString();
    if (mode != "server" && mode != "local") {
        QDialog dialog;
        dialog.setWindowTitle(tr("Клиент DNO.CAM"));
        auto column = new QVBoxLayout(&dialog);
        column->setContentsMargins(26,24,26,24);
        column->setSpacing(14);
        column->addWidget(new QLabel(tr("Как вы хотите работать с DNO.CAM?")));
        auto local = new QPushButton(tr("Работать локально"));
        auto server = new QPushButton(tr("Подключиться к серверу DNO.CAM"));
        server->setObjectName("Primary");
        for (auto button : {server,local}) {
            button->setMinimumSize(360,42);
            column->addWidget(button);
            connect(button, &QPushButton::clicked, &dialog, [&,button] {
                mode = button == server ? "server" : "local";
                dialog.accept();
            });
        }
        if (dialog.exec() != QDialog::Accepted) return -1;
        if (!saveMode(mode=="server")) return -1;
    }
    return mode == "server" ? 1 : 0;
}

int RemoteViewer::runClient(bool trayStart)
{
    qApp->setQuitOnLastWindowClosed(false);
    ClientWindow window;
    window.setProperty("viewerRoot", true);
    QString reason;
    bool resume = true;
    window.login = [&] {
        if (window.loggingIn || window.viewer || window.exiting) return;
        window.loggingIn = true;
        ServerLogin dialog(nullptr, reason, resume);
        resume = false;
        int result = dialog.exec();
        window.loggingIn = false;
        if (result==ServerLogin::LocalMode) {
            qApp->exit(ModeChanged);
            return;
        }
        if (result != QDialog::Accepted) { qApp->quit(); return; }
        auto viewer = new RemoteViewer(std::move(dialog.session), &window);
        window.viewer = viewer;
        window.setCentralWidget(viewer);
        window.setWindowTitle(viewer->title());
        window.activity.restart();
        connect(viewer, &RemoteViewer::fullscreenRequested, &window, [&] {
            if (window.isFullScreen()) window.showNormal(); else window.showFullScreen();
        });
        connect(viewer, &RemoteViewer::disconnected, &window, [&,viewer](QString why) {
            if (window.viewer != viewer) return;
            reason = why;
            const bool hidden = !window.isVisible();
            window.viewer = nullptr;
            QSettings().remove("remote/session");
            viewer->stop();
            if (auto modal = qApp->activeModalWidget())
                if (viewer->isAncestorOf(modal)) modal->close();
            window.hide();
            window.takeCentralWidget()->deleteLater();
            if (!hidden) QTimer::singleShot(0,&window,window.login);
        });
        window.restore();
    };
    if (!trayStart || !window.tray.isVisible()) QTimer::singleShot(0,&window,window.login);
    int rc = qApp->exec();
    if (window.viewer) {
        QSettings().setValue("remote/geometry",window.saveGeometry());
        if (QSettings().contains("remote/session")) window.viewer->session_.cookie.clear();
        window.viewer->stop();
    }
    return rc;
}

void RemoteViewer::suspend(bool hidden)
{
    live_->suspendClient(hidden);
    if (hidden) archive_->setActive(false);
    else archive_->setActive(archive_->isVisible());
}

QString RemoteViewer::title() const
{
    return tr("DNO.CAM Viewer • %1 • %2 (%3)").arg(session_.address.authority(), session_.user, session_.role);
}

RemoteViewer::RemoteViewer(RemoteSession session, QWidget *parent)
    : QWidget(parent), session_(std::move(session))
{
    auto liveStore = new DeviceStore(this);
    auto archiveStore = new DeviceStore(this);
    liveStore->loadRemote(&session_, false);
    archiveStore->loadRemote(&session_, true);
    auto outer = new QVBoxLayout(this);
    outer->setContentsMargins(0,0,0,0);
    outer->setSpacing(0);
    auto header = new QWidget;
    header->setObjectName("Header");
    header->setFixedHeight(50);
    auto bar = new QHBoxLayout(header);
    bar->setContentsMargins(16,0,10,0);
    auto logo = new QLabel("DNO.CAM <b>VIEWER</b>");
    logo->setObjectName("Logo");
    bar->addWidget(logo);
    bar->addSpacing(32);
    auto tabs = new QButtonGroup(this);
    for (auto name : {tr("Просмотр"), tr("Архив")}) {
        auto b = new QToolButton;
        b->setObjectName("HeaderTab");
        b->setText(name);
        b->setFixedHeight(50);
        b->setCheckable(true);
        tabs->addButton(b, tabs->buttons().size());
        bar->addWidget(b);
    }
    bar->addStretch();
    auto identity = new QLabel;
    identity->setTextFormat(Qt::PlainText);
    identity->setText(tr("%1  •  %2").arg(session_.address.authority(), session_.user));
    identity->setToolTip(title());
    bar->addWidget(identity);
    auto settings = new QToolButton;
    settings->setObjectName("ClientSettings");
    settings->setIcon(Theme::icon("settings"));
    settings->setIconSize(QSize(20,20));
    settings->setToolTip(tr("Настройки"));
    settings->setAccessibleName(tr("Настройки"));
    settings->setAutoRaise(true);
    bar->addWidget(settings);
    connect(settings,&QToolButton::clicked,this,[this] { live_->clientSettings(); });
    auto exports = new QPushButton(Theme::icon("export"),tr("Выгрузки"));
    exports->hide();
    bar->addWidget(exports);
    auto leave = new QPushButton(tr("Отключиться"));
    bar->addWidget(leave);
    connect(leave, &QPushButton::clicked, this, [this] { emit disconnected({}); });
    outer->addWidget(header);
    auto pages = new QStackedWidget;
    outer->addWidget(pages,1);
    live_ = new MainWindow(liveStore,pages);
    pages->addWidget(live_);
    grid_ = live_->clientGrid();
    archive_ = new ArchivePage(archiveStore);
    connect(live_,&MainWindow::clientPreferencesChanged,archiveStore,&DeviceStore::loadClient);
    connect(live_,&MainWindow::clientFullscreen,this,&RemoteViewer::fullscreenRequested);
    connect(live_,&MainWindow::clientLocalModeRequested,this,[this] {
        if ((archive_->exportsActive() || live_->manualRecordingCount()) &&
            QMessageBox::question(this,tr("Рабочее место"),
                tr("При переключении текущие выгрузки и ручные записи будут остановлены. Продолжить?"),
                QMessageBox::Yes | QMessageBox::No,QMessageBox::No)!=QMessageBox::Yes)
            return;
        if (saveMode(false,this)) qApp->exit(ModeChanged);
    });
    connect(archive_,&ArchivePage::exportsChanged,this,[exports](int active,int total) {
        exports->setVisible(total > 0);
        exports->setText(active ? tr("Выгрузки (%1)").arg(active) : tr("Выгрузки"));
    });
    connect(exports,&QPushButton::clicked,archive_,&ArchivePage::showExports);
    pages->addWidget(archive_);
    connect(tabs, &QButtonGroup::idClicked, pages, &QStackedWidget::setCurrentIndex);
    connect(pages, &QStackedWidget::currentChanged, this, [this,tabs](int i) {
        tabs->button(i)->setChecked(true);
        grid_->setSuspended(i != 0);
        archive_->setActive(i == 1);
    });
    connect(live_, &MainWindow::clientArchive, this, [this,pages](const QString &id) {
        pages->setCurrentIndex(1);
        archive_->openCamera(id);
    });
    tabs->button(0)->setChecked(true);
    tabs->button(0)->setEnabled(!session_.live.isEmpty() || session_.archive.isEmpty());
    tabs->button(1)->setEnabled(!session_.archive.isEmpty());
    if (session_.live.isEmpty() && !session_.archive.isEmpty()) pages->setCurrentIndex(1);

    // Если права изменились, закрываем уже открытые потоки и требуем нового входа.
    auto poll = new QTimer(this);
    connect(poll, &QTimer::timeout, this, [this,liveStore,archiveStore] {
        if (checking_ || stopped_) return;
        checking_ = true;
        session_.fetch(this, "/api/tree", [this,liveStore,archiveStore](Reply reply) {
            checking_ = false;
            if (stopped_) return;
            if (!reply.error.isEmpty()) {
                emit disconnected(reply.error);
                return;
            }
            auto directory = [](const QJsonObject &tree) {
                QJsonArray devices;
                for (auto value : tree["devices"].toArray()) {
                    auto dev = value.toObject();
                    dev.remove("online");
                    QJsonArray cams;
                    for (auto channel : dev["channels"].toArray()) {
                        auto cam = channel.toObject();
                        for (auto key : {"recording","ptz","srv"}) cam.remove(key);
                        cams.append(cam);
                    }
                    dev["channels"] = cams;
                    devices.append(dev);
                }
                return QJsonObject{{"groups",tree["groups"]},{"devices",devices}};
            };
            const auto previous = directory(session_.tree);
            const auto live = session_.live, archive = session_.archive;
            session_.tree = reply.data;
            session_.readChannels();
            if (live != session_.live || archive != session_.archive || previous != directory(session_.tree)) {
                emit disconnected(tr("Права или состав камер изменились. Подключитесь снова."));
                return;
            }
            for (auto v : session_.tree["devices"].toArray()) {
                auto d = v.toObject();
                if (d["online"].toInt(-1) >= 0)
                    for (auto store : {liveStore,archiveStore}) store->setOnline(d["id"].toString(), d["online"].toInt() == 1);
            }
        });
    });
    poll->start(15000);
}

void RemoteViewer::togglePanel() { live_->toggleClientPanel(); }

void RemoteViewer::stop()
{
    if (stopped_) return;
    stopped_ = true;
    live_->stopClient();
    archive_->setActive(false);
    signOut(session_);
}

#include "RemoteViewer.moc"
