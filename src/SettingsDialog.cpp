#include <QListWidget>
#include <QJsonDocument>
#include "SettingsDialog.h"
#include "DeviceDialog.h"
#include "ConfigBackup.h"
#include "RecServer.h"

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <QTimer>
#include <QJsonObject>
#include <QJsonArray>
#include <QInputDialog>
#include <QPointer>
#include "Auth.h"
#include "Autostart.h"
#include "MainWindow.h"
#include "StreamDecoder.h"
#include "StreamManager.h"
#include "Theme.h"
#include "DeviceStore.h"
#include "Export.h"
#include "RecordTaskDialog.h"
#include "WebServer.h"
#include "TlsServer.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
}

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDate>
#include <QDir>
#include <QFileInfo>
#include <QPalette>
#include <QIcon>
#include <QScrollArea>
#include <QSettings>
#include <QSysInfo>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QSpinBox>
#include <QTabBar>
#include <QTabWidget>
#include <QSet>
#include <QWindow>
#include <QScreen>
#include <QGuiApplication>
#include <QTableWidget>
#include <QToolButton>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>
#include <QUrl>
#include <QSignalBlocker>
#include <QUuid>
#include <QVBoxLayout>

namespace {

// Ввод имени/пароля/роли пользователя
class UserDialog : public QDialog {
public:
    UserDialog(const QString &title, bool askName, bool askRole, QWidget *parent) : QDialog(parent)
    {
        setWindowTitle(title);
        setWindowFlags(windowFlags() & ~Qt::WindowContextHelpButtonHint);
        setMinimumWidth(360);
        auto *l = new QVBoxLayout(this);
        auto *f = new QFormLayout;
        f->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
        name = new QLineEdit;
        role = new QComboBox;
        role->addItem(Auth::roleTitle("operator"), "operator");
        role->addItem(Auth::roleTitle("admin"), "admin");
        pass = new QLineEdit;
        pass->setEchoMode(QLineEdit::Password);
        pass2 = new QLineEdit;
        pass2->setEchoMode(QLineEdit::Password);
        if (askName)
            f->addRow(tr("Имя:"), name);
        if (askRole)
            f->addRow(tr("Роль:"), role);
        f->addRow(tr("Пароль:"), pass);
        f->addRow(tr("Повтор пароля:"), pass2);
        name->setVisible(askName);
        role->setVisible(askRole);
        l->addLayout(f);
        auto *hint = new QLabel(tr("Оператор: только просмотр, снимки и ручная запись.\n"
                                   "Администратор: устройства, настройки, пользователи."));
        hint->setObjectName("Hint");
        hint->setVisible(askRole);
        l->addWidget(hint);
        auto *bb = new QDialogButtonBox;
        auto *ok = bb->addButton(tr("Сохранить"), QDialogButtonBox::AcceptRole);
        ok->setObjectName("Primary");
        ok->setDefault(true);
        bb->addButton(tr("Отмена"), QDialogButtonBox::RejectRole);
        connect(bb, &QDialogButtonBox::accepted, this, [this, askName] {
            if (askName && name->text().trimmed().isEmpty()) {
                QMessageBox::warning(this, windowTitle(), tr("Введите имя пользователя."));
                return;
            }
            if (pass->text().size() < 4) {
                QMessageBox::warning(this, windowTitle(), tr("Пароль должен быть не короче 4 символов."));
                return;
            }
            if (pass->text() != pass2->text()) {
                QMessageBox::warning(this, windowTitle(), tr("Пароли не совпадают."));
                return;
            }
            accept();
        });
        connect(bb, &QDialogButtonBox::rejected, this, &QDialog::reject);
        l->addWidget(bb);
        Theme::darkTitleBar(this);
    }
    QLineEdit *name, *pass, *pass2;
    QComboBox *role;
};

// Какие камеры может смотреть пользователь: два столбца галочек — «Видео» (живое) и «Архив»
class CamsDialog : public QDialog {
public:
    enum { ColName = 0, ColLive = 1, ColArch = 2 };
    CamsDialog(const DeviceStore *store, const DeviceStore::User &u, QWidget *parent) : QDialog(parent)
    {
        setWindowTitle(tr("Камеры: %1").arg(u.name));
        setWindowFlags(windowFlags() & ~Qt::WindowContextHelpButtonHint);
        resize(560, 600);
        auto *l = new QVBoxLayout(this);
        allLive = new QCheckBox(tr("Видео — все камеры (и те, что будут добавлены позже)"));
        allArch = new QCheckBox(tr("Архив — все камеры (и те, что будут добавлены позже)"));
        allLive->setChecked(u.allCams);
        allArch->setChecked(u.allArch);
        l->addWidget(allLive);
        l->addWidget(allArch);
        tree = new QTreeWidget;
        tree->setColumnCount(3);
        tree->setHeaderLabels({tr("Камера"), tr("Видео"), tr("Архив")});
        tree->header()->setStretchLastSection(false);
        tree->header()->setSectionResizeMode(ColName, QHeaderView::Stretch);
        tree->header()->setSectionResizeMode(ColLive, QHeaderView::ResizeToContents);
        tree->header()->setSectionResizeMode(ColArch, QHeaderView::ResizeToContents);
        QVector<DeviceInfo> devs = store->devices();
        std::sort(devs.begin(), devs.end(), [store](const DeviceInfo &a, const DeviceInfo &b) {
            const int g = store->groupPath(a.groupId).localeAwareCompare(store->groupPath(b.groupId));
            return g != 0 ? g < 0 : a.name.localeAwareCompare(b.name) < 0;
        });
        auto setChecks = [&u](QTreeWidgetItem *it, const QString &id) {
            it->setData(ColName, Qt::UserRole, id);
            it->setFlags(it->flags() | Qt::ItemIsUserCheckable);
            it->setCheckState(ColLive, u.allCams || u.cams.contains(id) ? Qt::Checked : Qt::Unchecked);
            it->setCheckState(ColArch, u.allArch || u.arch.contains(id) ? Qt::Checked : Qt::Unchecked);
        };
        for (const auto &d : devs) {
            if (d.channels < 1)
                continue;
            const QString path = store->groupPath(d.groupId);
            auto *di = new QTreeWidgetItem(tree);
            di->setText(ColName, path.isEmpty() ? d.name : path + " / " + d.name);
            di->setIcon(ColName, Theme::icon(d.channels > 1 ? "nvr" : "camera", Theme::kText, 16));
            if (d.channels == 1) { // одиночная камера — без раскрытия
                setChecks(di, channelId(d.id, d.firstChannel));
                continue;
            }
            di->setFlags(di->flags() | Qt::ItemIsUserCheckable | Qt::ItemIsAutoTristate);
            for (int i = 0; i < d.channels; ++i) {
                const int ch = d.firstChannel + i;
                const QString title = channelTitle(d, ch);
                auto *ci = new QTreeWidgetItem(di);
                ci->setText(ColName, title.isEmpty() ? tr("Канал %1").arg(ch) : QString("%1. %2").arg(ch).arg(title));
                setChecks(ci, channelId(d.id, ch));
            }
        }
        l->addWidget(tree, 1);
        // Сняли галочку у камеры — «все камеры» в этом столбце больше не верно
        connect(tree, &QTreeWidget::itemChanged, this, [this](QTreeWidgetItem *it, int col) {
            if (syncing_ || it->checkState(col) == Qt::Checked)
                return;
            if (col == ColLive)
                allLive->setChecked(false);
            else if (col == ColArch)
                allArch->setChecked(false);
        });
        connect(allLive, &QCheckBox::toggled, this, [this](bool on) {
            if (on)
                setColumn(ColLive, Qt::Checked);
        });
        connect(allArch, &QCheckBox::toggled, this, [this](bool on) {
            if (on)
                setColumn(ColArch, Qt::Checked);
        });
        auto *row = new QHBoxLayout;
        auto *liveOn = new QPushButton(tr("Видео: все"));
        auto *liveOff = new QPushButton(tr("Видео: снять"));
        auto *archOn = new QPushButton(tr("Архив: все"));
        auto *archOff = new QPushButton(tr("Архив: снять"));
        connect(liveOn, &QPushButton::clicked, this, [this] { setColumn(ColLive, Qt::Checked); });
        connect(liveOff, &QPushButton::clicked, this, [this] { setColumn(ColLive, Qt::Unchecked); });
        connect(archOn, &QPushButton::clicked, this, [this] { setColumn(ColArch, Qt::Checked); });
        connect(archOff, &QPushButton::clicked, this, [this] { setColumn(ColArch, Qt::Unchecked); });
        for (auto *x : {liveOn, liveOff, archOn, archOff})
            row->addWidget(x);
        row->addStretch();
        l->addLayout(row);
        auto *hint = new QLabel(tr("«Видео» — живое видео, звук, PTZ, ручная запись. «Архив» — просмотр и выгрузка записей. "
                                   "Действует в программе, на сервере и в браузере. Администратор видит всё всегда."));
        hint->setObjectName("Hint");
        hint->setWordWrap(true);
        l->addWidget(hint);
        auto *bb = new QDialogButtonBox;
        auto *ok = bb->addButton(tr("Сохранить"), QDialogButtonBox::AcceptRole);
        ok->setObjectName("Primary");
        ok->setDefault(true);
        bb->addButton(tr("Отмена"), QDialogButtonBox::RejectRole);
        connect(bb, &QDialogButtonBox::accepted, this, &QDialog::accept);
        connect(bb, &QDialogButtonBox::rejected, this, &QDialog::reject);
        l->addWidget(bb);
        Theme::darkTitleBar(this);
    }
    void setColumn(int col, Qt::CheckState st)
    {
        syncing_ = st == Qt::Checked;
        for (int i = 0; i < tree->topLevelItemCount(); ++i)
            tree->topLevelItem(i)->setCheckState(col, st);
        syncing_ = false;
    }
    QStringList checked(int col) const
    {
        QStringList out;
        for (QTreeWidgetItemIterator it(tree); *it; ++it) {
            const QString id = (*it)->data(ColName, Qt::UserRole).toString();
            if (!id.isEmpty() && (*it)->checkState(col) == Qt::Checked)
                out << id;
        }
        return out;
    }
    QCheckBox *allLive, *allArch;
    QTreeWidget *tree;

private:
    bool syncing_ = false;
};

QToolButton *dirButton(QLineEdit *edit, QWidget *parent)
{
    auto *b = new QToolButton(parent);
    b->setIcon(Theme::icon("folderopen"));
    b->setToolTip(QObject::tr("Выбрать папку"));
    b->setAutoRaise(true);
    QObject::connect(b, &QToolButton::clicked, parent, [edit, parent] {
        const QString d = QFileDialog::getExistingDirectory(parent, QObject::tr("Выбор папки"), edit->text());
        if (!d.isEmpty())
            edit->setText(QDir::toNativeSeparators(d));
    });
    return b;
}

} // namespace

SettingsDialog::SettingsDialog(DeviceStore *store, const QString &currentUser, QWidget *parent)
    : QDialog(parent), store_(store), currentUser_(currentUser), users_(store->users())
{
    setWindowTitle(tr("Настройки"));
    setWindowFlags(windowFlags() & ~Qt::WindowContextHelpButtonHint);
    auto *l = new QVBoxLayout(this);
    auto *tabs = new QTabWidget;
    tabs_ = tabs;
    tabs->addTab(buildGeneral(), Theme::icon("settings"), tr("Общие"));
    monitorsTab_ = tabs->addTab(buildMonitors(), Theme::icon("view"), tr("Мониторы"));
    if (!store_->remote() && RecServer::available()) // вариант установки «Клиент» — без сервера записи
        recordingTab_ = tabs->addTab(buildRecording(), Theme::icon("rec"), tr("Сервер записи"));
    tabs->addTab(buildWeb(),Theme::icon("web"),tr("Сервер"));
    if (!store_->remote())
        tabs->addTab(buildSecurity(),Theme::icon("lock"),tr("Пользователи и доступ"));
    tabs->addTab(buildAbout(), Theme::icon("info"), tr("Информация о программе"));
    l->addWidget(tabs, 1);

    auto *bb = new QDialogButtonBox;
    auto *ok = bb->addButton(QDialogButtonBox::Save);
    ok->setText(tr("Сохранить"));
    ok->setObjectName("Primary");
    bb->addButton(QDialogButtonBox::Cancel)->setText(tr("Отмена"));
    connect(bb, &QDialogButtonBox::accepted, this, &SettingsDialog::accept);
    connect(bb, &QDialogButtonBox::rejected, this, &QDialog::reject);
    l->addWidget(bb);
    if (store_->remote() && store_->remote()->admin) {
        remoteStatus_ = new QLabel;
        remoteStatus_->setTextFormat(Qt::PlainText);
        remoteStatus_->setWordWrap(true);
        l->insertWidget(l->count()-1,remoteStatus_);
        loadServerSettings(bb);
    }
    auto *bar = tabs->tabBar();
    bar->setElideMode(Qt::ElideNone);
    bar->setUsesScrollButtons(true);
    bar->ensurePolished();
    const auto margins = l->contentsMargins();
    const int width = qMax(1000, bar->sizeHint().width() + margins.left() + margins.right() + 24);
    const QScreen *screen = parent ? parent->screen() : QGuiApplication::primaryScreen();
    resize(screen ? qMin(width, screen->availableGeometry().width() - 24) : width, 560);
    Theme::darkTitleBar(this);
}

QWidget *SettingsDialog::buildGeneral()
{
    auto *w = new QWidget;
    auto *f = new QFormLayout(w);
    f->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
    f->setContentsMargins(16, 16, 16, 16);
    f->setVerticalSpacing(10);

    auto dirRow = [&](QLineEdit *&edit, const QString &value) {
        edit = new QLineEdit(QDir::toNativeSeparators(value));
        auto *row = new QHBoxLayout;
        row->setContentsMargins(0, 0, 0, 0);
        row->addWidget(edit, 1);
        row->addWidget(dirButton(edit, w));
        auto *open = new QToolButton(w);
        open->setIcon(Theme::icon("folder"));
        open->setToolTip(tr("Открыть папку"));
        open->setAutoRaise(true);
        connect(open, &QToolButton::clicked, w, [edit] {
            QDir().mkpath(QDir::fromNativeSeparators(edit->text()));
            QDesktopServices::openUrl(QUrl::fromLocalFile(QDir::fromNativeSeparators(edit->text())));
        });
        row->addWidget(open);
        return row;
    };
    f->addRow(tr("Папка записей:"), dirRow(recDir_, store_->recordDir()));
    f->addRow(tr("Папка снимков:"), dirRow(snapDir_, store_->snapshotDir()));
    if (store_->remote())
        f->addRow(tr("Выгрузка архива:"),dirRow(exportDir_,store_->exportDir()));

    threshold_ = new QSpinBox;
    threshold_->setRange(120, 4320);
    threshold_->setSingleStep(60);
    threshold_->setSuffix(tr(" пикс."));
    threshold_->setValue(store_->mainStreamThreshold());
    threshold_->setToolTip(tr("Если плитка выше этого значения — показывается основной поток, иначе дополнительный"));
    f->addRow(tr("Основной поток с высоты плитки:"), threshold_);

    hw_ = new QCheckBox(tr("Декодирование на видеокарте (%1)").arg(StreamDecoder::hwSummary()));
    hw_->setChecked(store_->hwDecode() != "off");
    f->addRow(QString(), hw_);

    autostart_ = new QCheckBox(tr("Запускать при входе в систему (свёрнутой в трей)"));
    autostart_->setChecked(Autostart::enabled());
    autostart_->setToolTip(tr("Чтобы запись по расписанию шла после перезагрузки компьютера без участия человека. "
                              "Нужен вход пользователя в систему (автовход Windows — отдельная настройка ОС)."));
    f->addRow(tr("Работа в фоне:"), autostart_);
    tray_ = new QCheckBox(tr("Кнопка «Закрыть» сворачивает программу в трей (запись продолжается)"));
    tray_->setChecked(MainWindow::closeToTray());
    tray_->setToolTip(tr("Выход — правой кнопкой по значку у часов → «Выход»"));
    f->addRow(QString(), tray_);

    auto workspace = new QPushButton(Theme::icon("view"),store_->remote() ? tr("Работать локально") :
                                                                     tr("Подключиться к серверу DNO.CAM"));
    workspace->setObjectName("WorkspaceSwitch");
    workspace->setAutoDefault(false);
    workspace->setToolTip(tr("Чтобы применить изменения настроек, сначала нажмите «Сохранить»."));
    f->addRow(tr("Рабочее место:"),workspace);
    connect(workspace,&QPushButton::clicked,this,[this] { done(SwitchWorkspace); });

    if (store_->remote()) {
        auto hint = new QLabel(tr("Эти папки находятся на рабочем месте. Постоянная запись камер идёт на диски главного сервера."));
        hint->setWordWrap(true);
        hint->setObjectName("Hint");
        f->addRow(hint);
        return w;
    }
    auto *cfg = new QLabel(tr("Файл настроек: %1").arg(QDir::toNativeSeparators(store_->configPath())));
    cfg->setObjectName("Hint");
    cfg->setTextInteractionFlags(Qt::TextSelectableByMouse);
    cfg->setWordWrap(true);
    f->addRow(QString(), cfg);
    auto *transfer = new QHBoxLayout;
    auto *exportButton = new QPushButton(tr("Экспорт…"));
    auto *importButton = new QPushButton(tr("Импорт…"));
    transfer->addWidget(exportButton);
    transfer->addWidget(importButton);
    transfer->addStretch();
    f->addRow(tr("Настройки программы:"), transfer);
    connect(exportButton, &QPushButton::clicked, this, &SettingsDialog::exportConfiguration);
    connect(importButton, &QPushButton::clicked, this, &SettingsDialog::importConfiguration);
    QSettings settings;
    if (settings.contains("recserver/pendingRestore")) {
        const QString error = settings.value("recserver/restoreError").toString();
        auto *hint = new QLabel(error.isEmpty() ? tr("Настройки записи будут применены после подключения к службе.")
                                                : tr("Импорт настроек записи ожидает повторного запуска программы. %1").arg(error));
        hint->setTextFormat(Qt::PlainText);
        hint->setWordWrap(true);
        f->addRow(QString(), hint);
    }
    return w;
}

void SettingsDialog::exportConfiguration()
{
    const QString title = tr("Экспорт настроек программы");
    QString path = QFileDialog::getSaveFileName(this, title, "DNO.CAM.dnocamconfig",
                                                 tr("Настройки DNO.CAM Viewer (*.dnocamconfig)"));
    if (path.isEmpty())
        return;
    if (!path.endsWith(".dnocamconfig", Qt::CaseInsensitive))
        path += ".dnocamconfig";
    bool ok = false;
    const QString password = QInputDialog::getText(this, title, tr("Пароль файла (не менее 8 символов):"),
                                                   QLineEdit::Password, {}, &ok);
    if (!ok)
        return;
    if (password.size() < 8) {
        QMessageBox::warning(this, title, tr("Пароль должен содержать не менее 8 символов."));
        return;
    }
    const QString repeat = QInputDialog::getText(this, title, tr("Повторите пароль файла:"),
                                                 QLineEdit::Password, {}, &ok);
    if (!ok)
        return;
    if (repeat != password) {
        QMessageBox::warning(this, title, tr("Пароли не совпадают."));
        return;
    }
    if (auto *main = qobject_cast<MainWindow *>(parentWidget()))
        main->saveWindowSettings();
    const QString error = ConfigBackup::write(*store_, path, password);
    if (error.isEmpty())
        QMessageBox::information(this, title, tr("Файл настроек сохранён."));
    else
        QMessageBox::warning(this, title, error);
}

void SettingsDialog::importConfiguration()
{
    const QString title = tr("Импорт настроек программы");
    const QString path = QFileDialog::getOpenFileName(this, title, {},
                                                     tr("Настройки DNO.CAM Viewer (*.dnocamconfig)"));
    if (path.isEmpty())
        return;
    bool ok = false;
    const QString password = QInputDialog::getText(this, title, tr("Пароль файла:"), QLineEdit::Password, {}, &ok);
    if (!ok)
        return;
    QString error;
    const auto backup = ConfigBackup::read(path, password, &error);
    if (backup.isEmpty()) {
        QMessageBox::warning(this, title, error);
        return;
    }
    const auto config = backup.value("config").toObject();
    if (QMessageBox::question(this, title,
                             tr("В файле устройств: %1, раскладок: %2. При следующем запуске файл заменит текущие настройки, "
                                "устройства и пользователей программы. Настройки службы записи из файла будут применены "
                                "после подключения к службе. Подготовить импорт?")
                                 .arg(config.value("devices").toArray().size()).arg(config.value("views").toArray().size()),
                             QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
        return;
    error = ConfigBackup::stage(backup);
    if (error.isEmpty())
        QMessageBox::information(this, title, tr("Импорт подготовлен. Полностью завершите программу и запустите её снова."));
    else
        QMessageBox::warning(this, title, error);
}

QWidget *SettingsDialog::buildSecurity()
{
    auto *w = new QWidget;
    auto *l = new QVBoxLayout(w);
    l->setContentsMargins(16, 16, 16, 16);
    l->setSpacing(10);

    auto *usersHint = new QLabel(tr("Пользователи — для подключения к серверу и (если включена защита ниже) в саму программу."));
    usersHint->setObjectName("Hint");
    usersHint->setWordWrap(true);
    l->addWidget(usersHint);

    secOn_ = new QCheckBox(tr("Защищать программу паролем (вход при запуске)"));
    secOn_->setChecked(store_->securityOn());

    table_ = new QTableWidget(0, 3);
    table_->setHorizontalHeaderLabels({tr("Пользователь"), tr("Роль"), tr("Камеры")});
    table_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    table_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    table_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    table_->verticalHeader()->hide();
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    table_->setSelectionMode(QAbstractItemView::SingleSelection);
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    l->addWidget(table_, 1);

    auto *row = new QHBoxLayout;
    auto *add = new QPushButton(Theme::icon("add"), tr("Добавить"));
    auto *pass = new QPushButton(Theme::icon("lock"), tr("Сменить пароль"));
    auto *role = new QPushButton(Theme::icon("user"), tr("Сменить роль"));
    auto *cams = new QPushButton(Theme::icon("camera"), tr("Камеры…"));
    cams->setToolTip(tr("Какие камеры может смотреть пользователь"));
    auto *del = new QPushButton(Theme::icon("trash"), tr("Удалить"));
    connect(cams, &QPushButton::clicked, this, &SettingsDialog::editCams);
    connect(table_, &QTableWidget::cellDoubleClicked, this, [this](int, int col) {
        if (col == 2)
            editCams();
    });
    connect(add, &QPushButton::clicked, this, &SettingsDialog::addUser);
    connect(pass, &QPushButton::clicked, this, &SettingsDialog::changePassword);
    connect(role, &QPushButton::clicked, this, &SettingsDialog::changeRole);
    connect(del, &QPushButton::clicked, this, &SettingsDialog::removeUser);
    for (auto *b : {add, pass, role, cams, del})
        row->addWidget(b);
    row->addStretch();
    l->addLayout(row);

    if (store_->remote()) {
        secOn_->hide();
        secOn_->setParent(w);
        secOn_->setChecked(true);
        usersHint->setText(tr("Учётные записи главного сервера. Изменения применяются после «Сохранить»."));
        refreshUsers();
        return w;
    }
    l->addSpacing(8);
    l->addWidget(secOn_);
    exitAdmin_ = new QCheckBox(tr("Выход из программы — только с паролем администратора"));
    exitAdmin_->setChecked(store_->exitNeedsAdmin());
    l->addWidget(exitAdmin_);
    lockOnTray_ = new QCheckBox(tr("Запрашивать пароль при возврате из трея"));
    lockOnTray_->setChecked(store_->lockOnTray());
    lockOnTray_->setToolTip(tr("Если снять галочку, программа откроется под текущим пользователем. "
                               "Автоблокировка при бездействии действует и в трее."));
    l->addWidget(lockOnTray_);

    auto *lockRow = new QHBoxLayout;
    lockRow->addWidget(new QLabel(tr("Автоблокировка при бездействии:")));
    autoLock_ = new QSpinBox;
    autoLock_->setRange(0, 600);
    autoLock_->setSuffix(tr(" мин"));
    autoLock_->setSpecialValueText(tr("выключена"));
    autoLock_->setValue(store_->autoLockMinutes());
    lockRow->addWidget(autoLock_);
    lockRow->addStretch();
    l->addLayout(lockRow);

    auto *autoRow = new QHBoxLayout;
    autoRow->addWidget(new QLabel(tr("Автовход при запуске:")));
    autoLogin_ = new QComboBox;
    autoLogin_->setMinimumWidth(200);
    autoRow->addWidget(autoLogin_);
    autoRow->addStretch();
    l->addLayout(autoRow);
    auto *autoHint = new QLabel(tr("Программа открывается сразу под этим пользователем, без пароля (например, пост охраны "
                                   "с автозапуском). Смена пользователя и блокировка — как обычно, с паролем."));
    autoHint->setObjectName("Hint");
    autoHint->setWordWrap(true);
    l->addWidget(autoHint);

    auto *hint = new QLabel(tr("Оператор видит только просмотр: не может добавлять и изменять устройства, "
                               "открывать настройки и (если включено) закрывать программу."));
    hint->setObjectName("Hint");
    hint->setWordWrap(true);
    l->addWidget(hint);

    auto sync = [this] {
        const bool on = secOn_->isChecked();
        for (QWidget *x : std::initializer_list<QWidget *>{exitAdmin_, lockOnTray_, autoLock_, autoLogin_})
            x->setEnabled(on);
    };
    connect(secOn_, &QCheckBox::toggled, this, sync);
    sync();
    refreshUsers();
    return w;
}

void SettingsDialog::refreshUsers()
{
    table_->setRowCount(users_.size());
    for (int i = 0; i < users_.size(); ++i) {
        auto *n = new QTableWidgetItem(Theme::icon("user", Auth::isAdmin(users_[i].role) ? Theme::kAccent : Theme::kText, 16),
                                       users_[i].name);
        table_->setItem(i, 0, n);
        table_->setItem(i, 1, new QTableWidgetItem(Auth::roleTitle(users_[i].role)));
        const auto &u = users_[i];
        const bool admin = Auth::isAdmin(u.role);
        auto count = [this](bool all, const QStringList &l) {
            return all ? tr("все") : tr("%1 из %2").arg(l.size()).arg(totalChannels());
        };
        auto *c = new QTableWidgetItem(admin ? tr("все")
                                             : tr("видео: %1, архив: %2").arg(count(u.allCams, u.cams), count(u.allArch, u.arch)));
        c->setToolTip(Auth::isAdmin(u.role) ? tr("Администратор видит все камеры") : tr("Двойной щелчок — выбрать камеры"));
        table_->setItem(i, 2, c);
    }
    // Автовход: список пользователей (выбор сохраняется, пока пользователь есть)
    if (autoLogin_) {
        const QString cur = autoLogin_->count() ? autoLogin_->currentData().toString() : store_->autoLoginUser();
        QSignalBlocker b(autoLogin_);
        autoLogin_->clear();
        autoLogin_->addItem(tr("нет (окно входа)"), QString());
        for (const auto &u : users_)
            autoLogin_->addItem(QString("%1  (%2)").arg(u.name, Auth::roleTitle(u.role)), u.name);
        const int idx = autoLogin_->findData(cur);
        autoLogin_->setCurrentIndex(idx < 0 ? 0 : idx);
    }
}

int SettingsDialog::totalChannels() const
{
    int n = 0;
    for (const auto &d : store_->devices())
        n += d.channels;
    return n;
}

void SettingsDialog::editCams()
{
    const int r = table_->currentRow();
    if (r < 0 || r >= users_.size())
        return;
    auto &u = users_[r];
    if (Auth::isAdmin(u.role)) {
        QMessageBox::information(this, tr("Пользователи"),
                                 tr("Администратор видит все камеры. Чтобы ограничить доступ, смените роль на «Оператор»."));
        return;
    }
    CamsDialog d(store_, u, this);
    if (d.exec() != QDialog::Accepted)
        return;
    u.allCams = d.allLive->isChecked();
    u.cams = u.allCams ? QStringList() : d.checked(CamsDialog::ColLive);
    u.allArch = d.allArch->isChecked();
    u.arch = u.allArch ? QStringList() : d.checked(CamsDialog::ColArch);
    refreshUsers();
    table_->selectRow(r);
}

QString SettingsDialog::selectedUser() const
{
    const int r = table_->currentRow();
    return r >= 0 && r < users_.size() ? users_[r].name : QString();
}

int SettingsDialog::adminCount() const
{
    int n = 0;
    for (const auto &u : users_)
        if (Auth::isAdmin(u.role))
            ++n;
    return n;
}

void SettingsDialog::addUser()
{
    UserDialog d(tr("Новый пользователь"), true, true, this);
    if (adminCount() == 0)
        d.role->setCurrentIndex(1); // первый пользователь — администратор
    if (d.exec() != QDialog::Accepted)
        return;
    const QString name = d.name->text().trimmed();
    for (const auto &u : users_)
        if (u.name.compare(name, Qt::CaseInsensitive) == 0) {
            QMessageBox::warning(this, tr("Пользователи"), tr("Пользователь «%1» уже есть.").arg(name));
            return;
        }
    if (store_->remote()) {
        DeviceStore::User user;
        user.name = name;
        user.role = d.role->currentData().toString();
        user.allCams = user.allArch = false;
        users_.append(user);
        remotePasswords_[name] = d.pass->text();
    } else users_.push_back(Auth::makeUser(name,d.role->currentData().toString(),d.pass->text()));
    refreshUsers();
    table_->selectRow(users_.size() - 1);
}

void SettingsDialog::changePassword()
{
    const int r = table_->currentRow();
    if (r < 0 || r >= users_.size())
        return;
    UserDialog d(tr("Пароль: %1").arg(users_[r].name), false, false, this);
    if (d.exec()!=QDialog::Accepted) return;
    if (store_->remote()) remotePasswords_[users_[r].name] = d.pass->text();
    else Auth::setPassword(users_[r],d.pass->text());
}

void SettingsDialog::changeRole()
{
    const int r = table_->currentRow();
    if (r < 0 || r >= users_.size())
        return;
    auto &u = users_[r];
    if (store_->remote() && u.name==currentUser_) {
        QMessageBox::information(this,tr("Пользователи"),tr("Роль текущего пользователя можно изменить из другой учётной записи администратора."));
        return;
    }
    if (Auth::isAdmin(u.role) && adminCount() <= 1 && secOn_->isChecked()) {
        QMessageBox::warning(this, tr("Пользователи"), tr("При включённой защите должен остаться хотя бы один администратор."));
        return;
    }
    u.role = Auth::isAdmin(u.role) ? "operator" : "admin";
    refreshUsers();
    table_->selectRow(r);
}

void SettingsDialog::removeUser()
{
    const int r = table_->currentRow();
    if (r < 0 || r >= users_.size())
        return;
    if (Auth::isAdmin(users_[r].role) && adminCount() <= 1 && secOn_->isChecked()) {
        QMessageBox::warning(this, tr("Пользователи"),
                             tr("При включённой защите нельзя удалить последнего администратора."));
        return;
    }
    if (users_[r].name == currentUser_) {
        QMessageBox::warning(this, tr("Пользователи"), tr("Нельзя удалить пользователя, под которым выполнен вход."));
        return;
    }
    if (QMessageBox::question(this, tr("Пользователи"), tr("Удалить пользователя «%1»?").arg(users_[r].name)) !=
        QMessageBox::Yes)
        return;
    remotePasswords_.remove(users_[r].name);
    users_.removeAt(r);
    refreshUsers();
}

void SettingsDialog::accept()
{
    if (!store_->remote() && secOn_->isChecked() && adminCount() == 0) {
        QMessageBox::warning(this, tr("Безопасность"),
                             tr("Чтобы включить защиту, добавьте хотя бы одного пользователя-администратора."));
        return;
    }
    QVector<DeviceStore::MonitorCfg> monitors = store_->monitors();
    QString screen = store_->mainScreen(), view = store_->currentViewId();
    if (!collectMonitors(monitors, screen, view))
        return;
    const QString hw = hw_->isChecked() ? "auto" : "off";
    const bool hwChanged = hw != store_->hwDecode();
    RecServer *rs = RecServer::instance();
    const bool localTasks = recDirty_ && (!rs || rs->state() != RecServer::State::Online);
    if (!store_->saveDialogSettings([&] {
            store_->setMonitors(monitors);
            store_->setMainScreen(screen);
            store_->setCurrentViewId(view);
            store_->setRecordDir(QDir::fromNativeSeparators(recDir_->text().trimmed()));
            store_->setSnapshotDir(QDir::fromNativeSeparators(snapDir_->text().trimmed()));
            store_->setMainStreamThreshold(threshold_->value());
            store_->setHwDecode(hw);
            if (store_->remote()) {
                store_->setExportDir(QDir::fromNativeSeparators(exportDir_->text().trimmed()));
                return;
            }
            store_->users() = users_;
            store_->setAutoLoginUser(autoLogin_->currentData().toString());
            store_->setSecurityEnabled(secOn_->isChecked());
            store_->setExitNeedsAdmin(exitAdmin_->isChecked());
            store_->setLockOnTray(lockOnTray_->isChecked());
            store_->setAutoLockMinutes(autoLock_->value());
            if (localTasks)
                store_->setRecordTasks(recTasks_);
        })) {
        QMessageBox::warning(this, tr("Настройки"),
                             tr("Не удалось сохранить настройки в файл %1. Проверьте права на запись и свободное место.")
                                 .arg(QDir::toNativeSeparators(store_->configPath())));
        return;
    }
    emit store_->accessChanged();
    if (hwChanged)
        StreamManager::instance().setHwDecode(hw_->isChecked());
    MainWindow::setCloseToTray(tray_->isChecked());
    if (autostart_->isChecked() != Autostart::enabled() && !Autostart::setEnabled(autostart_->isChecked()))
        QMessageBox::warning(this, tr("Автозапуск"), tr("Не удалось изменить автозапуск программы."));
    if (store_->remote()) {
        if (saveServerSettings_ && saveServerSettings_()) return;
        return QDialog::accept();
    }
    if (recDirty_) {
        if (!localTasks) {
            rs->saveTasks(recTasks_, [](const QString &e) {
                if (!e.isEmpty())
                    QMessageBox::warning(nullptr, QObject::tr("Задания записи"), e);
            });
        } else {
            emit store_->recordTasksChanged();
            QMessageBox::warning(this, tr("Задания записи"),
                                 tr("Служба записи не подключена: задания сохранены в программе и будут переданы службе, "
                                    "когда она заработает (если в службе ещё нет заданий)."));
        }
    }
    if (webOn_->isChecked() && users_.isEmpty()) {
        QMessageBox::warning(this, tr("Сервер"),
                             tr("Для подключения к серверу добавьте хотя бы одного пользователя на вкладке "
                                "«Пользователи и доступ». Защищать паролем саму программу для этого не нужно."));
    }
    WebServer::saveSettings(webOn_->isChecked(), quint16(webPort_->value()));
    {
        const QString pass = webPfxPass_->text().isEmpty() ? TlsServer::pfxPasswordSetting() : webPfxPass_->text();
        const QString pfx = QDir::fromNativeSeparators(webPfx_->text().trimmed());
        TlsServer::saveHttpsSettings(webHttps_->isChecked(), pfx, pfx.isEmpty() ? QString() : pass);
    }
    QDialog::accept();
}

// ---------------- Сервер записи ----------------

namespace {
enum RecCol { ROn, RName, RCams, RMode, RDays, RTime, RQuality, RKeep, RCount };
enum VolCol { VPath, VState, VSize, VFree, VRec, VReserve, VSmart, VCount };

QString sizeText(double bytes)
{
    if (bytes <= 0)
        return QStringLiteral("—");
    const double gb = bytes / (1024.0 * 1024 * 1024);
    if (gb >= 1000)
        return QObject::tr("%1 ТБ").arg(gb / 1024, 0, 'f', 2);
    if (gb >= 10)
        return QObject::tr("%1 ГБ").arg(gb, 0, 'f', 0);
    return QObject::tr("%1 ГБ").arg(gb, 0, 'f', 1);
}

QString volState(const QJsonObject &v)
{
    const QString s = v["state"].toString();
    if (s == "ok")
        return QObject::tr("работает");
    if (s == "disabled")
        return QObject::tr("выключен");
    if (s == "missing")
        return QObject::tr("НЕ ПОДКЛЮЧЁН");
    if (s == "readonly")
        return QObject::tr("только чтение");
    return QObject::tr("ОШИБКА: %1").arg(v["error"].toString());
}
} // namespace

void SettingsDialog::showRecordingTab()
{
    if (tabs_ && recordingTab_ >= 0)
        tabs_->setCurrentIndex(recordingTab_);
}

QWidget *SettingsDialog::buildRecording()
{
    const bool remote = store_->remote()!=nullptr;
    RecServer *rs = remote ? nullptr : RecServer::instance();
    if (!remote) recTasks_ = rs && !rs->config().isEmpty() ? rs->tasks() : store_->recordTasks();
    auto *w = new QWidget;
    auto *l = new QVBoxLayout(w);
    auto *hint = new QLabel(tr("Записывает служба записи (сервер видеозаписи) — отдельная программа без окна, которая "
                               "работает с включения компьютера, даже когда DNO.CAM Viewer закрыт или никто не вошёл в "
                               "систему. Постоянно или по движению, на один или несколько дисков; когда место кончается — "
                               "самые старые записи удаляются (перезапись по кругу). Смотреть — «Архив» → «Сервер записи»."));
    hint->setWordWrap(true);
    hint->setObjectName("Hint");
    l->addWidget(hint);

    // ---- Служба ----
    auto *srow = new QHBoxLayout;
    srvState_ = new QLabel;
    srvState_->setTextFormat(Qt::PlainText);
    srow->addWidget(srvState_, 1);
    srvInstall_ = new QPushButton;
    srow->addWidget(srvInstall_);
    auto *pass = new QPushButton(Theme::icon("lock"), tr("Пароль службы…"));
    pass->setToolTip(tr("Пароль, по которому программа подключается к службе. Программа создаёт его сама; "
                        "ввести нужно, только если служба настроена из другой учётной записи Windows / Linux."));
    srow->addWidget(pass);
    srvInstall_->setVisible(!remote);
    pass->setEnabled(!remote);
    l->addLayout(srow);
    connect(srvInstall_, &QPushButton::clicked, this, [this] {
        QString err;
        const int st = RecServer::serviceState();
        const bool ok = st < 0 ? RecServer::installService(this, &err) : RecServer::startService(this, &err);
        if (!ok && err != tr("Отменено"))
            QMessageBox::warning(this, tr("Служба записи"), err);
        if (RecServer::instance())
            QTimer::singleShot(1500, RecServer::instance(), &RecServer::refresh);
        QTimer::singleShot(2000, this, &SettingsDialog::refreshServer);
    });
    connect(pass, &QPushButton::clicked, this, [this] {
        RecServer *rs = RecServer::instance();
        if (!rs)
            return;
        bool ok = false;
        if (rs->state() == RecServer::State::Online) {
            const QString p = QInputDialog::getText(this, tr("Пароль службы записи"),
                                                    tr("Новый пароль службы (не короче 8 символов):"), QLineEdit::Password,
                                                    QString(), &ok);
            if (!ok || p.isEmpty())
                return;
            rs->changePassword(p, [self = QPointer<SettingsDialog>(this)](const QString &e) {
                if (!e.isEmpty())
                    QMessageBox::warning(self, tr("Служба записи"), e); // окно могло закрыться — тогда без родителя
            });
        } else {
            const QString p = QInputDialog::getText(this, tr("Пароль службы записи"),
                                                    tr("Пароль службы записи этого компьютера:"), QLineEdit::Password,
                                                    QString(), &ok);
            if (ok && !p.isEmpty())
                rs->setPassword(p);
        }
    });

    // ---- Диски ----
    auto *vt = new QLabel(tr("Диски записи"));
    {
        QFont f = vt->font();
        f.setBold(true);
        vt->setFont(f);
    }
    l->addWidget(vt);
    volTable_ = new QTableWidget(0, VCount);
    volTable_->setHorizontalHeaderLabels({tr("Папка"), tr("Состояние"), tr("Объём"), tr("Свободно"), tr("Записи"),
                                          tr("Запас"), tr("SMART")});
    volTable_->verticalHeader()->setVisible(false);
    volTable_->verticalHeader()->setDefaultSectionSize(28);
    volTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    volTable_->setSelectionMode(QAbstractItemView::SingleSelection);
    volTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    volTable_->horizontalHeader()->setStretchLastSection(true);
    volTable_->setColumnWidth(VPath, 230);
    volTable_->setColumnWidth(VState, 130);
    volTable_->setColumnWidth(VSize, 75);
    volTable_->setColumnWidth(VFree, 75);
    volTable_->setColumnWidth(VRec, 75);
    volTable_->setColumnWidth(VReserve, 65);
    volTable_->setMaximumHeight(150);
    l->addWidget(volTable_);
    auto *vrow = new QHBoxLayout;
    auto *vadd = new QPushButton(Theme::icon("add"), tr("Добавить диск…"));
    auto *vres = new QPushButton(Theme::icon("edit"), tr("Запас места…"));
    auto *vdel = new QPushButton(Theme::icon("trash"), tr("Убрать из пула"));
    vrow->addWidget(vadd);
    vrow->addWidget(vres);
    vrow->addWidget(vdel);
    for (auto *button : {vadd,vres,vdel}) button->setEnabled(!remote);
    vrow->addStretch();
    l->addLayout(vrow);
    volInfo_ = new QLabel;
    volInfo_->setObjectName("Hint");
    volInfo_->setWordWrap(true);
    volInfo_->setTextFormat(Qt::PlainText);
    l->addWidget(volInfo_);
    connect(vadd, &QPushButton::clicked, this, &SettingsDialog::addVolume);
    connect(vres, &QPushButton::clicked, this, &SettingsDialog::editReserve);
    connect(vdel, &QPushButton::clicked, this, &SettingsDialog::removeVolume);

    // ---- Задания ----
    auto *tt = new QLabel(tr("Задания записи"));
    {
        QFont f = tt->font();
        f.setBold(true);
        tt->setFont(f);
    }
    l->addWidget(tt);
    recTable_ = new QTableWidget(0, RCount);
    recTable_->setHorizontalHeaderLabels({tr("Вкл."), tr("Название"), tr("Камеры"), tr("Режим"), tr("Дни"), tr("Время"),
                                          tr("Сжатие"), tr("Хранить")});
    recTable_->verticalHeader()->setVisible(false);
    recTable_->verticalHeader()->setDefaultSectionSize(30);
    recTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    recTable_->setSelectionMode(QAbstractItemView::SingleSelection);
    recTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    recTable_->horizontalHeader()->setStretchLastSection(true);
    recTable_->setColumnWidth(ROn, 45);
    recTable_->setColumnWidth(RName, 150);
    recTable_->setColumnWidth(RCams, 60);
    recTable_->setColumnWidth(RMode, 170);
    recTable_->setColumnWidth(RDays, 120);
    recTable_->setColumnWidth(RTime, 100);
    recTable_->setColumnWidth(RQuality, 130);
    connect(recTable_, &QTableWidget::cellDoubleClicked, this, [this](int r, int c) {
        if (c != ROn)
            editRecTask(r);
    });
    connect(recTable_, &QTableWidget::itemChanged, this, [this](QTableWidgetItem *it) {
        if (it->column() == ROn && it->row() < recTasks_.size()) {
            recTasks_[it->row()].enabled = it->checkState() == Qt::Checked;
            recDirty_ = true;
        }
    });
    l->addWidget(recTable_, 1);

    auto *row = new QHBoxLayout;
    auto *add = new QPushButton(Theme::icon("add"), tr("Добавить…"));
    auto *edit = new QPushButton(Theme::icon("edit"), tr("Изменить…"));
    auto *del = new QPushButton(Theme::icon("trash"), tr("Удалить"));
    row->addWidget(add);
    row->addWidget(edit);
    row->addWidget(del);
    row->addStretch();
    l->addLayout(row);
    connect(add, &QPushButton::clicked, this, [this] { editRecTask(-1); });
    connect(edit, &QPushButton::clicked, this, [this] {
        if (recTable_->currentRow() >= 0)
            editRecTask(recTable_->currentRow());
    });
    connect(del, &QPushButton::clicked, this, [this] {
        const int r = recTable_->currentRow();
        if (r < 0 || r >= recTasks_.size())
            return;
        if (QMessageBox::question(this, tr("Задания записи"),
                                  tr("Удалить задание «%1»? Уже записанное останется на дисках (до перезаписи по кругу).")
                                      .arg(recTasks_[r].name)) != QMessageBox::Yes)
            return;
        recTasks_.removeAt(r);
        recDirty_ = true;
        refreshRecTasks();
    });

    recStatus_ = new QLabel;
    recStatus_->setObjectName("Hint");
    recStatus_->setWordWrap(true);
    recStatus_->setTextFormat(Qt::PlainText);
    l->addWidget(recStatus_);
    auto *note = new QLabel(remote ? tr("Задания сохраняются на сервере. Диски доступны для просмотра.")
                                   : tr("Задания передаются службе после «Сохранить»; диски — сразу."));
    note->setObjectName("Hint");
    l->addWidget(note);
    refreshRecTasks();
    if (remote) return w;
    setRecordStatus({}, {});
    if (rs) {
        connect(rs, &RecServer::changed, this, &SettingsDialog::refreshServer);
        connect(rs, &RecServer::configChanged, this, [this] {
            RecServer *rs = RecServer::instance();
            if (rs && !recDirty_ && !rs->config().isEmpty()) {
                recTasks_ = rs->tasks();
                refreshRecTasks();
            }
            refreshServer();
        });
        rs->refresh();
    }
    refreshServer();
    return w;
}

void SettingsDialog::fillVolumeTable(const QJsonArray &vols,bool defaultOnly)
{
    volTable_->setRowCount(vols.size());
    for (int r = 0; r < vols.size(); ++r) {
        const QJsonObject v = vols[r].toObject();
        auto set = [&](int c, const QString &t, const QString &tip = QString()) {
            auto *it = new QTableWidgetItem(t);
            if (!tip.isEmpty())
                it->setToolTip(tip);
            volTable_->setItem(r, c, it);
        };
        const QString path = v["path"].toString();
        set(VPath, defaultOnly ? tr("%1 (по умолчанию)").arg(path) : path, path);
        set(VState, volState(v), v["error"].toString());
        if (v["state"].toString() != "ok")
            volTable_->item(r, VState)->setForeground(QColor(Theme::kDanger));
        set(VSize, sizeText(v["total"].toDouble()));
        set(VFree, v["total"].toDouble()>0 && v["free"].toDouble(-1)==0 ? tr("0 ГБ") : sizeText(v["free"].toDouble()));
        set(VRec, sizeText(v["records"].toDouble()),
            v["oldest"].toString().isEmpty() ? QString() : tr("Самая старая запись: %1").arg(v["oldest"].toString()));
        set(VReserve, tr("%1 ГБ").arg(v["reserveGb"].toDouble(), 0, 'f', 0));
        set(VSmart, v["smart"].toInt() == 1 ? tr("ОТКАЗ!") : v["smart"].toInt(-1) == 0 ? tr("норма") : tr("нет данных"),
            v["smartText"].toString());
        if (v["smart"].toInt() == 1)
            volTable_->item(r, VSmart)->setForeground(QColor(Theme::kDanger));
    }
}

void SettingsDialog::refreshServer()
{
    RecServer *rs = RecServer::instance();
    if (!srvState_ || !rs)
        return;
    const int svc = RecServer::serviceState();
    const QJsonObject st = rs->status();
    setRecordStatus(rs->activeNames(), rs->problems());
    QString text = tr("Служба записи: %1").arg(rs->stateText());
    if (rs->state() == RecServer::State::Online)
        text += tr(" · версия %1 · данные: %2").arg(st["version"].toString(), st["dataDir"].toString());
    srvState_->setText(text);
    srvInstall_->setVisible(svc != 1);
    srvInstall_->setText(svc < 0 ? tr("Установить службу…") : tr("Запустить службу…"));
    srvInstall_->setIcon(Theme::icon(svc < 0 ? "add" : "play"));

    // Диски: состояние — из status, список — из config (пуст — папка по умолчанию)
    const QJsonArray vols = st["volumes"].toArray();
    const bool defaultOnly = rs->config()["volumes"].toArray().isEmpty();
    fillVolumeTable(vols,defaultOnly);
    QString info;
    const double perDay = st["bytesPerDay"].toDouble();
    const double days = st["daysCapacity"].toDouble();
    if (perDay > 0)
        info = tr("Пишется примерно %1 в сутки; места хватает примерно на %2 суток архива.")
                   .arg(sizeText(perDay))
                   .arg(days >= 10 ? QString::number(qRound(days)) : QString::number(days, 'f', 1));
    if (defaultOnly && rs->state() == RecServer::State::Online)
        info += (info.isEmpty() ? QString() : QString(" ")) +
                tr("Диски не выбраны — запись идёт в папку по умолчанию на системном диске. Добавьте диск для записи.");
    volInfo_->setText(info);
}

QJsonArray SettingsDialog::currentVolumes() const
{
    RecServer *rs = RecServer::instance();
    return rs ? rs->config()["volumes"].toArray() : QJsonArray();
}

void SettingsDialog::addVolume()
{
    RecServer *rs = RecServer::instance();
    if (!rs || rs->state() != RecServer::State::Online) {
        QMessageBox::warning(this, tr("Диски записи"), tr("Служба записи не подключена."));
        return;
    }
    const QString dir = QFileDialog::getExistingDirectory(this, tr("Папка или корень диска для записи"));
    if (dir.isEmpty())
        return;
    const QString native = QDir::toNativeSeparators(dir);
#ifdef Q_OS_WIN
    const std::wstring root = native.left(3).toStdWString();
    if (native.startsWith("\\\\") || GetDriveTypeW(root.c_str()) == DRIVE_REMOTE) {
        QMessageBox::warning(this, tr("Диски записи"),
                             tr("Служба записи работает от имени системы и не видит сетевые диски и папки. "
                                "Выберите локальный диск."));
        return;
    }
#endif
    QJsonArray vols = currentVolumes();
    if (vols.isEmpty()) // папку по умолчанию оставить в пуле: в ней уже могут быть записи (убрать можно отдельно)
        vols.append(QJsonObject{{"path", QDir::fromNativeSeparators(rs->config()["defaultRecords"].toString())},
                                {"enabled", true}, {"reserveGb", 10}});
    for (const auto &v : vols)
        if (QDir::cleanPath(v.toObject()["path"].toString()).compare(QDir::cleanPath(dir), Qt::CaseInsensitive) == 0)
            return;
    vols.append(QJsonObject{{"path", dir}, {"enabled", true}, {"reserveGb", 10}});
    rs->saveVolumes(vols, [self = QPointer<SettingsDialog>(this)](const QString &e) {
        if (!e.isEmpty())
            QMessageBox::warning(self, tr("Диски записи"), e); // окно могло закрыться — тогда без родителя
    });
}

void SettingsDialog::editReserve()
{
    RecServer *rs = RecServer::instance();
    const int r = volTable_ ? volTable_->currentRow() : -1;
    QJsonArray vols = currentVolumes();
    if (!rs || r < 0)
        return;
    if (vols.isEmpty()) // правка папки по умолчанию — сделать её явной
        vols.append(QJsonObject{{"path", QDir::fromNativeSeparators(rs->config()["defaultRecords"].toString())},
                                {"enabled", true}, {"reserveGb", 10}});
    if (r >= vols.size())
        return;
    QJsonObject v = vols[r].toObject();
    bool ok = false;
    const int gb = QInputDialog::getInt(this, tr("Запас места"),
                                        tr("Оставлять свободным на диске, ГБ.\nМеньше — служба удаляет самые старые записи "
                                           "на этом диске:"),
                                        v["reserveGb"].toInt(10), 1, 100000, 1, &ok);
    if (!ok)
        return;
    v["reserveGb"] = gb;
    vols[r] = v;
    rs->saveVolumes(vols, [self = QPointer<SettingsDialog>(this)](const QString &e) {
        if (!e.isEmpty())
            QMessageBox::warning(self, tr("Диски записи"), e); // окно могло закрыться — тогда без родителя
    });
}

void SettingsDialog::removeVolume()
{
    RecServer *rs = RecServer::instance();
    const int r = volTable_ ? volTable_->currentRow() : -1;
    QJsonArray vols = currentVolumes();
    if (!rs || r < 0 || r >= vols.size())
        return;
    const QString path = QDir::toNativeSeparators(vols[r].toObject()["path"].toString());
    if (QMessageBox::question(this, tr("Диски записи"),
                              tr("Убрать %1 из пула записи?\n\nФайлы на диске не удаляются, но в архиве службы их "
                                 "видно не будет, пока диск снова не добавят.")
                                  .arg(path)) != QMessageBox::Yes)
        return;
    vols.removeAt(r);
    rs->saveVolumes(vols, [self = QPointer<SettingsDialog>(this)](const QString &e) {
        if (!e.isEmpty())
            QMessageBox::warning(self, tr("Диски записи"), e); // окно могло закрыться — тогда без родителя
    });
}

void SettingsDialog::refreshRecTasks()
{
    QSignalBlocker block(recTable_);
    recTable_->setRowCount(recTasks_.size());
    for (int r = 0; r < recTasks_.size(); ++r) {
        const RecordTask &t = recTasks_[r];
        auto *on = new QTableWidgetItem;
        on->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsUserCheckable);
        on->setCheckState(t.enabled ? Qt::Checked : Qt::Unchecked);
        recTable_->setItem(r, ROn, on);
        recTable_->setItem(r, RName, new QTableWidgetItem(t.name));
        QStringList names;
        for (const auto &c : t.cameras) {
            CameraInfo cam;
            names << (store_->channel(c, &cam) ? cam.name : tr("(камера удалена)"));
        }
        auto *cams = new QTableWidgetItem(QString::number(t.cameras.size()));
        cams->setToolTip(names.join(QChar('\n')));
        recTable_->setItem(r, RCams, cams);
        QString mode = RecordTaskDialog::modeText(t);
        if (t.motionMode())
            mode += tr(" (−%1/+%2 с)").arg(t.preSec).arg(t.postSec);
        recTable_->setItem(r, RMode, new QTableWidgetItem(mode));
        recTable_->setItem(r, RDays, new QTableWidgetItem(RecordTaskDialog::daysText(t.days)));
        recTable_->setItem(r, RTime, new QTableWidgetItem(RecordTaskDialog::timeText(t)));
        recTable_->setItem(r, RQuality, new QTableWidgetItem(RecordTaskDialog::qualityText(t.quality) +
                                                             (t.mainStream ? QString() : tr(", доп. поток"))));
        recTable_->setItem(r, RKeep, new QTableWidgetItem(RecordTaskDialog::keepText(t.keepDays)));
    }
}

void SettingsDialog::editRecTask(int row)
{
    RecordTask t;
    if (row >= 0 && row < recTasks_.size()) {
        t = recTasks_[row];
    } else {
        t.id = QUuid::createUuid().toString(QUuid::WithoutBraces).left(13);
        t.segmentMin = 15;
        row = -1;
    }
    RecordTaskDialog d(store_, t, this);
    if (d.exec() != QDialog::Accepted)
        return;
    if (row < 0) {
        recTasks_.push_back(d.task());
        row = recTasks_.size() - 1;
    } else {
        recTasks_[row] = d.task();
    }
    recDirty_ = true;
    refreshRecTasks();
    recTable_->selectRow(row);
}

void SettingsDialog::setRecordStatus(const QStringList &active, const QStringList &problems)
{
    if (!recStatus_)
        return;
    QString text = active.isEmpty() ? tr("Сейчас ничего не пишется.")
                                    : tr("Сейчас пишется камер: %1 — %2").arg(active.size()).arg(active.join(", "));
    if (!problems.isEmpty())
        text += QChar('\n') + tr("Проблемы: %1").arg(problems.join("; "));
    recStatus_->setText(text);
}

// ---------------- Сервер ----------------

QWidget *SettingsDialog::buildWeb()
{
    auto *w = new QWidget;
    const auto remote = store_->remote();
    auto *l = new QVBoxLayout(w);
    auto *hint = new QLabel(tr("Для подключения с другого компьютера включите сервер DNO.CAM и HTTPS. "
                               "На рабочем месте установите «Клиент» и выберите «Подключиться к серверу DNO.CAM». "
                               "Клиент показывает архив службы записи. Для входа из программы и браузера используйте "
                               "учётные записи на вкладке «Пользователи и доступ»."));
    hint->setWordWrap(true);
    hint->setObjectName("Hint");
    l->addWidget(hint);
    auto *f = new QFormLayout;
    f->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
    webOn_ = new QCheckBox(tr("Включить сервер DNO.CAM для клиентов и браузера"));
    webOn_->setChecked(remote || WebServer::enabledSetting());
    f->addRow(QString(), webOn_);
    webPort_ = new QSpinBox;
    webPort_->setRange(1024, 65535);
    webPort_->setValue(remote ? remote->address.port(8088) : WebServer::portSetting());
    f->addRow(tr("Порт:"), webPort_);
    webHttps_ = new QCheckBox(tr("HTTPS — шифровать соединение (рекомендуется)"));
    webHttps_->setChecked(remote || TlsServer::httpsSetting());
    f->addRow(QString(), webHttps_);
    webPfx_ = new QLineEdit(remote ? QString() : QDir::toNativeSeparators(TlsServer::pfxSetting()));
    webPfx_->setPlaceholderText(tr("не указан — самоподписанный, создаётся автоматически"));
    auto *pfxRow = new QHBoxLayout;
    pfxRow->setContentsMargins(0, 0, 0, 0);
    pfxRow->addWidget(webPfx_, 1);
    auto *pfxBrowse = new QToolButton;
    pfxBrowse->setIcon(Theme::icon("folder"));
    pfxBrowse->setToolTip(tr("Выбрать файл сертификата (.pfx / .p12)"));
    pfxRow->addWidget(pfxBrowse);
    f->addRow(tr("Свой сертификат:"), pfxRow);
    webPfxPass_ = new QLineEdit;
    webPfxPass_->setEchoMode(QLineEdit::Password);
    webPfxPass_->setPlaceholderText(remote || TlsServer::pfxPasswordSetting().isEmpty() ? tr("пароль файла PFX") : tr("сохранён (введите, чтобы заменить)"));
    f->addRow(tr("Пароль PFX:"), webPfxPass_);
    l->addLayout(f);
    webCert_ = new QLabel;
    webCert_->setTextFormat(Qt::PlainText);
    webCert_->setWordWrap(true);
    webCert_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    webCert_->setObjectName("Hint");
    l->addWidget(webCert_);
    connect(pfxBrowse, &QToolButton::clicked, this, [this] {
        const QString f = QFileDialog::getOpenFileName(this, tr("Сертификат HTTPS"), QString(), tr("Сертификат PFX (*.pfx *.p12)"));
        if (!f.isEmpty())
            webPfx_->setText(QDir::toNativeSeparators(f));
    });
    connect(webHttps_, &QCheckBox::toggled, this, [this] { updateWebHint(); });
    webState_ = new QLabel;
    webState_->setTextFormat(Qt::PlainText);
    l->addWidget(webState_);
    webUrls_ = new QLabel;
    webUrls_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    webUrls_->setWordWrap(true);
    l->addWidget(webUrls_);
    auto *sec = new QLabel(tr("HTTPS шифрует пароли и видео. Самоподписанный сертификат браузер при первом входе "
                              "покажет как «небезопасный» — это нормально: сверьте отпечаток SHA-256 выше и продолжите "
                              "(Chrome: «Дополнительные» → «Перейти на сайт»; iPhone: «Подробнее» → «посетить этот веб-сайт»). "
                              "Без предупреждения — свой сертификат на доменное имя (например, Let's Encrypt через win-acme, "
                              "файл .pfx). Для доступа из интернета пробросьте этот порт на роутере или используйте VPN. "
                              "Пять неверных паролей подряд блокируют вход с этого адреса на 5 минут.\n\nПри первом запуске Windows может спросить "
                              "разрешение для программы в брандмауэре — разрешите доступ в частных сетях."));
    sec->setWordWrap(true);
    sec->setObjectName("Hint");
    l->addWidget(sec);
    l->addStretch();
    if (remote) {
        for (QWidget *field : std::initializer_list<QWidget *>{webOn_,webPort_,webHttps_,webPfx_,webPfxPass_,pfxBrowse})
            field->setEnabled(false);
        hint->setText(tr("Параметры главного сервера доступны для просмотра."));
        webPfx_->setPlaceholderText(tr("Настраивается на сервере"));
        webPfxPass_->setPlaceholderText(tr("Настраивается на сервере"));
        webCert_->setText(tr("Отпечаток SHA-256: %1").arg(QString::fromLatin1(remote->fingerprint)));
        webState_->setText(tr("Сервер работает"));
        webUrls_->setText(remote->address.toString());
        return w;
    }
    connect(webOn_, &QCheckBox::toggled, this, [this] { updateWebHint(); });
    connect(webPort_, QOverload<int>::of(&QSpinBox::valueChanged), this, [this] { updateWebHint(); });
    updateWebHint();
    return w;
}

void SettingsDialog::updateWebHint()
{
    if (!webUrls_)
        return;
    const QStringList urls = WebServer::localUrls(quint16(webPort_->value()));
    QStringList shown;
    for (QString u : urls)
        shown << (webHttps_->isChecked() ? u.replace("http://", "https://") : u.replace("https://", "http://"));
    webUrls_->setText(webOn_->isChecked() ? tr("Адреса в локальной сети:\n%1").arg(shown.join("\n")) : QString());
    webPort_->setEnabled(webOn_->isChecked());
    webHttps_->setEnabled(webOn_->isChecked());
    webPfx_->setEnabled(webOn_->isChecked() && webHttps_->isChecked());
    webPfxPass_->setEnabled(webOn_->isChecked() && webHttps_->isChecked());
    updateCertInfo();
}

void SettingsDialog::updateCertInfo()
{
    if (!webCert_)
        return;
    if (!webOn_->isChecked() || !webHttps_->isChecked()) {
        webCert_->clear();
        return;
    }
    // Показываем сертификат, который сейчас в работе (по сохранённым настройкам)
    const TlsServer::CertInfo c = TlsServer::certificate();
    if (!c.ok) {
        webCert_->setText(tr("Сертификат: %1").arg(c.error.isEmpty() ? tr("не готов") : c.error));
        return;
    }
    webCert_->setText(tr("Сертификат: %1 (%2), действует до %3\nОтпечаток SHA-256: %4")
                          .arg(c.subject, c.selfSigned ? tr("самоподписанный") : tr("свой"), c.validTo, c.sha256));
}

void SettingsDialog::setWebStatus(bool running, quint16 port)
{
    if (webState_)
        webState_->setText(running ? tr("Сейчас: работает на порту %1").arg(port) : tr("Сейчас: выключен"));
}

// ---------------- Мониторы ----------------

namespace {
enum MonCol { MNum, MName, MUse, MView, MCount };
enum MonUse { UseNone = 0, UseMain = 1, UseExtra = 2 };

QString screenText(QScreen *s)
{
    const QSize px = s->size() * s->devicePixelRatio();
    QString name = (s->manufacturer() + " " + s->model()).trimmed();
    if (name.isEmpty())
        name = s->name();
    return QString("%1 · %2×%3").arg(name).arg(px.width()).arg(px.height());
}
} // namespace

void SettingsDialog::showMonitorsTab()
{
    if (tabs_ && monitorsTab_ >= 0)
        tabs_->setCurrentIndex(monitorsTab_);
}

QWidget *SettingsDialog::buildMonitors()
{
    auto *w = new QWidget;
    auto *l = new QVBoxLayout(w);
    auto *hint = new QLabel(tr("Программа сама находит подключённые мониторы. Для каждого выберите, что на нём показывать: "
                               "главное окно или доп. экран, и какой вид (раскладка с камерами). Доп. экраны "
                               "открываются при запуске программы и при подключении монитора. Один вид — только на одном мониторе."));
    hint->setWordWrap(true);
    hint->setObjectName("Hint");
    l->addWidget(hint);

    const auto screens = QGuiApplication::screens();
    monTable_ = new QTableWidget(screens.size(), MCount);
    monTable_->setHorizontalHeaderLabels({tr("№"), tr("Монитор"), tr("Что показывать"), tr("Вид")});
    monTable_->verticalHeader()->setVisible(false);
    monTable_->verticalHeader()->setDefaultSectionSize(34);
    monTable_->setSelectionMode(QAbstractItemView::NoSelection);
    monTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    monTable_->horizontalHeader()->setStretchLastSection(true);
    monTable_->setColumnWidth(MNum, 40);
    monTable_->setColumnWidth(MName, 300);
    monTable_->setColumnWidth(MUse, 170);

    // Где сейчас главное окно
    QString mainName = store_->mainScreen();
    if (QWidget *top = parentWidget() ? parentWidget()->window() : nullptr)
        if (top->windowHandle() && top->windowHandle()->screen())
            mainName = top->windowHandle()->screen()->name();
    bool mainFound = false;
    for (QScreen *s : screens)
        mainFound |= s->name() == mainName;
    if (!mainFound && !screens.isEmpty())
        mainName = QGuiApplication::primaryScreen()->name();

    for (int r = 0; r < screens.size(); ++r) {
        QScreen *s = screens[r];
        auto *num = new QTableWidgetItem(QString::number(r + 1));
        num->setTextAlignment(Qt::AlignCenter);
        monTable_->setItem(r, MNum, num);
        auto *name = new QTableWidgetItem(screenText(s) + (s == QGuiApplication::primaryScreen() ? tr("  (основной)") : QString()));
        name->setData(Qt::UserRole, s->name());
        name->setToolTip(s->name());
        monTable_->setItem(r, MName, name);

        const DeviceStore::MonitorCfg *cfg = store_->monitor(s->name());
        auto *use = new QComboBox;
        use->addItem(tr("Не использовать"), UseNone);
        use->addItem(tr("Главное окно"), UseMain);
        use->addItem(tr("Доп. экран"), UseExtra);
        const int u = s->name() == mainName ? UseMain : (cfg && cfg->autoOpen ? UseExtra : UseNone);
        use->setCurrentIndex(use->findData(u));
        monTable_->setCellWidget(r, MUse, use);

        auto *view = new QComboBox;
        for (const auto &v : store_->views())
            view->addItem(v.name, v.id);
        const QString vid = u == UseMain ? store_->currentViewId() : (cfg ? cfg->viewId : QString());
        view->setCurrentIndex(std::max(0, view->findData(vid)));
        if (vid.isEmpty() && u != UseMain)
            view->setCurrentIndex(-1);
        view->setEnabled(u != UseNone);
        monTable_->setCellWidget(r, MView, view);

        connect(use, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this, r, use, view] {
            const int sel = use->currentData().toInt();
            view->setEnabled(sel != UseNone);
            if (sel == UseMain) // главное окно — только одно
                for (int o = 0; o < monTable_->rowCount(); ++o)
                    if (o != r)
                        if (auto *ou = qobject_cast<QComboBox *>(monTable_->cellWidget(o, MUse)))
                            if (ou->currentData().toInt() == UseMain)
                                ou->setCurrentIndex(ou->findData(UseExtra));
        });
    }
    l->addWidget(monTable_, 1);
    auto *count = new QLabel(tr("Подключено мониторов: %1").arg(screens.size()));
    count->setObjectName("Hint");
    l->addWidget(count);
    return w;
}

bool SettingsDialog::collectMonitors(QVector<DeviceStore::MonitorCfg> &list, QString &screenName, QString &viewId)
{
    if (!monTable_)
        return true;
    QString mainScreen, mainView;
    QSet<QString> used;
    auto upsert = [&list](const DeviceStore::MonitorCfg &m) {
        for (auto &x : list)
            if (x.screen == m.screen) {
                x = m;
                return;
            }
        list.push_back(m);
    };
    for (int r = 0; r < monTable_->rowCount(); ++r) {
        const QString screen = monTable_->item(r, MName)->data(Qt::UserRole).toString();
        const QString title = monTable_->item(r, MName)->text();
        const int u = qobject_cast<QComboBox *>(monTable_->cellWidget(r, MUse))->currentData().toInt();
        auto *vc = qobject_cast<QComboBox *>(monTable_->cellWidget(r, MView));
        const QString vid = vc->currentData().toString();
        if (u != UseNone) {
            if (vid.isEmpty()) {
                QMessageBox::warning(this, tr("Мониторы"), tr("Монитор %1: выберите вид.").arg(r + 1));
                return false;
            }
            if (used.contains(vid)) {
                QMessageBox::warning(this, tr("Мониторы"),
                                     tr("Вид «%1» выбран для нескольких мониторов. Один вид — только на одном мониторе.")
                                         .arg(vc->currentText()));
                return false;
            }
            used.insert(vid);
        }
        if (u == UseMain) {
            mainScreen = screen;
            mainView = vid;
        }
        const DeviceStore::MonitorCfg *old = nullptr;
        for (const auto &x : list)
            if (x.screen == screen)
                old = &x;
        DeviceStore::MonitorCfg m;
        m.screen = screen;
        m.title = title;
        m.viewId = u == UseExtra ? vid : (old ? old->viewId : QString());
        m.autoOpen = u == UseExtra;
        upsert(m);
    }
    if (!mainScreen.isEmpty())
        screenName = mainScreen;
    if (!mainView.isEmpty() && mainView != store_->currentViewId())
        viewId = mainView;
    return true;
}

// ---------------- Информация о программе ----------------

QWidget *SettingsDialog::buildAbout()
{
    auto *w = new QWidget;
    auto *l = new QVBoxLayout(w);
    l->setContentsMargins(16, 16, 16, 12);
    l->setSpacing(10);

    // Шапка: значок программы, название, версия, разработчик и сайт, логотип разработчика DNO-iT
    const bool dark = w->palette().color(QPalette::Window).lightness() < 128;
    const QString muted = dark ? "#aab6c3" : "#4e5964";
    const QString accent = dark ? "#2196f3" : "#168d9c";
    auto *head = new QHBoxLayout;
    head->setSpacing(16);
    auto *logo = new QLabel;
    logo->setPixmap(QIcon(":/app_icon_512.png").pixmap(60, 60));
    head->addWidget(logo, 0, Qt::AlignTop);
    auto *title = new QLabel(QString("<div style='font-size:17pt'><b><span>DNO.CAM Viewer</span></b></div>"
                                     "<div style='color:%1'><b>%2 %3</b></div>"
                                     "<div style='margin-top:8px'>%4 <b>DNO-iT</b></div>"
                                     "<div><a style='color:%1' href='https://dno-it.ru'>https://dno-it.ru</a></div>")
                                 .arg(accent, tr("Версия"), QCoreApplication::applicationVersion(), tr("Разработчик:")));
    title->setTextFormat(Qt::RichText);
    title->setOpenExternalLinks(true);
    title->setTextInteractionFlags(Qt::TextBrowserInteraction);
    head->addWidget(title, 1);
    auto *brand = new QLabel;
    brand->setPixmap(QPixmap(dark ? ":/dno_logo.png" : ":/dno_logo_black.png").scaledToHeight(76, Qt::SmoothTransformation));
    brand->setToolTip("DNO-iT");
    head->addWidget(brand, 0, Qt::AlignTop);
    l->addLayout(head);
    auto *divider = new QFrame;
    divider->setFrameShape(QFrame::HLine);
    divider->setFrameShadow(QFrame::Plain);
    l->addWidget(divider);

    auto ffver = [](unsigned v) { return QString("%1.%2.%3").arg(v >> 16).arg((v >> 8) & 0xff).arg(v & 0xff); };
    const QString row = "<tr><td style='color:" + muted + "; padding:3px 14px 3px 0; white-space:nowrap' valign='top'>%1</td>"
                        "<td style='padding:3px 0'>%2</td></tr>";
    QString html = "<table cellspacing='0'>";
    auto add = [&](const QString &k, const QString &v) { html += row.arg(k, v); };
    add(tr("Назначение"), tr("Просмотр IP-камер и регистраторов в реальном времени, архив с карт памяти и дисков "
                             "регистраторов, экспорт фрагментов, запись и снимки, поиск устройств в сети."));
    add(tr("Язык интерфейса"), tr("русский"));
    add(tr("Платформа"), QString("%1 · %2").arg(QSysInfo::prettyProductName(), QSysInfo::currentCpuArchitecture()).toHtmlEscaped());
    add(tr("Язык разработки"), tr("C++17"));
    add(tr("Библиотеки"),
        tr("Qt %1 (модули Widgets, Network, Multimedia, OpenGL)<br>"
           "FFmpeg %2 — libavformat %3, libavcodec %4, libavutil, libswscale, libswresample")
            .arg(QString::fromLatin1(qVersion()), QString::fromLatin1(av_version_info()), ffver(avformat_version()),
                 ffver(avcodec_version())));
    add(tr("Модули программы"),
        tr("Живой просмотр — сетка до 64 окон и больше, основной и дополнительный поток, звук<br>"
           "Архив — поиск записей, шкала времени, синхронное воспроизведение<br>"
           "Экспорт — MP4/MKV, 4 уровня сжатия, «ножницы»<br>"
           "Ручная запись и снимки<br>"
           "Сканер сети и опрос устройств<br>"
           "Пользователи и роли (Администратор / Оператор), блокировка"));
    add(tr("Протоколы"), tr("RTSP (TCP/UDP), ONVIF, Dahua HTTP API и DHDiscover, Hikvision ISAPI и SADP, HTTP Digest"));
    add(tr("Устройства"), tr("Dahua, Hikvision, XMeye, TVT, Uniview, RVi, TRASSIR, Beward, Polyvision и другие с RTSP/ONVIF"));
    add(tr("Декодирование"), StreamDecoder::hwSummary().toHtmlEscaped());
    add(tr("Кодер экспорта"), ExportJob::encoderSummary().toHtmlEscaped());
    add(tr("Лицензия"), tr("Freeware + restricted Source Available (No Derivatives). Бесплатное использование; сторонние компоненты сохраняют свои лицензии."));
#ifdef Q_OS_LINUX
    add(tr("Кодеки"),tr("1.7.14 — встроенный FFmpeg 6.x, QSV/CUVID/V4L2 при наличии подходящих драйверов; собственных H.264/H.265/AAC декодеров нет. Внешний FFmpeg опционален (DNO_CAM_EXTERNAL_FFMPEG)."));
#else
    add("Codecs","1.7.14; system/hardware decoders or independently supplied runtime. No bundled native H.264 / HEVC / AAC.");
#endif
#ifdef Q_OS_WIN
    add("OpenH264","OpenH264 Video Codec provided by Cisco Systems, Inc. (optional, separate download).");
#endif
    html += "</table>";
    html += QString("<p style='color:%1; margin-top:10px'>© 2026 Alexander (DNO-iT). %2</p>")
                .arg(muted, tr("Все права защищены."));

    auto *info = new QLabel(html);
    info->setTextFormat(Qt::RichText);
    info->setWordWrap(true);
    info->setTextInteractionFlags(Qt::TextBrowserInteraction);
    info->setOpenExternalLinks(true);
    info->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    auto *inner = new QWidget;
    auto *il = new QVBoxLayout(inner);
    il->setContentsMargins(0, 0, 8, 0);
    il->addWidget(info);
    il->addStretch();
    auto *scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidget(inner);
    l->addWidget(scroll, 1);

    auto *site = new QPushButton(Theme::icon("web"), tr("Открыть сайт dno-it.ru"));
    connect(site, &QPushButton::clicked, this, [] { QDesktopServices::openUrl(QUrl("https://dno-it.ru")); });
    auto *bl = new QHBoxLayout;
    bl->addWidget(site);
    auto *licenses = new QPushButton(Theme::icon("info"), tr("Лицензии"));
    connect(licenses, &QPushButton::clicked, this, [this] {
        const QString appDir = QCoreApplication::applicationDirPath();
        QStringList candidates{appDir + "/licenses",
                               appDir + "/../share/licenses/dnocam-viewer",
                               appDir + "/../share/licenses/dnocam-viewer-" + QCoreApplication::applicationVersion(),
                               "/usr/share/licenses/dnocam-viewer",
                               "/usr/share/licenses/dnocam-viewer-" + QCoreApplication::applicationVersion(),
                               "/usr/share/licenses/dnocam-viewer-" + QCoreApplication::applicationVersion()};
        for (const auto &path : candidates) {
            if (QFileInfo(path + "/LICENSE-DNO.CAM-RU.txt").isFile()) {
                if (!QDesktopServices::openUrl(QUrl::fromLocalFile(QDir(path).absolutePath())))
                    QMessageBox::information(this, tr("Лицензии"), QDir::toNativeSeparators(QDir(path).absolutePath()));
                return;
            }
        }
        QMessageBox::information(this, tr("Лицензии"),
                                 tr("Локальная папка лицензий не найдена. Документы включены в официальный дистрибутив программы."));
    });
    bl->addWidget(licenses);
    bl->addStretch();
    l->addLayout(bl);
    return w;
}

// Настройки удалённого регистратора. Не открываем здесь диалог локальной конфигурации.
namespace {
void manageServerDevices(DeviceStore *store,QWidget *parent)
{
    auto server = store->remote();
    auto dialog = new QDialog(parent);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(QObject::tr("Устройства сервера"));
    dialog->resize(580,420);
    auto layout = new QVBoxLayout(dialog);
    auto list = new QListWidget;
    auto status = new QLabel;
    status->setTextFormat(Qt::PlainText);
    status->setWordWrap(true);
    layout->addWidget(list);
    layout->addWidget(status);
    auto actions = new QDialogButtonBox(QDialogButtonBox::Close);
    layout->addWidget(actions);
    auto add = actions->addButton(QObject::tr("Добавить…"),QDialogButtonBox::ActionRole);
    auto change = actions->addButton(QObject::tr("Изменить…"),QDialogButtonBox::ActionRole);
    auto remove = actions->addButton(QObject::tr("Удалить…"),QDialogButtonBox::ActionRole);
    QObject::connect(actions,&QDialogButtonBox::rejected,dialog,&QDialog::reject);
    const QByteArray path = "/api/admin/devices";
    auto request = [=](QJsonObject data) {
        for (auto button : {add,change,remove}) if (button) button->setEnabled(false);
        status->setText(QObject::tr("Обращение к серверу…"));
        server->fetch(dialog,path,[=](RemoteSession::Reply reply) {
            for (auto button : {add,change,remove}) if (button) button->setEnabled(true);
            status->setText(reply.error);
            if (!reply.error.isEmpty()) return;
            list->clear();
            for (auto value : reply.data["devices"].toArray()) {
                auto row = value.toObject();
                auto detail = row["host"].toString();
                auto item = new QListWidgetItem(row["name"].toString()+"  ·  "+detail,list);
                item->setData(Qt::UserRole,row);
            }
        },data.isEmpty() ? QByteArray() : QJsonDocument(data).toJson(QJsonDocument::Compact));
    };
    auto selected = [=] {
        auto item = list->currentItem();
        return item ? item->data(Qt::UserRole).toJsonObject() : QJsonObject{};
    };
    auto edit = [=](bool create) {
        auto row = create ? QJsonObject{} : selected();
        if (!create && row.isEmpty()) return;
        DeviceInfo d;
        d.id = row["id"].toString();
        d.name = row["name"].toString();
        d.host = row["host"].toString();
        d.vendor = row["vendor"].toString(d.vendor);
        d.type = row["type"].toString(d.type);
        d.groupId = row["group"].toString();
        d.user = row["login"].toString(d.user);
        d.port = row["port"].toInt(d.port);
        d.rtspPort = row["rtsp"].toInt(d.rtspPort);
        d.httpPort = row["http"].toInt(d.httpPort);
        d.channels = row["channels"].toInt(d.channels);
        d.tcp = row["tcp"].toBool(true);
        d.trustSelfSigned = row["trust"].toBool();
        DeviceDialog form(store,d,create,dialog);
        if (form.exec()!=QDialog::Accepted) return;
        d = form.device();
        QJsonObject body{{"id",d.id},{"name",d.name},{"host",d.host},{"vendor",d.vendor},{"type",d.type},
            {"group",d.groupId},{"login",d.user},{"port",d.port},{"rtsp",d.rtspPort},{"http",d.httpPort},
            {"channels",d.channels},{"tcp",d.tcp},{"trust",d.trustSelfSigned}};
        if (!d.password.isEmpty()) body["password"]=d.password;
        if (!d.customMain.isEmpty()) body["main"]=d.customMain;
        if (!d.customSub.isEmpty()) body["sub"]=d.customSub;
        request(body);
    };
    QObject::connect(add,&QPushButton::clicked,dialog,[=]{ edit(true); });
    QObject::connect(change,&QPushButton::clicked,dialog,[=]{ edit(false); });
    QObject::connect(remove,&QPushButton::clicked,dialog,[=] {
        const auto row = selected();
        if (row.isEmpty() || QMessageBox::question(dialog,dialog->windowTitle(),
            QObject::tr("Удалить «%1» с сервера?").arg(row["name"].toString()))!=QMessageBox::Yes) return;
        request({{"remove",true},{"id",row["id"]}});
    });
    dialog->open();
    request({});
}
}

void SettingsDialog::loadServerSettings(QDialogButtonBox *buttons)
{
    auto d = this;
    auto store = store_;
    auto server = store->remote();
    auto tabs = tabs_;
    auto status = remoteStatus_;
    auto save = buttons->button(QDialogButtonBox::Save);
    status->setText(tr("Получение настроек сервера…"));
    server->fetch(this,"/api/admin/settings",[=](RemoteSession::Reply reply) {
        if (!reply.error.isEmpty()) {
            status->setText(reply.code == 404 ? tr("Обновите сервер DNO.CAM до версии 1.6.2 или новее.") : reply.error);
            return;
        }
        auto state = reply.data;
        status->clear();
        const auto originalUsers = state["users"].toArray();
        if (state["users"].isArray()) {
            users_.clear();
            for (auto value : originalUsers) {
                const auto row = value.toObject();
                DeviceStore::User u;
                u.name = row["name"].toString();
                u.role = row["role"].toString();
                u.allCams = row["allCams"].toBool();
                u.allArch = row["allArch"].toBool();
                for (auto id : row["cams"].toArray()) u.cams.append(id.toString());
                for (auto id : row["arch"].toArray()) u.arch.append(id.toString());
                users_.append(u);
            }
            tabs->insertTab(tabs->count()-1,buildSecurity(),Theme::icon("lock"),tr("Пользователи и доступ"));
        }
        auto devices = new QPushButton(tr("Управление устройствами сервера…"));
        static_cast<QFormLayout *>(tabs->widget(0)->layout())->addRow(devices);
        connect(devices,&QPushButton::clicked,d,[=] { manageServerDevices(store,d); });
        recTasks_.clear();
        for (auto value : state["tasks"].toArray()) recTasks_.append(RecordTask::fromJson(value.toObject()));
        auto recording = buildRecording();
        recordingTab_ = tabs->insertTab(2,recording,Theme::icon("rec"),tr("Сервер записи"));
        srvState_->setText(state["tasks"].isArray() ? tr("Служба записи работает на сервере")
                                                    : tr("Служба записи недоступна"));
        if (!state["tasks"].isArray()) recording->setEnabled(false);
        auto rows = state["diskStatus"].toArray();
        if (rows.isEmpty()) rows = state["volumes"].toArray();
        const bool defaultOnly = state["volumes"].isArray() && state["volumes"].toArray().isEmpty();
        fillVolumeTable(rows,defaultOnly);
        auto volumes = volTable_;
        auto diskHint = volInfo_;
        auto refreshDisks = [=] {
            if (tabs->currentWidget()!=recording || volumes->property("refreshPending").toBool()) return;
            volumes->setProperty("refreshPending",true);
            server->fetch(volumes,"/api/admin/disks",[=](RemoteSession::Reply reply) {
                volumes->setProperty("refreshPending",false);
                if (reply.code==404) {
                    diskHint->setText(tr("Для обновления свободного места обновите главный сервер."));
                } else if (!reply.error.isEmpty()) {
                    diskHint->setText(tr("Не удалось обновить сведения о дисках. %1").arg(reply.error));
                } else {
                    fillVolumeTable(reply.data["disks"].toArray(),defaultOnly);
                    QStringList active,problems;
                    for (auto item : reply.data["active"].toArray()) active.append(item.toString());
                    for (auto item : reply.data["problems"].toArray()) problems.append(item.toString());
                    setRecordStatus(active,problems);
                    diskHint->clear();
                }
            });
        };
        auto diskTimer = new QTimer(recording);
        diskTimer->setInterval(10000);
        connect(diskTimer,&QTimer::timeout,recording,refreshDisks);
        connect(tabs,&QTabWidget::currentChanged,recording,[=] {
            if (tabs->currentWidget()==recording) {
                refreshDisks();
                diskTimer->start();
            } else diskTimer->stop();
        });
        if (tabs->currentWidget()==recording) {
            refreshDisks();
            diskTimer->start();
        }
        saveServerSettings_ = [=] {
            QJsonObject data{{"revision",state["revision"]},{"operators",QJsonArray{}},
                {"threshold",state["threshold"]},{"autoLock",state["autoLock"]},
                {"stretch",state["stretch"]},{"showInfo",state["showInfo"]}};
            if (state["users"].isArray()) {
                QJsonArray rows;
                for (const auto &u : users_) {
                    QJsonObject row{{"name",u.name},{"role",u.role},{"allCams",u.allCams},{"allArch",u.allArch},
                        {"cams",QJsonArray::fromStringList(u.cams)},{"arch",QJsonArray::fromStringList(u.arch)}};
                    if (remotePasswords_.contains(u.name)) row["password"] = remotePasswords_.value(u.name);
                    rows.append(row);
                }
                if (rows!=originalUsers) data["users"] = rows;
            }
            if (recDirty_) {
                QJsonArray tasks;
                for (const auto &task : recTasks_) tasks.append(task.toJson());
                if (tasks!=state["tasks"].toArray()) data["tasks"] = tasks;
            }
            if (!data.contains("users") && !data.contains("tasks")) return false;
            auto body = QJsonDocument(data).toJson(QJsonDocument::Compact);
            if (body.size() > 65536) {
                status->setText(tr("Слишком много изменений за один раз. Сохраните права по частям."));
                return true;
            }
            save->setEnabled(false);
            buttons->button(QDialogButtonBox::Cancel)->setEnabled(false);
            tabs->setEnabled(false);
            status->setText(tr("Сохранение на сервере…"));
            server->fetch(d,"/api/admin/settings",[=](RemoteSession::Reply r) {
                if (!r.error.isEmpty() || !r.data["ok"].toBool()) {
                    status->setText(r.error.isEmpty() ? tr("Сервер не подтвердил сохранение") : r.error);
                    save->setEnabled(true);
                    buttons->button(QDialogButtonBox::Cancel)->setEnabled(true);
                    tabs->setEnabled(true);
                    return;
                }
                server->settings["autoLock"] = data["autoLock"];
                d->QDialog::accept();
            },body);
            return true;
        };
    });
}
