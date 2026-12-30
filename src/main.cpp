#include "AudioOutput.h"
#include "RemoteViewer.h"
#include "DeviceStore.h"
#include "ConfigBackup.h"
#include "Theme.h"
#include "MainWindow.h"
#include "DevicesPage.h"
#include <QFileInfo>
#include "DocShots.h"
#include "Autostart.h"
#include "Auth.h"
#include "StreamManager.h"
#include "StreamLog.h"
#include "XiaomiBridge.h"

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/log.h>
}

#include <QApplication>
#include <QDir>
#include <QIcon>
#include <QLibraryInfo>
#include <QLocale>
#include <QMessageBox>
#include <QProcess>
#include <QLockFile>
#include <QLocalServer>
#include <QLocalSocket>
#include <QStandardPaths>
#include "CodecPreview.h"
#include <QCryptographicHash>
#include <QDir>
#include <QTimer>
#include <QThread>
#include <QSettings>
#include <QTranslator>
#include <QSurfaceFormat>

namespace {
int finishMode(int result)
{
    if (result!=RemoteViewer::ModeChanged) return result;
    if (QProcess::startDetached(QCoreApplication::applicationFilePath(),QStringList{})) return 0;
    QMessageBox::warning(nullptr,QObject::tr("Рабочее место"),
                         QObject::tr("Режим сохранён. Не удалось повторно открыть DNO.CAM Viewer."));
    return 1;
}
}

int main(int argc, char *argv[])
{
    CodecPreview::initialize();
    QCoreApplication::setAttribute(Qt::AA_EnableHighDpiScaling);
    QCoreApplication::setAttribute(Qt::AA_UseHighDpiPixmaps);
    QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts);
    QCoreApplication::setOrganizationName("CamViewer");
    QCoreApplication::setApplicationName("CamViewer"); // имя папки настроек — не меняем, чтобы сохранились устройства
    // Своя папка настроек (CAMVIEWER_CONFIG_DIR): и реестр не трогаем — настройки окна в INI там же
    if (qEnvironmentVariableIsSet("CAMVIEWER_CONFIG_DIR")) {
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, qEnvironmentVariable("CAMVIEWER_CONFIG_DIR"));
    }

    QSurfaceFormat fmt;
    fmt.setDepthBufferSize(0);
    fmt.setStencilBufferSize(8);
    fmt.setSwapInterval(1);
    QSurfaceFormat::setDefaultFormat(fmt);

    QApplication app(argc, argv);
    // Один процесс на профиль. Блокировка защищает от двух одновременных запусков.
    const bool trayStart = app.arguments().contains(QString::fromLatin1(Autostart::kTrayArg));
    QString profile = qEnvironmentVariable("CAMVIEWER_CONFIG_DIR");
    if (profile.isEmpty()) profile = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    QDir().mkpath(profile);
    QDir folder(profile);
    QString key = folder.canonicalPath();
    if (key.isEmpty()) key = folder.absolutePath();
#ifdef Q_OS_WIN
    key = key.toCaseFolded();
#endif
    const auto pipe = "dnocam-" + QString::fromLatin1(QCryptographicHash::hash(key.toUtf8(), QCryptographicHash::Sha256).toHex());
    QLockFile lock(folder.filePath("viewer.lock"));
    lock.setStaleLockTime(0);
    QLocalServer server;
    if (!lock.tryLock()) {
        QString tree;
        for (const auto &arg : app.arguments().mid(1))
            if (arg.endsWith(".dnocam", Qt::CaseInsensitive) && QFileInfo(arg).isFile())
                tree = QFileInfo(arg).absoluteFilePath();
        for (int attempt = 0; attempt < 30; ++attempt) {
            QLocalSocket client;
            client.connectToServer(pipe);
            if (client.waitForConnected(150)) {
                if (!trayStart) {
                    client.write("open " + tree.toUtf8() + "\n");
                    client.flush();
                    if (client.bytesToWrite()) client.waitForBytesWritten(1000);
                }
                return 0;
            }
            if (lock.tryLock()) break;
            QThread::msleep(60);
        }
        if (!lock.isLocked()) {
            if (!trayStart) QMessageBox::warning(nullptr, QObject::tr("Запуск"),
                QObject::tr("Не удалось открыть профиль. Проверьте права на папку настроек или дождитесь закрытия программы."));
            return 1;
        }
    }
    QLocalServer::removeServer(pipe);
    server.setSocketOptions(QLocalServer::UserAccessOption);
    if (!server.listen(pipe)) return 1;
    auto release = [&] { server.close(); lock.unlock(); };
    QObject::connect(&server, &QLocalServer::newConnection, &app, [&] {
        while (auto *peer = server.nextPendingConnection()) {
            peer->setReadBufferSize(65536);
            QObject::connect(peer, &QLocalSocket::disconnected, peer, &QObject::deleteLater);
            QTimer::singleShot(3000, peer, &QObject::deleteLater);
            auto receive = [peer] {
                if (!peer->canReadLine() || peer->property("handled").toBool()) return;
                peer->setProperty("handled", true);
                const auto msg = peer->readLine();
                if (!msg.startsWith("open ")) return;
                const auto path = QString::fromUtf8(msg.mid(5).trimmed());
                if (auto modal = QApplication::activeModalWidget()) {
                    modal->raise();
                    modal->activateWindow();
                    return;
                }
                for (auto *w : QApplication::topLevelWidgets()) {
                    if (w->property("viewerRoot").toBool()) {
                        QMetaObject::invokeMethod(w, "restoreViewer", Qt::QueuedConnection, Q_ARG(QString, path));
                        break;
                    }
                }
            };
            QObject::connect(peer, &QLocalSocket::readyRead, peer, receive);
            receive();
        }
    });
    QGuiApplication::setApplicationDisplayName("DNO.CAM Viewer"); // Windows добавляет его к заголовкам окон
    QGuiApplication::setApplicationVersion(APP_VERSION);
    {
        // Значок всех окон и панели задач (синяя камера, resources/make_icon.py)
        QIcon icon(":/app_icon.png");
        icon.addFile(":/app_icon_512.png");
        QApplication::setWindowIcon(icon);
    }
    // Полностью русский интерфейс: стандартные кнопки и диалоги Qt (Да/Нет/Отмена, выбор файла…)
    QLocale::setDefault(QLocale(QLocale::Russian, QLocale::Russia));
    for (const char *name : {"qtbase_ru", "qtmultimedia_ru"}) {
        auto *t = new QTranslator(&app);
        if (t->load(name, QCoreApplication::applicationDirPath() + "/translations") ||
            t->load(name, QLibraryInfo::location(QLibraryInfo::TranslationsPath)))
            app.installTranslator(t);
        else
            delete t;
    }
    Theme::apply(app);
    AudioOutput::instance(); // создаётся в потоке интерфейса

    // Журнал потоков (streams.log рядом с настройками): подключения, обрывы, предупреждения FFmpeg
    StreamLog::init(qEnvironmentVariableIsSet("CAMVIEWER_DEBUG"));
    avformat_network_init();

    const int mode = RemoteViewer::chooseMode();
    if (mode != 0) {
        const int rc = mode > 0 ? RemoteViewer::runClient(trayStart) : 0;
        StreamManager::instance().shutdown(3000);
        if (rc==RemoteViewer::ModeChanged) StreamDecoder::waitFinalizers(60000);
        avformat_network_deinit();
        release();
        return finishMode(rc);
    }

    DeviceStore store;
    const QString restoreError = ConfigBackup::applyPending(store);
    if (!restoreError.isEmpty())
        QMessageBox::warning(nullptr, QObject::tr("Импорт настроек"), restoreError);
    store.load();
    if (store.securityTampered()) {
        QMessageBox::critical(nullptr, QObject::tr("Настройки доступа"),
                              QObject::tr("Настройки пользователей и доступа изменены вне программы (или удалены), "
                                          "восстановить сохранённые не удалось. Запуск заблокирован.\n\n"
                                          "Обратитесь к администратору. Сброс пользователей: удалить раздел «security» в файле\n%1\n"
                                          "и раздел «security» в настройках программы (%2).")
                                  .arg(QDir::toNativeSeparators(store.configPath()),
                                       QDir::toNativeSeparators(QSettings().fileName())));
        return 1;
    }
    if (store.securityRestored())
        QMessageBox::warning(nullptr, QObject::tr("Настройки доступа"),
                             QObject::tr("Настройки пользователей и доступа были изменены вне программы. "
                                         "Изменения отменены — восстановлены сохранённые настройки."));
    StreamManager::instance().setHwDecode(store.hwDecode() != "off");


    // Защита паролем: вход до открытия главного окна
    QString user, role;
    // Автовход (Настройки → «Пользователи и доступ»): сразу под выбранным пользователем, без пароля
    const DeviceStore::User *autoUser = store.securityEnabled() ? store.user(store.autoLoginUser()) : nullptr;
    if (autoUser) {
        user = autoUser->name;
        role = autoUser->role;
    } else if (store.securityEnabled() && !trayStart) {
        LoginDialog login(&store, QObject::tr("Вход"), false);
        if (login.exec() != QDialog::Accepted)
            return 0;
        user = login.userName();
        role = login.role();
    }

    if (store.lostPasswords() > 0)
        QMessageBox::warning(nullptr, QObject::tr("Пароли устройств"),
                             QObject::tr("Не удалось расшифровать пароли устройств: %1.\n\n"
                                         "Пароли шифруются ключом этого компьютера и пользователя Windows/Linux. "
                                         "Если настройки перенесены с другого компьютера, введите пароли заново "
                                         "или используйте Экспорт/Импорт с паролем файла.").arg(store.lostPasswords()));

    // Открытие файла переноса .dnocam (двойной щелчок в проводнике): импорт дерева до показа окна
    for (const QString &arg : app.arguments().mid(1)) {
        if (arg.endsWith(".dnocam", Qt::CaseInsensitive) && QFileInfo::exists(arg)) {
            DevicesPage::importTreeFile(&store, nullptr, arg);
            break;
        }
    }

    const auto startXiaomi = [&store] {
        for (const auto &device : store.devices()) {
            if (device.vendor == "xiaomi") {
                XiaomiBridge::instance().start(store.configPath());
                break;
            }
        }
    };
    startXiaomi();
    QObject::connect(&store, &DeviceStore::devicesChanged, &app, startXiaomi);

    int rc;
    {
        MainWindow w(&store);
        w.setProperty("viewerRoot", true);
        w.setUser(user, role);
        if (trayStart)
            w.startInTray();
        else
            w.show();
        if (qEnvironmentVariableIsSet("CAMVIEWER_DOCSHOTS")) // снимки окон для руководства
            DocShots::run(&w, &store, qEnvironmentVariable("CAMVIEWER_DOCSHOTS"));
        rc = app.exec();
    } // окно и плитки уничтожены — декодеры останавливаются в фоне
    StreamManager::instance().shutdown(3000);
    StreamDecoder::waitFinalizers(60000); // доводка записанных MP4 (индекс для перемотки)
    avformat_network_deinit();
    release();
    return finishMode(rc);
}
