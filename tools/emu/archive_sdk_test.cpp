#include "Export.h"
#include "Archive.h"
#include "ZoneScan.h"
#include <QCoreApplication>
#include <QDebug>
#include <QTimer>

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc != 4)
        return 2;
    using namespace DnoArchiveSdk;
    const auto args = app.arguments();
    QUrl device(args[1]);
    const auto mode = args[2];
    const auto from = QDateTime::fromString("2026-01-02T03:04:05", Qt::ISODate);
    if (dahuaFile(device, "/../file.dav", 0).valid() ||
        dahuaPeriod(device, 0, from, from.addSecs(2)).valid())
        return 3;
    if (mode == "hiklog" || mode == "dahlog" || mode == "badlog") {
        DeviceInfo d;
        d.vendor = mode == "hiklog" ? "hikvision" : "dahua";
        d.host = device.host();
        d.httpPort = device.port();
        RecordSearch search;
        search.readLog(d,from.date(),[&](QVector<RecordSearch::LogEntry> rows, QString err) {
            const bool ok = mode == "badlog" ? !err.isEmpty() : err.isEmpty() &&
                rows.size() == (mode == "hiklog" ? 2 : 1) && rows.first().time == from &&
                rows.first().type == "VideoLoss" && rows.first().channel == 2;
            QTimer::singleShot(300,&app,[&,ok] { app.exit(ok ? 0 : 7); });
        });
        QTimer::singleShot(6000,&app,[&] { app.exit(8); });
        return app.exec();
    }
    if (mode == "cancelLog") {
        DeviceInfo d;
        d.vendor = "dahua";
        d.host = device.host();
        d.httpPort = device.port();
        auto *search = new RecordSearch(&app);
        search->readLog(d,from.date(),[&](QVector<RecordSearch::LogEntry>, QString) { app.exit(9); });
        delete search;
        QTimer::singleShot(800,&app,&QCoreApplication::quit);
        return app.exec();
    }
    if (mode == "scan299" || mode == "export299" || mode == "scan295") {
        ExportRequest r;
        r.url = args[1];
        r.outFile = args[3];
        r.audio = false;
        r.durationSec = 300;
        QVector<QPair<int,int>> hits;
        if (mode != "export299")
            r.analyze = [&](const QString &file, const std::atomic<bool> &stop) {
                return scanZone(file,{0,0,1,1},90,stop,hits);
            };
        ExportJob job(r);
        QObject::connect(&job, &ExportJob::finished, [&](bool ok, const QString &msg) {
            const bool expected = mode == "scan299"
                ? ok && !hits.isEmpty() && qAbs(job.analyzedVideoMs()-299000) <= 210
                : !ok && hits.isEmpty() && msg.contains("300");
            if (!expected) qWarning() << msg << hits.size() << job.analyzedVideoMs();
            app.exit(expected ? 0 : 17);
        });
        QTimer::singleShot(15000,&app,[&] { app.exit(18); });
        job.start();
        return app.exec();
    }
    if (mode == "motion") {
        QVector<QPair<int,int>> hits;
        std::atomic<bool> stop{false};
        if (!scanZone(args[3],{0.6,0,0.4,1},75,stop,hits).isEmpty() || !hits.isEmpty()) return 11;
        if (!scanZone(args[3],{0,0,0.5,1},75,stop,hits).isEmpty() || hits.isEmpty()) return 12;
        stop=true;
        return scanZone(args[3],{0,0,1,1},75,stop,hits).isEmpty() ? 13 : 0;
    }
    auto request = dahuaFile(device, "/mnt/dvr/test file.dav", 4);
    if (mode == "period")
        request = dahuaPeriod(device, 3, from, from.addSecs(2));
    if (mode == "scan" || mode == "retry" || mode == "dav" || mode == "export" || mode == "fallback" || mode == "reject") {
        ExportRequest r;
        r.nativeDownload = hikvision(device, QUrl("rtsp://test:dummy@localhost/Streaming/tracks/101?name=abc&size=100#npt=1"));
        if (mode == "dav") {
            r.nativeDownload = dahuaFile(device, "/mnt/dvr/test file.dav", 0);
            r.format = "dhav";
            r.hikFrom = QDateTime::fromString("2026-12-17T10:00:00", Qt::ISODate);
        }
        r.nativeOnly = mode == "retry" || mode == "export" || mode == "dav";
        r.url = device.resolved(QUrl("/fallback")).toString();
        r.durationSec = 2;
        r.outFile = args[3];
        QVector<QPair<int,int>> hits;
        if (mode == "scan") {
            r.nativeOnly = true;
            r.audio = false;
            r.analyze = [&](const QString &file, const std::atomic<bool> &stop) {
                return scanZone(file,{0,0,1,1},90,stop,hits);
            };
        }
        ExportJob job(r);
        QObject::connect(&job, &ExportJob::finished, [&](bool ok, const QString &msg) {
            if (!ok && mode != "reject")
                qWarning() << msg;
            if (mode=="scan" && hits.isEmpty()) return app.exit(15);
            app.exit(ok == (mode != "reject") ? 0 : 4);
        });
        QTimer::singleShot(10000, &app, [&] { app.exit(5); });
        job.start();
        return app.exec();
    }
    std::atomic<bool> stop{false};
    const auto result = download(request, args[3], stop, [&](qint64, qint64) {
        if (mode == "cancel")
            stop = true;
    });
    const auto expected = mode == "denied" ? Result::Denied :
                          mode == "cancel" ? Result::Cancelled :
                          mode == "short" || mode == "broken" || mode == "redirect" ? Result::Unavailable : Result::Success;
    return result == expected ? 0 : 10 + int(result);
}
