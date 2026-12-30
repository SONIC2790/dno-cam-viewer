#include "DnoArchiveSdk.h"
#include <QAuthenticator>
#include <QEventLoop>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QSaveFile>
#include <QTimer>
#include <QUrlQuery>

namespace DnoArchiveSdk {
static QUrl endpoint(QUrl device, const QString &path)
{
    if (!device.isValid() || device.host().isEmpty() ||
        (device.scheme() != "http" && device.scheme() != "https"))
        return {};
    device.setQuery(QString());
    device.setFragment({});
    device.setPath(path, QUrl::DecodedMode);
    return device;
}

Request dahuaPeriod(QUrl device, int channel, const QDateTime &from, const QDateTime &to)
{
    auto url = endpoint(device, "/cgi-bin/loadfile.cgi");
    if (url.isEmpty() || channel < 1 || !from.isValid() || !to.isValid() || to <= from)
        return {};
    url.setQuery(QString("action=startLoad&channel=%1&startTime=%2&endTime=%3&subtype=0")
        .arg(channel).arg(from.toString("yyyy-MM-dd%20HH:mm:ss"), to.toString("yyyy-MM-dd%20HH:mm:ss")),
        QUrl::StrictMode);
    return {url, {}};
}

Request dahuaFile(QUrl device, const QString &path, qint64 bytes)
{
    // Только путь из индекса устройства, никогда не меняем хост по ответу камеры.
    if (!path.startsWith('/') || path.contains("//") || path.contains('\\') || path.contains('%')
        || path.split('/').contains("..") || path.split('/').contains(".")
        || !path.endsWith(".dav", Qt::CaseInsensitive))
        return {};
    for (auto c : path)
        if (c.category() == QChar::Other_Control)
            return {};
    return {endpoint(device, "/cgi-bin/RPC_Loadfile" + path), {}, bytes};
}

Request hikvision(QUrl device, QUrl playback)
{
    if (!playback.isValid() || playback.scheme() != "rtsp" || playback.host().isEmpty()
        || playback.path().isEmpty())
        return {};
    const QUrlQuery q(playback);
    if (q.queryItemValue("name").isEmpty() &&
        (q.queryItemValue("starttime").isEmpty() || q.queryItemValue("endtime").isEmpty()))
        return {};
    playback.setUserInfo({});
    playback.setFragment({});
    const auto xml = ("<downloadRequest><playbackURI>" + playback.toString(QUrl::FullyEncoded).toHtmlEscaped()
                      + "</playbackURI></downloadRequest>").toUtf8();
    return {endpoint(device, "/ISAPI/ContentMgmt/download"), xml, 0, !q.queryItemValue("name").isEmpty()};
}

Result download(const Request &request, const QString &output, const std::atomic<bool> &cancel,
                const Progress &progress)
{
    if (cancel)
        return Result::Cancelled;
    if (!request.valid() || (request.endpoint.scheme() != "http" && request.endpoint.scheme() != "https"))
        return Result::Unavailable;
    QSaveFile file(output);
    if (!file.open(QIODevice::WriteOnly))
        return Result::WriteError;
    QEventLoop loop;
    QTimer idle, poll;
    bool tried = false, denied = false, failed = false;
    QNetworkAccessManager manager;
    QObject::connect(&manager, &QNetworkAccessManager::authenticationRequired,
        [&](QNetworkReply *, QAuthenticator *auth) {
            if (tried || cancel) {
                denied = true;
                return;
            }
            tried = true;
            auth->setUser(request.endpoint.userName(QUrl::FullyDecoded));
            auth->setPassword(request.endpoint.password(QUrl::FullyDecoded));
        });
    QNetworkRequest req(request.endpoint.adjusted(QUrl::RemoveUserInfo));
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    req.setRawHeader("Accept-Encoding", "identity");
    if (!request.xml.isEmpty())
        req.setHeader(QNetworkRequest::ContentTypeHeader, "application/xml");
    auto *reply = request.xml.isEmpty() ? manager.get(req) : manager.post(req, request.xml);
    reply->setReadBufferSize(512 * 1024);
    auto status = [&] { return reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(); };
    auto length = [&] { return reply->header(QNetworkRequest::ContentLengthHeader).toLongLong(); };
    const auto drain = [&] {
        while (reply->bytesAvailable() && !cancel && !failed) {
            auto data = reply->read(128 * 1024);
            if (data.isEmpty())
                break;
            if (status() != 200)
                continue;
            if (file.write(data) != data.size()) {
                failed = true;
                reply->abort();
                break;
            }
            idle.start();
            if (progress)
                progress(file.pos(), length() > 0 ? length() : request.expectedBytes);
        }
    };
    QObject::connect(reply, &QNetworkReply::readyRead, &loop, drain);
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QObject::connect(&idle, &QTimer::timeout, reply, &QNetworkReply::abort);
    QObject::connect(&poll, &QTimer::timeout, &loop, [&] { if (cancel) reply->abort(); });
    idle.start(30000);
    poll.start(100);
    if (!reply->isFinished())
        loop.exec();
    drain();
    QObject::disconnect(reply, nullptr, &loop, nullptr);
    if (cancel)
        return Result::Cancelled;
    if (denied || status() == 401 || status() == 403 || reply->error() == QNetworkReply::AuthenticationRequiredError)
        return Result::Denied;
    if (failed)
        return Result::WriteError;
    if (status() != 200 || reply->error() != QNetworkReply::NoError || file.pos() <= 0 ||
        (length() > 0 && length() != file.pos()) ||
        (request.expectedBytes > 0 && request.expectedBytes != file.pos()))
        return Result::Unavailable;
    return file.commit() ? Result::Success : Result::WriteError;
}
}
