#pragma once
#include <QDateTime>
#include <QUrl>
#include <atomic>
#include <functional>

namespace DnoArchiveSdk {
// HTTP-адрес устройства с реквизитами хранится только в памяти.
struct Request {
    QUrl endpoint;
    QByteArray xml;
    qint64 expectedBytes = 0;
    bool wholeRecording = false;
    bool valid() const { return !endpoint.isEmpty() && endpoint.isValid(); }
};
Request dahuaPeriod(QUrl device, int channel, const QDateTime &from, const QDateTime &to);
Request dahuaFile(QUrl device, const QString &path, qint64 bytes);
Request hikvision(QUrl device, QUrl playback);
enum class Result { Success, Denied, Cancelled, Unavailable, WriteError };
using Progress = std::function<void(qint64 received, qint64 total)>;
// Вызывать в рабочем потоке. Файл публикуется только после завершения передачи.
Result download(const Request &request, const QString &output, const std::atomic<bool> &cancel,
                const Progress &progress = {});
}
