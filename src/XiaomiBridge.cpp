#include "XiaomiBridge.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QHostAddress>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QSaveFile>
#include <QRegularExpression>
#include <QTcpServer>
#include <QTimer>
#include <QUuid>
#ifdef Q_OS_WIN
#include <windows.h>
#endif

XiaomiBridge &XiaomiBridge::instance()
{
    static auto *bridge = new XiaomiBridge;
    return *bridge;
}

XiaomiBridge::XiaomiBridge() : QObject(QCoreApplication::instance())
{
    network_.setProxy(QNetworkProxy::NoProxy);
    process_.setStandardOutputFile(QProcess::nullDevice());
    process_.setStandardErrorFile(QProcess::nullDevice());
#ifdef Q_OS_WIN
    process_.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
        args->flags |= CREATE_NO_WINDOW;
    });
#endif
    connect(&process_, &QProcess::started, this, [this] { probe(20); });
    connect(&process_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            fail(tr("Не удалось запустить компонент Xiaomi из комплекта DNO.CAM."));
    });
    connect(&process_, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, [this] {
        if (error_.isEmpty())
            fail(tr("Компонент Xiaomi завершил работу. Откройте окно добавления камер для повторного запуска."));
    });
}

XiaomiBridge::~XiaomiBridge()
{
    process_.disconnect(this);
    if (process_.state() != QProcess::NotRunning) {
        process_.kill();
        process_.waitForFinished(2000);
    }
}

QNetworkRequest XiaomiBridge::apiRequest(const QString &path) const
{
    QNetworkRequest request(QUrl(QString("http://127.0.0.1:%1").arg(apiPort_) + path));
    request.setRawHeader("Authorization", authorization_);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    return request;
}

QString XiaomiBridge::streamKey(const QString &playbackUrl)
{
    const QUrl url(playbackUrl);
    if (url.scheme() != "rtsp" || url.host() != "127.0.0.1" || url.port() != rtspPort)
        return {};
    static const QRegularExpression key("^/(dnocam-xiaomi-[0-9a-f]{24})$");
    return key.match(url.path()).captured(1);
}

void XiaomiBridge::start(const QString &settingsFile)
{
    if (process_.state() != QProcess::NotRunning)
        return;
    error_.clear();
    ready_ = false;

    const QDir application(QCoreApplication::applicationDirPath());
#ifdef Q_OS_WIN
    const QString executable = application.filePath("go2rtc/go2rtc_windows_amd64.exe");
#else
    const QString bundled = application.filePath("go2rtc/go2rtc");
    const QString executable = QFileInfo(bundled).isExecutable() ? bundled
                                                               : QStringLiteral("/usr/libexec/dnocam-viewer/go2rtc");
#endif
    if (!QFileInfo(executable).isExecutable()) {
        fail(tr("В этой сборке отсутствует компонент Xiaomi. Установите сборку DNO.CAM с поддержкой Mi Home."));
        return;
    }

    const QDir settings = QFileInfo(settingsFile).absoluteDir();
    if (!settings.mkpath("xiaomi")) {
        fail(tr("Не удалось создать папку настроек Xiaomi."));
        return;
    }
    const QString config = settings.filePath("xiaomi/go2rtc.yaml");
    if (!QFileInfo::exists(config)) {
        QSaveFile file(config);
        if (!file.open(QIODevice::WriteOnly) ||
            !file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner) || !file.commit()) {
            fail(tr("Не удалось создать файл настроек Xiaomi."));
            return;
        }
    }

    QTcpServer rtsp, api;
    if (!rtsp.listen(QHostAddress::LocalHost, rtspPort)) {
        fail(tr("Порт 8554 занят. Если у вас открыт go2rtc из предыдущей сборки, закройте его окно и повторите."));
        return;
    }
    if (!api.listen(QHostAddress::LocalHost)) {
        fail(tr("Не удалось открыть локальный порт компонента Xiaomi."));
        return;
    }
    apiPort_ = api.serverPort();
    const QString password = QUuid::createUuid().toString(QUuid::Id128);
    authorization_ = "Basic " + ("dnocam:" + password.toLatin1()).toBase64();
    rtsp.close();
    api.close();

    process_.setWorkingDirectory(QFileInfo(config).absolutePath());
    process_.start(executable, {"-config", config,
                               "-config", QString("api.listen=127.0.0.1:%1").arg(apiPort_),
                               "-config", "api.username=dnocam",
                               "-config", "api.password=" + password,
                               "-config", "api.local_auth=true",
                               "-config", QString("rtsp.listen=127.0.0.1:%1").arg(rtspPort),
                               "-config", R"({"webrtc":{"listen":""}})"});
}

void XiaomiBridge::probe(int attempts)
{
    if (process_.state() != QProcess::Running || !error_.isEmpty())
        return;
    auto request = apiRequest("/api");
    request.setTransferTimeout(400);
    auto *reply = network_.get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply, attempts] {
        const auto status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        reply->deleteLater();
        if (process_.state() != QProcess::Running || !error_.isEmpty())
            return;
        if (status == 200) {
            ready_ = true;
            emit stateChanged();
        } else if (attempts > 1) {
            QTimer::singleShot(200, this, [this, attempts] { probe(attempts - 1); });
        } else {
            fail(tr("Компонент Xiaomi не ответил при запуске."));
            process_.kill();
        }
    });
}

void XiaomiBridge::fail(const QString &error)
{
    error_ = error;
    ready_ = false;
    emit stateChanged();
}
