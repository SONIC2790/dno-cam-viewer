#pragma once
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QHash>
#include <QMutex>
#include <QProcess>
#include <QUrl>

#include <atomic>
#include <functional>

// Дополнительный режим совместимости для отдельно установленных библиотек производителя.
namespace HikSdk {
struct Runtime {
    QString exe, dir;
};

inline Runtime locate(bool dahua = false)
{
#ifdef Q_OS_WIN
    const auto app = QCoreApplication::applicationDirPath();
    if (dahua) {
        const auto exe = app + "/dnocam-dahua32.exe";
        const QString bundled = app + "/DahuaSDK32";
        if (QFileInfo(exe).isFile() && QFileInfo(bundled + "/dhnetsdk.dll").isFile())
            return {exe, bundled};
        return {};
    }
    // Не ищем DLL в PATH и в текущей папке.
    for (const auto &dir : {app + "/HikSDK64", app + "/HikSDK32"}) {
        if (dir.isEmpty())
            continue;
        const auto exe = app + (dir.endsWith("64") ? "/dnocam-hik64.exe" : "/dnocam-hik32.exe");
        if (QFileInfo(exe).isFile() && QFileInfo(dir + "/HCNetSDK.dll").isFile()
            && QFileInfo(dir + "/HCNetSDKCom/HCPlayBack.dll").isFile())
            return {exe, dir};
    }
#endif
    return {};
}

enum class Result { Success, Fallback, Denied, Cancelled };

inline Result download(const QUrl &device, int channel, const QDateTime &from, const QDateTime &to,
                       const QString &dir, const std::atomic<bool> &cancel,
                       const std::function<void(int, qint64)> &progress)
{
    const bool dahua = device.scheme() == "dahua";
    const QString file = dir + (dahua ? "/source.dav" : "/source.mp4");
    const Runtime sdk = locate(dahua);
    if (sdk.exe.isEmpty() || dir.isEmpty() || !from.isValid() || to <= from)
        return Result::Fallback;
    // До ответа на вход не запускаем второй вход с той же учётной записью.
    static QMutex login;
    static QHash<QString, qint64> denied;
    const auto key = device.toString(QUrl::RemovePassword);
    while (!login.tryLock(100))
        if (cancel)
            return Result::Cancelled;
    if (cancel || denied.value(key) > QDateTime::currentMSecsSinceEpoch()) {
        login.unlock();
        return cancel ? Result::Cancelled : Result::Denied;
    }
    bool locked = true;
    QProcess worker;
    worker.setWorkingDirectory(sdk.dir);
    worker.setStandardErrorFile(QProcess::nullDevice());
    worker.start(sdk.exe, QStringList());
    if (!worker.waitForStarted(4000)) {
        login.unlock();
        return Result::Fallback;
    }
    // На RVi индекс округляет конец файла до секунд. Берём небольшой запас
    // для временной копии. ExportJob обрезает её по исходной длительности.
    const auto padded = to.addSecs(2);
    const auto until = !dahua && padded.isValid() && padded <= QDateTime::currentDateTime() ? padded : to;
    // Логин и пароль не попадают в командную строку, переменные среды и файлы.
    const QStringList args{QDir::toNativeSeparators(sdk.dir), device.host(), QString::number(device.port(dahua ? 37777 : 8000)),
                           device.userName(QUrl::FullyDecoded), device.password(QUrl::FullyDecoded),
                           QString::number(channel), from.toString("yyyyMMddHHmmss"), until.toString("yyyyMMddHHmmss"),
                           QDir::toNativeSeparators(dir)};
    for (const auto &value : args)
        worker.write(value.toUtf8().toBase64() + '\n');
    QElapsedTimer idle;
    idle.start();
    int pos = -1;
    qint64 size = 0;
    bool timedOut = false;
    while (worker.state() != QProcess::NotRunning && !cancel) {
        worker.waitForReadyRead(150);
        while (worker.canReadLine()) {
            const QByteArray line = worker.readLine().trimmed();
            if (line == "LOGIN" && locked) {
                login.unlock();
                locked = false;
            }
            if (!line.startsWith("POS "))
                continue;
            const int next = line.mid(4).toInt();
            const auto bytes = QFileInfo(file).size();
            if (next != pos || bytes != size)
                idle.restart();
            pos = next;
            size = bytes;
            progress(pos, size);
        }
        if (idle.elapsed() > (locked ? 15000 : 45000)) {
            timedOut = true;
            break;
        }
    }
    worker.closeWriteChannel(); // завершить скачивание, выйти из сеанса
    if (worker.state() != QProcess::NotRunning && !worker.waitForFinished(3000)) {
        worker.kill();
        worker.waitForFinished(3000);
    }
    const bool refused = worker.exitStatus() == QProcess::NormalExit && worker.exitCode() == 11;
    if (locked) {
        if (refused)
            denied.insert(key, QDateTime::currentMSecsSinceEpoch() + 300000);
        login.unlock();
    }
    if (cancel)
        return Result::Cancelled;
    if (refused)
        return Result::Denied;
    return !timedOut && worker.exitStatus() == QProcess::NormalExit && worker.exitCode() == 0
           && QDir(dir).entryList({"source*"}, QDir::Files).size() == 1
           && QFileInfo(file).size() > 0 ? Result::Success : Result::Fallback;
}
} // namespace HikSdk
