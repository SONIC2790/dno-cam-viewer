// Прогон программы по имитаторам устройств: автоопределение, видео, архив, PTZ, события.
#include "DeviceDetails.h"
#include "DeviceStore.h"
#include <QJsonDocument>
#include <QJsonObject>
#include "EchdImport.h"
#include "Trassir.h"
#include "Archive.h"
#include "Export.h"
#include <QDir>
#include <QFileInfo>
#include "DeviceProbe.h"
#include "LanDiscovery.h"
#include "HttpAudio.h"
#include "AudioOutput.h"
#include "StreamLog.h"
#include "Ptz.h"
#include "StreamDecoder.h"
#include "server/EventListener.h"
#include "server/ServerConfig.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QImage>
#include <QAuthenticator>
#include <QFile>
#include <QJsonArray>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QTcpSocket>
#include "Crypto.h"
#include <QEventLoop>
#include <QTimer>
#include <cstdio>
#include <thread>
#include <vector>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}

static void out(const QString &s)
{
    std::fputs((s + "\n").toUtf8().constData(), stdout);
    std::fflush(stdout);
}

static void wait(int ms)
{
    QEventLoop l;
    QTimer::singleShot(ms, &l, &QEventLoop::quit);
    l.exec();
}

struct Case {
    QString host;
    QString vendor; // "auto" — автоопределение, иначе профиль
    int httpPort = 80;
};

static ProbeResult probe(const DeviceInfo &d)
{
    ProbeResult res;
    QEventLoop l;
    DeviceProbe p;
    QObject::connect(&p, &DeviceProbe::finished, [&](const ProbeResult &r) {
        res = r;
        l.quit();
    });
    p.setServicePort(d.port);
    p.start(d.host, d.httpPort, d.user, d.password, d.vendor);
    QTimer::singleShot(60000, &l, &QEventLoop::quit);
    l.exec();
    return res;
}

static QString measureText(const QString &url, bool tcp)
{
    if (url.isEmpty())
        return "нет адреса";
    StreamDecoder::Measure m;
    std::thread t([&] { m = StreamDecoder::measure(url, tcp, 1500, 6000); });
    while (t.joinable()) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        if (m.ok || !m.error.isEmpty())
            break;
    }
    t.join();
    return m.ok ? QString("%1 к/с").arg(m.fps, 0, 'f', 0) : "ОШИБКА " + m.error;
}

static QString archiveTest(const DeviceInfo &d)
{
    if (!Archive::supported(d, Archive::Source::Device))
        return "архив: не поддерживается";
    const QDate day = QDate::currentDate();
    QVector<RecordSegment> segs;
    QString err;
    {
        QEventLoop l;
        RecordSearch s;
        QObject::connect(&s, &RecordSearch::finished, [&](const QVector<RecordSegment> &v, const QString &e) {
            segs = v;
            err = e;
            l.quit();
        });
        s.start(d, 1, day, Archive::Source::Device);
        QTimer::singleShot(40000, &l, &QEventLoop::quit);
        l.exec();
    }
    QString res = QString("архив: отрезков %1").arg(segs.size());
    if (!segs.isEmpty())
        res += QString(" (%1–%2)").arg(segs.first().start.toString("HH:mm"), segs.first().end.toString("HH:mm"));
    if (!err.isEmpty())
        res += " ошибка: " + err;
    if (segs.isEmpty())
        return res;
    const QDateTime from = segs.first().start.addSecs(60);
    const QString url = Archive::playbackUrl(d, 1, from, from.addSecs(3600), Archive::Source::Device);
    StreamDecoder::Options o;
    o.url = url;
    o.tcp = d.tcp;
    o.playback = true;
    StreamDecoder dec(o);
    dec.addViewer(1);
    QElapsedTimer t;
    t.start();
    uint64_t first = 0;
    while (t.elapsed() < 15000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (dec.seq() > 0 && first == 0)
            first = dec.seq();
        if (first && t.elapsed() > 6000)
            break;
    }
    const uint64_t frames = dec.seq();
    res += frames > 10 ? QString(", воспроизведение: %1 кадров, позиция %2 с").arg(frames).arg(dec.position(), 0, 'f', 1)
                       : QString(", воспроизведение: НЕТ (%1)").arg(dec.statusText());
    dec.requestStop();
    return res;
}

static QString ptzTest(const DeviceInfo &d)
{
    PtzClient c(d, 1);
    QEventLoop l;
    bool ready = false;
    QObject::connect(&c, &PtzClient::ready, [&](bool ok, const QString &) {
        ready = ok;
        l.quit();
    });
    c.probe();
    QTimer::singleShot(15000, &l, &QEventLoop::quit);
    l.exec();
    if (!ready)
        return "PTZ: нет";
    c.move(1, 0, 0, 5);
    wait(700);
    c.move(0, 0, 0, 5);
    wait(700);
    QString presets;
    for (const auto &p : c.presets())
        presets += p.name + "; ";
    if (!c.presets().isEmpty())
        c.gotoPreset(c.presets().first().token);
    wait(800);
    return QString("PTZ: %1, предустановки: %2").arg(c.kindName(), presets.isEmpty() ? "нет" : presets);
}

static QString eventTest(const DeviceInfo &d)
{
    ServerCam sc;
    sc.vendor = d.vendor;
    sc.host = d.host;
    sc.httpPort = d.httpPort;
    sc.user = d.user;
    sc.password = d.password;
    EventListener l(EventListener::targetOf(sc));
    int on = 0, off = 0;
    QObject::connect(&l, &EventListener::event, [&](int, char, bool active, bool) { (active ? on : off)++; });
    wait(16000);
    return QString("события (%1): начало %2, конец %3%4").arg(l.kindName()).arg(on).arg(off)
        .arg(l.error().isEmpty() ? QString() : " ошибка: " + l.error());
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    if (AV_VERSION_MAJOR(avutil_version()) != LIBAVUTIL_VERSION_MAJOR ||
        AV_VERSION_MAJOR(avformat_version()) != LIBAVFORMAT_VERSION_MAJOR ||
        AV_VERSION_MAJOR(avcodec_version()) != LIBAVCODEC_VERSION_MAJOR)
        return 12;
    avformat_network_init();
    StreamLog::init(false);
    const QString only = argc > 1 ? argv[1] : QString();
    if (only == "exportcheck" && argc == 4) {
        const QString mode = argv[2];
        ExportRequest r;
        r.outFile = QString::fromLocal8Bit(argv[3]);
        r.durationSec = 10;
        if (mode == "dahua" || mode == "dahua-prefetch" || mode == "interrupted") {
            DeviceInfo d;
            d.vendor = "dahua";
            d.host = "127.0.0.13";
            d.httpPort = 8800;
            const QDateTime start(QDate(2026, 12, 17), QTime(10, 0));
            r.url = Archive::downloadUrl(d, 12, start, start.addSecs(10), &r.format);
            if (mode == "dahua-prefetch")
                r.dahuaStarts = {start.addSecs(4), start.addSecs(7)};
            r.fallbackUrl = "rtsp://127.0.0.13:8554/replay";
        } else if (mode == "xm" || mode == "fallback") {
            DeviceInfo d;
            d.host = mode == "xm" ? "127.0.0.12" : "127.0.0.14";
            d.vendor = "xiongmai";
            d.port = 34567;
            d.user = "admin";
            d.password = "Test12345";
            const QDateTime t(QDate::currentDate().addDays(-1), QTime(10, 0));
            r.fallbackUrl = Archive::playbackUrl(d, 1, t, t.addSecs(10));
            r.url = r.fallbackUrl + "&download=1";
        } else if (mode == "rtsp" || mode == "sdkfallback" || mode == "sdkcancel") {
            r.url = "rtsp://127.0.0.13:8554/replay";
            if (mode != "rtsp") {
                r.hikDevice = QUrl("hik://127.0.0.13:18000");
                r.hikChannel = 1;
                r.hikFrom = QDateTime::currentDateTime().addSecs(-3600);
                r.hikTo = r.hikFrom.addSecs(10);
            }
        } else {
            r.url = "http://127.0.0.13:8800/ISAPI/ContentMgmt/download";
            r.downloads.append(qMakePair(0, QByteArray("<downloadRequest><playbackURI>rtsp://127.0.0.13/test</playbackURI></downloadRequest>")));
            if (mode == "parts") {
                r.downloads[0].first = -2;
                r.downloads.append(qMakePair(4, r.downloads.first().second));
            }
            if (mode.startsWith("named-"))
                r.namedIsapiFile = true;
            if (mode == "reject" || mode.startsWith("named-"))
                r.fallbackUrl = "rtsp://127.0.0.13:8554/replay";
            if (mode == "named-sdk-first-http" || mode == "named-sdk-before-rtsp") {
                r.hikDevice = QUrl("hik://127.0.0.13:18000");
                r.hikChannel = 1;
                r.hikFrom = QDateTime::currentDateTime().addSecs(-3600);
                r.hikTo = r.hikFrom.addSecs(10);
                r.sdkAfterDirect = true;
            }
        }
        ExportJob job(r);
        QEventLoop loop;
        bool success = false;
        QObject::connect(&job, &ExportJob::progress, [](double, const QString &msg) { out(msg); });
        QObject::connect(&job, &ExportJob::finished, [&](bool ok, const QString &msg) {
            success = ok;
            out(msg);
            loop.quit();
        });
        QTimer::singleShot(30000, &loop, &QEventLoop::quit);
        if (mode == "sdkcancel")
            QTimer::singleShot(50, &job, &ExportJob::cancel);
        job.start();
        loop.exec();
        return success ? 0 : 1;
    }
    if (only == "ef" && argc > 2) {
        // devtest ef <адрес>: разведка EverFocus с логином из camviewer.json (CAMVIEWER_CONFIG_DIR, копия настроек).
        // Пароль только расшифровывается в памяти и не печатается. DEVTEST_OUT — папка для страниц и кадров.
        QFile jf(configDir() + "/camviewer.json");
        jf.open(QIODevice::ReadOnly);
        DeviceInfo d;
        for (const auto &v : QJsonDocument::fromJson(jf.readAll()).object()["devices"].toArray()) {
            const QJsonObject o = v.toObject();
            if (o["host"].toString() != argv[2])
                continue;
            d.host = argv[2];
            d.user = o["user"].toString();
            bool ok = false;
            d.password = Crypto::unprotectLocal(o["passEnc"].toString(), &ok);
            d.httpPort = o["httpPort"].toInt(80);
            out(QString("устройство найдено, логин %1, пароль %2, порт HTTP %3").arg(d.user, ok ? "расшифрован" : "НЕ расшифрован").arg(d.httpPort));
        }
        if (d.host.isEmpty()) {
            out("устройства с таким адресом нет в camviewer.json");
            return 1;
        }
        const QString dir = qEnvironmentVariable("DEVTEST_OUT", ".");
        const int hp = qEnvironmentVariableIntValue("DEVTEST_HTTP") ? qEnvironmentVariableIntValue("DEVTEST_HTTP") : 37777;
        auto get = [&](const QString &path, QByteArray *body = nullptr) {
            QNetworkAccessManager nam; // свой на запрос: nonce Digest
            int tries = 0;
            QObject::connect(&nam, &QNetworkAccessManager::authenticationRequired, [&](QNetworkReply *, QAuthenticator *a) {
                if (tries++ == 0) { a->setUser(d.user); a->setPassword(d.password); }
            });
            QNetworkRequest rq(QUrl(QString("http://%1:%2%3").arg(d.host).arg(hp).arg(path)));
            QNetworkReply *r = nam.get(rq);
            QEventLoop l;
            QObject::connect(r, &QNetworkReply::finished, &l, &QEventLoop::quit);
            QTimer::singleShot(10000, &l, &QEventLoop::quit);
            QElapsedTimer t; t.start();
            l.exec();
            const QByteArray b = r->readAll();
            out(QString("GET %1 → %2, %3, %4 байт, %5 мс").arg(path).arg(r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt())
                    .arg(r->header(QNetworkRequest::ContentTypeHeader).toString()).arg(b.size()).arg(t.elapsed()));
            if (body) *body = b;
            QString fn = path.mid(1); fn.replace('/', '_'); fn.replace('?', '_'); fn.replace('&', '_');
            if (fn.isEmpty()) fn = "root.html";
            QFile f(dir + "/" + fn); if (f.open(QIODevice::WriteOnly)) f.write(b);
            r->deleteLater();
            return b;
        };
        for (int i = 3; i < argc; ++i)
            get(QString::fromLocal8Bit(argv[i]));
        if (argc <= 3) {
            for (const char *p : {"/", "/index.html", "/m/live.html", "/m/", "/m/camera1.jpg", "/m/camera2.jpg", "/m/camera16.jpg"})
                get(p);
            // RTSP с Basic без запроса сервера (FFmpeg шлёт пароль только после 401)
            for (const QString &stream : {QString("/live0.sdp"), QString("/live1.sdp")}) {
                QTcpSocket s;
                s.connectToHost(d.host, 554);
                if (!s.waitForConnected(5000)) { out("RTSP не подключился"); break; }
                const QByteArray auth = "Authorization: Basic " + (d.user + ":" + d.password).toUtf8().toBase64() + "\r\n";
                const QString u = QString("rtsp://%1:554%2").arg(d.host, stream);
                int cseq = 0;
                auto rtsp = [&](const QString &m, const QString &url, const QByteArray &extra) {
                    s.write(QString("%1 %2 RTSP/1.0\r\nCSeq: %3\r\nUser-Agent: devtest\r\n").arg(m, url).arg(++cseq).toUtf8() + auth + extra + "\r\n");
                    QByteArray resp;
                    QElapsedTimer t; t.start();
                    while (!resp.contains("\r\n\r\n") && t.elapsed() < 5000) { s.waitForReadyRead(500); resp += s.readAll(); }
                    const QByteArray head = resp.left(resp.indexOf("\r\n\r\n"));
                    out(m + " " + stream + " → " + QString::fromLatin1(head.left(head.indexOf("\r\n"))));
                    return resp;
                };
                rtsp("DESCRIBE", u, "Accept: application/sdp\r\n");
                const QByteArray su = rtsp("SETUP", u + "/track0", "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n");
                QByteArray sess;
                for (const QByteArray &ln : su.split('\n'))
                    if (ln.toLower().startsWith("session:")) sess = ln.mid(8).trimmed().split(';').first();
                rtsp("PLAY", u, "Session: " + sess + "\r\nRange: npt=0.000-\r\n");
                qint64 n = 0; QElapsedTimer t; t.start();
                while (t.elapsed() < 5000) { s.waitForReadyRead(500); n += s.readAll().size(); }
                out(QString("RTSP %1: за 5 с %2 байт").arg(stream).arg(n));
            }
        }
        return 0;
    }
    QVector<Case> cases = {
        {"127.0.0.11", "auto"}, {"127.0.0.12", "auto"}, {"127.0.0.13", "auto"}, {"127.0.0.14", "auto"},
        {"127.0.0.15", "auto"}, {"127.0.0.16", "auto"}, {"127.0.0.17", "auto"}, {"127.0.0.18", "auto"},
        {"127.0.0.19", "auto"},
        {"127.0.0.31", "activecam"}, {"127.0.0.32", "beward"}, {"127.0.0.33", "beward_b"}, {"127.0.0.34", "polyvision"},
        {"127.0.0.35", "optimus_p"}, {"127.0.0.36", "satvision"}, {"127.0.0.37", "milesight"}, {"127.0.0.38", "tvt"},
        {"127.0.0.39", "reolink"}, {"127.0.0.40", "tplink"}, {"127.0.0.41", "axis"}, {"127.0.0.42", "vivotek"},
        {"127.0.0.43", "bosch"}, {"127.0.0.44", "grandstream"}, {"127.0.0.45", "foscam", 88}, {"127.0.0.46", "vstarcam"},
        {"127.0.0.47", "trassir"}, {"127.0.0.48", "hikvision_old"},
        {"127.0.0.51", "tvt_nvr"}, {"127.0.0.52", "milesight_nvr"}, {"127.0.0.53", "hanwha_nvr"}, {"127.0.0.54", "pelco"},
        {"127.0.0.55", "hanwha"}, {"127.0.0.56", "raysharp"}, {"127.0.0.58", "hichip"}, {"127.0.0.59", "auto"}, {"127.0.0.66", "auto"}, {"127.0.0.67", "echd"}, {"127.0.0.21", "auto"}, {"127.0.0.21", "trendnet"},
    };
    if (only == "rawdecode") {
        AVFormatContext *f = nullptr;
        const QByteArray path = QString::fromLocal8Bit(argv[2]).toUtf8();
        if (avformat_open_input(&f, path.constData(), nullptr, nullptr) < 0) { out("open fail"); return 1; }
        avformat_find_stream_info(f, nullptr);
        const int v = av_find_best_stream(f, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        const AVCodec *c = avcodec_find_decoder(f->streams[v]->codecpar->codec_id);
        AVCodecContext *d = avcodec_alloc_context3(c);
        avcodec_parameters_to_context(d, f->streams[v]->codecpar);
        if (qEnvironmentVariableIsSet("RAW_LOWDELAY")) d->flags |= AV_CODEC_FLAG_LOW_DELAY;
        if (qEnvironmentVariableIsSet("RAW_FAST")) d->flags2 |= AV_CODEC_FLAG2_FAST;
        if (qEnvironmentVariableIsSet("RAW_SLICE")) { d->thread_count = 0; d->thread_type = FF_THREAD_SLICE; }
        out(QString("open %1 extradata %2").arg(avcodec_open2(d, c, nullptr)).arg(d->extradata_size));
        AVPacket *p = av_packet_alloc(); AVFrame *fr = av_frame_alloc(); int pk = 0, fn = 0, errs = 0;
        while (av_read_frame(f, p) >= 0) {
            if (p->stream_index == v) { ++pk; int r = avcodec_send_packet(d, p); if (r < 0) ++errs; while (avcodec_receive_frame(d, fr) >= 0) ++fn; }
            av_packet_unref(p);
        }
        avcodec_send_packet(d, nullptr); while (avcodec_receive_frame(d, fr) >= 0) ++fn;
        out(QString("пакетов %1, кадров %2, ошибок %3").arg(pk).arg(fn).arg(errs));
        return 0;
    }
    if (only == "codecs") {
        // Файлы с разными кодеками камер: проигрывание программой (видео + звук) и выгрузка в MP4
        QDir dir(QString::fromLocal8Bit(argv[2]));
        for (const QString &f : dir.entryList({"*.mkv"}, QDir::Files)) {
            const QString path = dir.absoluteFilePath(f);
            StreamDecoder::Options o;
            o.url = path;
            o.playback = true;
            o.hwDecode = !qEnvironmentVariableIsSet("DEVTEST_SW");
            StreamDecoder dec(o);
            dec.addViewer(1);
            dec.setAudioEnabled(true);
            for (int i = 0; i < 25; ++i) {
                QCoreApplication::processEvents();
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            const QString play = QString("кадров %1, звук %2, %3 [сост %4 fps %5 kbps %6 выбр %7 поз %8]").arg(dec.seq()).arg(dec.hasAudio() ? "да" : "нет").arg(dec.statusText())
                .arg(int(dec.state())).arg(dec.fps()).arg(dec.kbps()).arg(dec.lagDrops()).arg(dec.position());
            dec.requestStop();
            ExportRequest r;
            r.name = f;
            r.url = path;
            r.outFile = dir.absoluteFilePath("out_" + QFileInfo(f).completeBaseName() + ".mp4");
            r.durationSec = 3;
            ExportJob job(r);
            QEventLoop l;
            QString res;
            QObject::connect(&job, &ExportJob::finished, [&](bool ok, const QString &m) { res = ok ? "OK" : "ОШИБКА " + m; l.quit(); });
            job.start();
            QTimer::singleShot(60000, &l, &QEventLoop::quit);
            l.exec();
            out(QString("%1: просмотр — %2; выгрузка в MP4 — %3").arg(f, play, res));
        }
        return 0;
    }
    if (only == "tree") {
        // devtest tree: экспорт всего дерева и импорт в чистую копию — сверка id, групп, алиасов, паролей, видов
        QCoreApplication::setOrganizationName("DNO");
        QCoreApplication::setApplicationName("CamViewerTest");
        const QString base = QDir::tempPath() + "/dnotreetest";
        QDir(base).removeRecursively();
        QDir().mkpath(base + "/A");
        QDir().mkpath(base + "/B");
        QByteArray dump;
        QString devId, viewId;
        {
            qputenv("CAMVIEWER_CONFIG_DIR", (base + "/A").toLocal8Bit());
            DeviceStore a;
            a.load();
            const QString g1 = a.addGroup("Здание 1", QString());
            const QString g2 = a.addGroup("Этаж 2", g1);
            DeviceInfo d;
            d.vendor = "dahua"; d.host = "10.0.0.5"; d.user = "admin"; d.password = "s3cretPW";
            d.channels = 4; d.groupId = g2; d.name = "Рег 1";
            devId = a.addDevice(d);
            a.setChannelAlias(devId, 2, "Вход");
            a.setChannelAlias(devId, 3, "Двор");
            viewId = a.addView("Мой вид", "2x2");
            a.view(viewId)->cells = { channelId(devId, 2), channelId(devId, 3) };
            a.save();
            dump = a.exportTree("filepass");
            out(QString("экспорт: %1 байт, устройство %2, вид %3").arg(dump.size()).arg(devId, viewId));
            out(QString("  пароль в файле открытым текстом: %1").arg(dump.contains("s3cretPW") ? "ДА (ОШИБКА)" : "нет"));
            out(QString("  treeHasPasswords: %1").arg(DeviceStore::treeHasPasswords(dump) ? "да" : "нет"));
        }
        auto check = [&](const QString &tag, const QString &phrase, bool expectPass) {
            qputenv("CAMVIEWER_CONFIG_DIR", (base + "/B").toLocal8Bit());
            QDir(base + "/B").removeRecursively(); QDir().mkpath(base + "/B");
            DeviceStore b; b.load();
            DeviceStore::ImportStat st; bool wrong=false; QString err;
            const bool ok = b.importTree(dump, phrase, &st, &wrong, &err);
            out(QString("[%1] ok=%2 wrong=%3 устройств=%4 групп=%5 видов=%6 err=%7")
                    .arg(tag).arg(ok).arg(wrong).arg(st.devices).arg(st.groups).arg(st.views).arg(err));
            if (!ok) return;
            const DeviceInfo *d = b.device(devId);
            out(QString("   устройство по тому же id: %1").arg(d ? "есть" : "НЕТ"));
            if (d) {
                out(QString("   пароль: %1").arg(d->password == "s3cretPW" ? "верный" : (d->password.isEmpty() ? (expectPass?"ПУСТ (ОШИБКА)":"пуст (ожидаемо)") : "НЕВЕРНЫЙ")));
                out(QString("   алиас кан.2: «%1», кан.3: «%2»").arg(d->channelAliases.value(2), d->channelAliases.value(3)));
                out(QString("   путь группы: %1").arg(b.groupPath(d->groupId)));
            }
            ViewInfo *v = b.view(viewId);
            out(QString("   вид: %1, ячейка0=%2").arg(v?v->name:"НЕТ", v&&!v->cells.isEmpty()?v->cells[0]:""));
            out(QString("   повтор импорта (должно пропустить): "));
            DeviceStore::ImportStat st2; bool w2=false;
            b.importTree(dump, phrase, &st2, &w2, &err);
            out(QString("     добавлено=%1 пропущено=%2").arg(st2.devices).arg(st2.skipped));
        };
        check("верный пароль", "filepass", true);
        check("без пароля", QString(), false);
        qputenv("CAMVIEWER_CONFIG_DIR", (base + "/B").toLocal8Bit());
        { DeviceStore b; b.load(); DeviceStore::ImportStat st; bool wrong=false; QString err;
          const bool ok=b.importTree(dump,"ЗАВЕДОМО_НЕВЕРНЫЙ",&st,&wrong,&err);
          out(QString("[неверный пароль] ok=%1 wrong=%2 (ожидаем ok=false wrong=true)").arg(ok).arg(wrong)); }
        QDir(base).removeRecursively();
        return 0;
    }
    if (only == "echd" && argc > 2) {
        // devtest echd <файл>: разбор таблицы ЕЦХД — какие устройства будут созданы (пароли не выводятся)
        QString err;
        const auto rows = EchdImport::readTable(QString::fromLocal8Bit(argv[2]), &err);
        const EchdImport::Plan plan = EchdImport::build(rows, &err);
        out(QString("строк %1, камер %2, без ссылки %3, устройств %4 %5").arg(rows.size()).arg(plan.cameras).arg(plan.noUrl)
                .arg(plan.devices.size()).arg(err));
        for (int i = 0; i < plan.devices.size(); ++i) {
            const DeviceInfo &d = plan.devices[i];
            out(QString("  [%1] %2 | %3 | каналы %4..%5 | группа «%6» | логин %7, пароль %8")
                    .arg(d.type, d.name, maskedUrl(d.customMain)).arg(d.firstChannel).arg(d.firstChannel + d.channels - 1)
                    .arg(plan.groups[i], d.user, d.password.isEmpty() ? "нет" : "есть"));
            int n = 0;
            for (auto it = d.channelAliases.begin(); it != d.channelAliases.end() && n < 6; ++it, ++n)
                out(QString("     канал %1: %2").arg(it.key()).arg(it.value()));
            const DeviceInfo &dd = d;
            out("     поток канала 47: " + maskedUrl(buildStreamUrl(dd, 47, true)));
            out("     доп. поток канала 47: " + maskedUrl(buildStreamUrl(dd, 47, false)));
        }
        return 0;
    }
    if (only == "disks" && argc > 3) {
        // devtest disks <адрес> <профиль> [тип]: фоновая проверка дисков (как DiskHealth) — что разобрано и что тревога
        DeviceInfo d; d.host = argv[2]; d.vendor = argv[3]; d.type = argc > 4 ? argv[4] : "NVR"; d.channels = 16;
        d.httpPort = 80; d.user = "admin"; d.password = qEnvironmentVariable("DEVTEST_PASS", "Test12345");
        DetailsCollector c;
        QEventLoop l;
        DeviceDetails res;
        QObject::connect(&c, &DetailsCollector::finished, [&](const DeviceDetails &r) { res = r; l.quit(); });
        c.startDisks(d);
        QTimer::singleShot(20000, &l, &QEventLoop::quit);
        l.exec();
        out(QString("ответ о дисках: %1, сведения есть: %2").arg(res.diskHttp).arg(res.disksKnown ? "да" : "нет"));
        for (const auto &k : res.disks)
            out(QString("  %1: %2%3%4").arg(k.name, k.status, k.alarm ? " [ТРЕВОГА]" : "", k.absent ? " [нет диска]" : ""));
        for (const auto &a : res.alarms)
            out("  тревога: " + a);
        for (const auto &n : res.notes)
            out("  заметка: " + n);
        return 0;
    }
    if (only == "hichip") {
        // devtest hichip [папка]: архив CamHi имитатора (127.0.0.58) — просмотр со звуком через разрыв файлов и выгрузка в MP4
        DeviceInfo d; d.host = "127.0.0.58"; d.port = 80; d.vendor = "hichip"; d.user = "admin"; d.password = "Test12345";
        const QDateTime from(QDate::currentDate(), QTime(0, 11, 50)); // файл 00:10–00:12, затем разрыв до 00:20
        const QString url = Archive::playbackUrl(d, 1, from, from.addSecs(1800), Archive::Source::Device);
        StreamDecoder::Options o;
        o.url = url;
        o.playback = true;
        StreamDecoder dec(o);
        dec.addViewer(1);
        dec.setAudioEnabled(true);
        for (int i = 0; i < 16; ++i) {
            for (int k = 0; k < 20; ++k) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            if (i % 3 == 2 || i == 15)
                out(QString("%1 с: кадров %2, звук %3, позиция %4 с (время %5), %6").arg(i + 1).arg(dec.seq())
                        .arg(dec.hasAudio() ? "да" : "нет").arg(dec.position(), 0, 'f', 1)
                        .arg(from.addMSecs(qint64(dec.position() * 1000)).toString("HH:mm:ss")).arg(dec.statusText()));
        }
        dec.requestStop();
        ExportRequest r;
        r.name = "hichip";
        r.url = url;
        r.outFile = (argc > 2 ? QString::fromLocal8Bit(argv[2]) : QDir::tempPath()) + "/hichip_export.mp4";
        r.durationSec = 15;
        ExportJob job(r);
        QEventLoop l;
        QString res;
        QObject::connect(&job, &ExportJob::finished, [&](bool ok, const QString &m) { res = ok ? "OK" : "ОШИБКА " + m; l.quit(); });
        job.start();
        QTimer::singleShot(60000, &l, &QEventLoop::quit);
        l.exec();
        out("выгрузка в MP4: " + res + " — " + r.outFile);
        return 0;
    }
    if (only == "nokey") {
        StreamDecoder::Options o;
        o.url = "rtsp://admin:Test12345@127.0.0.57:554/nokey";
        StreamDecoder dec(o);
        dec.addViewer(1);
        for (int i = 0; i < 30; ++i) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            if (i % 5 == 4)
                out(QString("%1 с: состояние %2, неудач %3, остановок %4: %5").arg(i + 1).arg(int(dec.state())).arg(dec.failures())
                        .arg(dec.stalls()).arg(dec.statusText()));
        }
        return 0;
    }
    if (only == "efarch" && argc > 3) {
        // devtest efarch <адрес:порт> <канал> [гггг-ММ-дд] [чч:мм:сс]: шкала суток EverFocus (время поиска),
        // затем 8 с воспроизведения с указанного времени (иначе — с 60 с после начала первого отрезка)
        DeviceInfo d;
        d.vendor = "everfocus";
        d.host = QString::fromLocal8Bit(argv[2]).section(':', 0, 0);
        d.port = QString::fromLocal8Bit(argv[2]).section(':', 1, 1).toInt();
        const int ch = QString::fromLocal8Bit(argv[3]).toInt();
        const QDate day = argc > 4 ? QDate::fromString(QString::fromLocal8Bit(argv[4]), "yyyy-MM-dd") : QDate::currentDate();
        QVector<RecordSegment> segs;
        QString err;
        QElapsedTimer t;
        t.start();
        {
            QEventLoop l;
            RecordSearch s;
            QObject::connect(&s, &RecordSearch::finished, [&](const QVector<RecordSegment> &v, const QString &e) {
                segs = v;
                err = e;
                l.quit();
            });
            s.start(d, ch, day, Archive::Source::Device);
            QTimer::singleShot(120000, &l, &QEventLoop::quit);
            l.exec();
        }
        out(QString("поиск %1 за %2 с: отрезков %3%4").arg(day.toString("dd.MM.yyyy")).arg(t.elapsed() / 1000.0, 0, 'f', 1)
                .arg(segs.size()).arg(err.isEmpty() ? QString() : " ошибка: " + err));
        static const char *kinds[] = {"запись", "движение", "тревога", "вручную"};
        for (const auto &s : segs)
            out(QString("  %1 – %2  %3").arg(s.start.toString("HH:mm:ss"), s.end.toString("HH:mm:ss"), kinds[s.kind]));
        QDateTime from = argc > 5 ? QDateTime(day, QTime::fromString(QString::fromLocal8Bit(argv[5]), "HH:mm:ss"))
                                  : (segs.isEmpty() ? QDateTime() : segs.first().start.addSecs(60));
        if (!from.isValid())
            return 0;
        StreamDecoder::Options o;
        o.url = Archive::playbackUrl(d, ch, from, QDateTime(day, QTime(23, 59, 59)), Archive::Source::Device);
        o.playback = true;
        StreamDecoder dec(o);
        dec.addViewer(1);
        for (int i = 0; i < 160; ++i) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        out(QString("воспроизведение с %1: кадров %2, позиция %3 с, %4").arg(from.toString("HH:mm:ss")).arg(dec.seq())
                .arg(dec.position(), 0, 'f', 1).arg(dec.statusText()));
        if (qEnvironmentVariableIsSet("DEVTEST_SNAP")) {
            FramePtr f = dec.latestCpu(nullptr);
            if (f && f->width > 0) {
                SwsContext *sws = sws_getContext(f->width, f->height, AVPixelFormat(f->format), f->width, f->height,
                                                 AV_PIX_FMT_RGB24, SWS_BILINEAR, nullptr, nullptr, nullptr);
                QImage img(f->width, f->height, QImage::Format_RGB888);
                uint8_t *dst[4] = {img.bits(), nullptr, nullptr, nullptr};
                int ds[4] = {int(img.bytesPerLine()), 0, 0, 0};
                if (sws)
                    sws_scale(sws, f->data, f->linesize, 0, f->height, dst, ds);
                sws_freeContext(sws);
                img.save(qEnvironmentVariable("DEVTEST_SNAP"));
            }
        }
        dec.requestStop();
        return 0;
    }
    if (only == "efgrid" && argc > 3) {
        // devtest efgrid <адрес> <канал> [канал…]: каналы EverFocus в одном процессе (общее соединение Live.cgi);
        // каждый следующий канал открывается через 3 с — проверка смены маски на открытом потоке
        QVector<StreamDecoder *> decs;
        for (int a = 3; a < argc; ++a) {
            StreamDecoder::Options o;
            o.url = QString("everfocus://%1/live/%2").arg(QString::fromLocal8Bit(argv[2]), QString::fromLocal8Bit(argv[a]));
            auto *dec = new StreamDecoder(o);
            dec->addViewer(1);
            decs << dec;
            for (int k = 0; k < 60; ++k) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            for (int i = 0; i < decs.size(); ++i)
                out(QString("  открыто %1: канал %2 — %3").arg(decs.size()).arg(QString::fromLocal8Bit(argv[3 + i]))
                        .arg(decs[i]->statusText()));
        }
        if (qEnvironmentVariableIsSet("DEVTEST_SNAP"))
            for (int i = 0; i < decs.size(); ++i) {
                FramePtr f = decs[i]->latestCpu(nullptr);
                if (!f || f->width <= 0)
                    continue;
                SwsContext *sws = sws_getContext(f->width, f->height, AVPixelFormat(f->format), f->width, f->height,
                                                 AV_PIX_FMT_RGB24, SWS_BILINEAR, nullptr, nullptr, nullptr);
                QImage img(f->width, f->height, QImage::Format_RGB888);
                uint8_t *dst[4] = {img.bits(), nullptr, nullptr, nullptr};
                int ds[4] = {int(img.bytesPerLine()), 0, 0, 0};
                if (sws)
                    sws_scale(sws, f->data, f->linesize, 0, f->height, dst, ds);
                sws_freeContext(sws);
                img.save(QString("%1_%2.png").arg(qEnvironmentVariable("DEVTEST_SNAP"), QString::fromLocal8Bit(argv[3 + i])));
            }
        qDeleteAll(decs);
        return 0;
    }
    if (only == "url" && argc > 2) {
        // devtest url <адрес>: проверка, замер и 10 с живого декодирования одного адреса
        const QString url = QString::fromLocal8Bit(argv[2]);
        out("проверка: " + StreamDecoder::probe(url, true, 6000));
        out("замер TCP: " + measureText(url, true));
        StreamDecoder::Options o;
        o.url = url;
        StreamDecoder dec(o);
        dec.addViewer(1);
        dec.setAudioEnabled(true);
        AudioOutput::instance().setSource(&dec);
        for (int i = 0; i < 10; ++i) {
            for (int k = 0; k < 20; ++k) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            if (i == 6)
                out(QString("звук в потоке: %1").arg(dec.hasAudio() ? "есть" : "нет"));
            if (argc > 3 && i == 1)
                dec.startRecording(QString::fromLocal8Bit(argv[3])); // devtest url <адрес> <файл без расширения>
            if (argc > 3 && i == 8)
                dec.stopRecording();
            if (i % 3 == 2 || i == 9)
                out(QString("%1 с: состояние %2, неудач %3: %4").arg(i + 1).arg(int(dec.state())).arg(dec.failures())
                        .arg(dec.statusText()));
        }
        // DEVTEST_SNAP=<файл.png> — сохранить последний кадр (сверка каналов с веб-интерфейсом устройства)
        if (qEnvironmentVariableIsSet("DEVTEST_SNAP")) {
            FramePtr f = dec.latestCpu(nullptr);
            if (f && f->width > 0) {
                SwsContext *sws = sws_getContext(f->width, f->height, AVPixelFormat(f->format), f->width, f->height,
                                                 AV_PIX_FMT_RGB24, SWS_BILINEAR, nullptr, nullptr, nullptr);
                QImage img(f->width, f->height, QImage::Format_RGB888);
                uint8_t *dst[4] = {img.bits(), nullptr, nullptr, nullptr};
                int ds[4] = {int(img.bytesPerLine()), 0, 0, 0};
                if (sws)
                    sws_scale(sws, f->data, f->linesize, 0, f->height, dst, ds);
                sws_freeContext(sws);
                out(QString("кадр %1×%2 → %3").arg(f->width).arg(f->height)
                        .arg(img.save(qEnvironmentVariable("DEVTEST_SNAP")) ? "сохранён" : "не сохранён"));
            } else
                out("кадра нет");
        }
        return 0;
    }
    if (only == "info" && argc > 2) {
        // devtest info <файл>: дорожки и их длительность (по меткам пакетов)
        AVFormatContext *f = nullptr;
        if (avformat_open_input(&f, argv[2], nullptr, nullptr) < 0 || avformat_find_stream_info(f, nullptr) < 0) {
            out("не открылся");
            return 1;
        }
        std::vector<int64_t> first(f->nb_streams, AV_NOPTS_VALUE), last(f->nb_streams, AV_NOPTS_VALUE), cnt(f->nb_streams, 0);
        AVPacket *p = av_packet_alloc();
        while (av_read_frame(f, p) >= 0) {
            const int i = p->stream_index;
            const int64_t us = av_rescale_q(p->pts, f->streams[i]->time_base, AV_TIME_BASE_Q);
            if (first[i] == AV_NOPTS_VALUE) first[i] = us;
            last[i] = us + av_rescale_q(p->duration, f->streams[i]->time_base, AV_TIME_BASE_Q);
            ++cnt[i];
            av_packet_unref(p);
        }
        for (unsigned i = 0; i < f->nb_streams; ++i)
            out(QString("дорожка %1: %2 %3 Гц, пакетов %4, %5–%6 с").arg(i).arg(avcodec_get_name(f->streams[i]->codecpar->codec_id))
                    .arg(f->streams[i]->codecpar->sample_rate).arg(cnt[i]).arg(first[i] / 1e6, 0, 'f', 2).arg(last[i] / 1e6, 0, 'f', 2));
        av_packet_free(&p);
        avformat_close_input(&f);
        return 0;
    }
    if (only == "aud" && argc > 2) {
        // devtest aud <адрес видео>: поиск адреса звука HTTP и замер
        std::atomic<bool> q{false};
        if (qEnvironmentVariableIsSet("AUD_DEBUG"))
            av_log_set_level(AV_LOG_TRACE);
        QElapsedTimer t;
        t.start();
        QString report;
        const QString path = HttpAudio::find(argv[2], q, nullptr, &report);
        out(QString("найдено [%1] за %2 мс; %3").arg(path).arg(t.elapsed()).arg(report));
        return 0;
    }
    if (only == "fp" && argc > 2) {
        // devtest fp <адрес> [порт]: определение производителя по HTTP, как в «Поиске камер»
        HttpFingerprint f;
        QEventLoop l;
        QObject::connect(&f, &HttpFingerprint::identified, [&](const QString &h, const QString &v, const QString &m) {
            out(h + ": производитель [" + v + "] модель [" + m + "]");
            l.quit();
        });
        f.check(argv[2], argc > 3 ? QString(argv[3]).toInt() : 80);
        QTimer::singleShot(30000, &l, &QEventLoop::quit);
        l.exec();
        return 0;
    }
    if (only == "hik" && argc > 3) {
        // devtest hik <адрес> <порт>: поиск записей Hikvision за сегодня и адрес воспроизведения
        DeviceInfo d; d.host = argv[2]; d.httpPort = QString(argv[3]).toInt(); d.vendor = "hikvision"; d.user = "admin"; d.password = "x";
        for (int round = 0; round < 2; ++round) {
            QVector<RecordSegment> segs; QString err; QEventLoop l; RecordSearch s;
            QObject::connect(&s, &RecordSearch::finished, [&](const QVector<RecordSegment> &v, const QString &e) { segs = v; err = e; l.quit(); });
            s.start(d, 1, QDate::currentDate(), Archive::Source::Device);
            QTimer::singleShot(20000, &l, &QEventLoop::quit);
            l.exec();
            for (const auto &g : segs) out(QString("отрезок %1 – %2").arg(g.start.toString("HH:mm:ss"), g.end.toString("HH:mm:ss")));
            if (!err.isEmpty()) out("ошибка: " + err);
            if (!s.warning().isEmpty()) out("предупреждение: " + s.warning());
            const QDateTime t = segs.isEmpty() ? QDateTime(QDate::currentDate(), QTime(12, 0)) : segs.first().start.addSecs(60);
            out("воспроизведение " + t.toString("HH:mm:ss") + ": " + Archive::playbackUrl(d, 1, t, t.addSecs(3600), Archive::Source::Device));
        }
        return 0;
    }
    if (only == "11names") {
        DeviceInfo d; d.host = "127.0.0.11"; d.vendor = "hikvision"; d.user = "admin"; d.password = "Test12345";
        const ProbeResult r = probe(d);
        for (auto it = r.channelNames.begin(); it != r.channelNames.end(); ++it)
            out(QString("канал %1: %2").arg(it.key()).arg(it.value()));
        return 0;
    }
    for (const Case &c : cases) {
        if (!only.isEmpty() && !c.host.endsWith(only))
            continue;
        DeviceInfo d;
        d.host = c.host;
        d.vendor = c.vendor;
        d.user = "admin";
        d.password = qEnvironmentVariable("DEVTEST_PASS", "Test12345");
        d.httpPort = c.httpPort;
        d.channels = 1;
        d.tcp = true;
        const VendorProfile &vp = VendorProfile::byKey(c.vendor);
        if (c.vendor != "auto") {
            d.port = vp.servicePort;
            d.rtspPort = vp.rtspPort;
        }
        out("=== " + c.host + " (" + c.vendor + ")");
        if (c.vendor == "echd") { // «Определить»: список камер getcameras
            const ProbeResult r = probe(d);
            out(QString("  определено: %1, каналов %2 %3").arg(r.ok ? r.model : "НЕТ").arg(r.channels).arg(r.error));
            for (auto it = r.channelNames.begin(); it != r.channelNames.end(); ++it)
                out(QString("    канал %1: %2").arg(it.key()).arg(it.value()));
            if (r.ok)
                applyProbe(d, r);
            // Архив, как его просит страница «Архив»: до конца суток (в будущее) и с начала в разрыве записи
            const QDate today = QDate::currentDate();
            for (const QTime &t : {QTime(1, 30), QTime(5, 0)}) {
                const QDateTime from(today, t), to(today, QTime(23, 59, 59));
                const Trassir::Resolved rr = Trassir::resolve(Archive::playbackUrl(d, 1, from, to, Archive::Source::Device));
                out(QString("  архив с %1 до 23:59:59: %2").arg(t.toString("HH:mm"),
                                                               rr.rtsp.isEmpty() ? "ОШИБКА " + rr.error : maskedUrl(rr.rtsp)));
            }
        }
        if (c.vendor == "auto") {
            const ProbeResult r = probe(d);
            if (r.ok) {
                out(QString("  определено: %1 [%2] %3 %4 %5, каналов %6, http %7 rtsp %8 служ. %9")
                        .arg(r.vendor, r.method, r.manufacturer, r.model, r.type)
                        .arg(r.channels).arg(r.httpPort).arg(r.rtspPort).arg(r.servicePort));
                applyProbe(d, r);
            } else {
                out("  НЕ определено: " + QString(r.error).replace('\n', " | "));
                continue;
            }
            out("  профиль после определения: " + d.vendor);
        }
        const QString main = buildStreamUrl(d, 1, true), sub = buildStreamUrl(d, 1, false);
        out(QString("  основной %1: TCP %2, UDP %3").arg(maskedUrl(main), measureText(main, true), measureText(main, false)));
        if (!sub.isEmpty() && sub != main)
            out(QString("  доп.      %1: TCP %2").arg(maskedUrl(sub), measureText(sub, true)));
        if (d.channels > 1) {
            const QString m4 = buildStreamUrl(d, std::min(4, d.channels), true);
            out(QString("  канал %1: %2 — %3").arg(std::min(4, d.channels)).arg(maskedUrl(m4), measureText(m4, true)));
        }
        out("  " + archiveTest(d));
        if (c.vendor == "auto") {
            out("  " + ptzTest(d));
            if (d.vendor == "hikvision" || d.vendor == "onvif" || d.vendor == "uniview")
                out("  " + eventTest(d));
        }
    }
    out("готово");
    return 0;
}
