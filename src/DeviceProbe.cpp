#include "DeviceProbe.h"
#include "Echd.h"
#include "DeviceStore.h"
#include "Everfocus.h"
#include "Onvif.h"
#include "Trassir.h"
#include "StreamDecoder.h"
#include "Xmeye.h"

#include <QAuthenticator>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QSet>
#include <QXmlStreamReader>
#include <QCoreApplication>
#include <QPointer>
#include <QTcpSocket>
#include <QTimer>

#include <thread>

DeviceProbe::DeviceProbe(QObject *parent) : QObject(parent), nam_(new QNetworkAccessManager(this))
{
    // HTTP Digest / Basic — QNetworkAccessManager сам считает ответ, нам только отдать логин
    connect(nam_, &QNetworkAccessManager::authenticationRequired, this,
            [this](QNetworkReply *rep, QAuthenticator *auth) {
                if (rep->property("authTried").toBool())
                    return; // неверный пароль — не зацикливаемся
                rep->setProperty("authTried", true);
                auth->setUser(user_);
                auth->setPassword(pass_);
            });
}

void DeviceProbe::start(const QString &host, int httpPort, const QString &user, const QString &password,
                        const QString &vendorHint)
{
    host_ = host;
    port_ = httpPort;
    user_ = user;
    pass_ = password;
    hint_ = vendorHint;
    res_ = ProbeResult();
    errors_.clear();
    steps_.clear();
    open_.clear();
    onvifPort_ = 0;
    auto_ = hint_.isEmpty() || hint_ == "auto";
    if (auto_)
        scanPorts();
    else if (hint_ == "xiongmai")
        tryXmeye();
    else if (hint_ == "trassir_server")
        tryTrassir();
    else if (hint_ == "echd")
        tryEchd();
    else if (hint_ == "everfocus")
        tryEverfocus();
    else if (hint_ == "hikvision" || hint_ == "hikvision_old")
        tryHikvision();
    else if (hint_ == "onvif" || hint_ == "custom" || (!hint_.isEmpty() && hint_ != "dahua" && hint_ != "rvi"))
        tryOnvif();
    else
        tryDahua();
}

void DeviceProbe::get(const QString &path, std::function<void(int, const QByteArray &)> cb)
{
    QNetworkRequest req(QUrl(QString("http://%1:%2%3").arg(host_).arg(port_).arg(path)));
    req.setTransferTimeout(6000);
    // Dahua отвергает повторно использованный nonce Digest — на каждый запрос свой менеджер
    auto *nam = new QNetworkAccessManager(this);
    const QString user = user_, pass = pass_;
    connect(nam, &QNetworkAccessManager::authenticationRequired, nam,
            [user, pass](QNetworkReply *r, QAuthenticator *auth) {
                if (r->property("authTried").toBool())
                    return; // неверный пароль — не зацикливаемся
                r->setProperty("authTried", true);
                auth->setUser(user);
                auth->setPassword(pass);
            });
    QNetworkReply *rep = nam->get(req);
    connect(rep, &QNetworkReply::finished, this, [rep, nam, cb] {
        rep->deleteLater();
        nam->deleteLater();
        cb(rep->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(), rep->readAll());
    });
}

// ---------------- EverFocus (Paragon264, Live.cgi API) ----------------

// Веб-интерфейс и Live.cgi — на порту 37777 (у Dahua там закрытый двоичный протокол, HTTP не отвечает).
// register_stream отвечает 32 hex-символами (stream_id) без входа. Модель — realm Digest веб-интерфейса
// («EPARA264-32X4»), число каналов — из неё.
void DeviceProbe::tryEverfocus()
{
    emit progress(tr("Опрос EverFocus (Live.cgi)…"));
    const int port = open_.contains(Everfocus::kPort) || servicePort_ <= 0 ? Everfocus::kPort : servicePort_;
    auto *nam = new QNetworkAccessManager(this); // без логина: нужен только ответ и заголовок 401
    auto request = [nam, this, port](const QString &path) {
        QNetworkRequest req(QUrl(QString("http://%1:%2%3").arg(host_).arg(port).arg(path)));
        req.setTransferTimeout(5000);
        return nam->get(req);
    };
    QNetworkReply *rep = request("/Live.cgi?cmd=register_stream");
    connect(rep, &QNetworkReply::finished, this, [this, rep, nam, port, request] {
        rep->deleteLater();
        static const QRegularExpression hex32("^[0-9a-fA-F]{32}$");
        const int http = rep->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (http != 200 || !hex32.match(QString::fromLatin1(rep->readAll()).trimmed()).hasMatch()) {
            nam->deleteLater();
            errors_ << tr("EverFocus Live.cgi не ответил (порт %1)").arg(port);
            if (auto_)
                nextStep();
            else
                tryDahua();
            return;
        }
        QNetworkReply *root = request("/");
        connect(root, &QNetworkReply::finished, this, [this, root, nam, port] {
            root->deleteLater();
            nam->deleteLater();
            static const QRegularExpression realmRe("realm=\"([^\"]+)\"");
            const QString realm = realmRe.match(QString::fromLatin1(root->rawHeader("WWW-Authenticate"))).captured(1);
            static const QRegularExpression chRe("(\\d+)X\\d*$", QRegularExpression::CaseInsensitiveOption);
            const int ch = chRe.match(realm).captured(1).toInt();
            res_.vendor = "everfocus";
            res_.manufacturer = "EverFocus";
            res_.method = "EverFocus Live.cgi";
            res_.model = realm.isEmpty() ? QStringLiteral("Paragon264") : realm;
            res_.type = "DVR";
            res_.channels = ch > 0 && ch <= 32 ? ch : 16;
            res_.servicePort = port;
            res_.ok = true;
            done();
        });
    });
}

// ---------------- Dahua (CGI) ----------------

static QString kv(const QByteArray &data, const QString &key)
{
    for (const QByteArray &line : data.split('\n')) {
        const QString l = QString::fromUtf8(line).trimmed();
        if (l.startsWith(key + "="))
            return l.mid(key.size() + 1);
    }
    return QString();
}

void DeviceProbe::tryDahua()
{
    emit progress(tr("Опрос Dahua API…"));
    // getDeviceType / getSerialNo работают и на старых прошивках, и под ограниченной учётной записью
    get("/cgi-bin/magicBox.cgi?action=getDeviceType", [this](int http, const QByteArray &d) {
        if (http != 200 || !d.contains("type=")) {
            errors_ << (http == 401 ? tr("Dahua API: неверный логин/пароль") : tr("Dahua API недоступен (%1)").arg(http));
            if (auto_)
                nextStep();
            else if (hint_ == "dahua" || hint_ == "rvi")
                tryHikvision();
            else
                tryOnvif();
            return;
        }
        res_.vendor = "dahua";
        res_.httpPort = port_;
        res_.manufacturer = "Dahua";
        res_.method = "Dahua HTTP API";
        res_.model = kv(d, "type");
        get("/cgi-bin/magicBox.cgi?action=getSerialNo", [this](int, const QByteArray &d) {
        res_.serial = kv(d, "sn");
        get("/cgi-bin/magicBox.cgi?action=getDeviceClass", [this](int, const QByteArray &d) {
        res_.type = kv(d, "class").toUpper();
        get("/cgi-bin/magicBox.cgi?action=getSoftwareVersion", [this](int, const QByteArray &d) {
            res_.firmware = kv(d, "version").section(',', 0, 0);
            // Названия каналов: table.ChannelTitle[N].Name=...
            get("/cgi-bin/configManager.cgi?action=getConfig&name=ChannelTitle", [this](int http, const QByteArray &d) {
                static const QRegularExpression re("ChannelTitle\\[(\\d+)\\]\\.Name=(.*)");
                int maxIdx = -1;
                if (http == 200) {
                    for (const QByteArray &line : d.split('\n')) {
                        const auto m = re.match(QString::fromUtf8(line).trimmed());
                        if (m.hasMatch()) {
                            const int idx = m.captured(1).toInt();
                            maxIdx = std::max(maxIdx, idx);
                            const QString name = m.captured(2).trimmed();
                            if (!name.isEmpty())
                                res_.channelNames.insert(idx + 1, name);
                        }
                    }
                }
                res_.channels = maxIdx + 1;
                const QString m = res_.model.toUpper() + " " + res_.type;
                const auto finishType = [this, m] {
                    if (m.contains("NVR"))
                        res_.type = "NVR";
                    else if (m.contains("XVR") || m.contains("HCVR") || m.contains("DVR"))
                        res_.type = "DVR";
                    else
                        res_.type = res_.channels > 1 ? "NVR" : "IPC";
                    if (res_.channels <= 0)
                        res_.channels = 1;
                    // Одноканальной камере не нужно имя канала — оно же имя устройства
                    res_.ok = true;
                    done();
                };
                if (res_.channels > 0) {
                    finishType();
                } else {
                    get("/cgi-bin/devVideoInput.cgi?action=getCollect", [this, finishType](int, const QByteArray &d) {
                        res_.channels = kv(d, "result").toInt();
                        finishType();
                    });
                }
            });
        });
        });
        });
    });
}

// ---------------- Hikvision (ISAPI) ----------------

static QString xmlText(const QByteArray &xml, const QString &name)
{
    QXmlStreamReader r(xml);
    while (!r.atEnd())
        if (r.readNext() == QXmlStreamReader::StartElement && r.name() == name)
            return r.readElementText().trimmed();
    return QString();
}

void DeviceProbe::tryHikvision()
{
    emit progress(tr("Опрос Hikvision ISAPI…"));
    get("/ISAPI/System/deviceInfo", [this](int http, const QByteArray &d) {
        if (http != 200 || !d.contains("<DeviceInfo")) {
            errors_ << (http == 401 ? tr("Hikvision ISAPI: неверный логин/пароль")
                                    : tr("Hikvision ISAPI недоступен (%1)").arg(http));
            if (auto_)
                nextStep();
            else
                tryOnvif();
            return;
        }
        res_.vendor = "hikvision";
        res_.httpPort = port_;
        res_.manufacturer = "Hikvision";
        res_.method = "Hikvision ISAPI";
        res_.model = xmlText(d, "model");
        res_.serial = xmlText(d, "serialNumber");
        res_.firmware = xmlText(d, "firmwareVersion");
        const QString devType = xmlText(d, "deviceType").toUpper();
        // Каналы: StreamingChannel id = 101, 102, 201… — канал = id / 100
        get("/ISAPI/Streaming/channels", [this, devType](int, const QByteArray &d) {
            QXmlStreamReader r(d);
            QSet<int> chans;
            int curCh = 0;
            while (!r.atEnd()) {
                r.readNext();
                if (!r.isStartElement())
                    continue;
                if (r.name() == QLatin1String("id")) {
                    curCh = r.readElementText().toInt() / 100;
                    if (curCh > 0)
                        chans.insert(curCh);
                } else if (r.name() == QLatin1String("channelName") && curCh > 0) {
                    const QString n = r.readElementText().trimmed();
                    if (!n.isEmpty() && !res_.channelNames.contains(curCh))
                        res_.channelNames.insert(curCh, n);
                }
            }
            int maxCh = 0;
            for (int c : chans)
                maxCh = std::max(maxCh, c);
            res_.channels = std::max(1, maxCh);
            res_.type = devType.contains("NVR") ? "NVR" : devType.contains("DVR") ? "DVR"
                        : res_.channels > 1 ? "NVR" : "IPC";
            if (res_.type != "NVR") {
                res_.ok = true;
                done();
                return;
            }
            // NVR: в списке потоков у IP-каналов часто имя вида «301»; настоящее имя камеры — в InputProxy
            get("/ISAPI/ContentMgmt/InputProxy/channels", [this](int http, const QByteArray &d) {
                if (http == 200) {
                    static const QRegularExpression block("<InputProxyChannel[^>]*>(.*?)</InputProxyChannel>",
                                                          QRegularExpression::DotMatchesEverythingOption);
                    static const QRegularExpression idRe("<id>(\\d+)</id>"), nameRe("<name>([^<]*)</name>");
                    static const QRegularExpression digits("^\\d*$");
                    auto it = block.globalMatch(QString::fromUtf8(d));
                    while (it.hasNext()) {
                        const QString b = it.next().captured(1);
                        const int id = idRe.match(b).captured(1).toInt();
                        const QString name = nameRe.match(b).captured(1).trimmed();
                        if (id <= 0 || name.isEmpty())
                            continue;
                        if (digits.match(res_.channelNames.value(id)).hasMatch())
                            res_.channelNames.insert(id, name);
                        res_.channels = std::max(res_.channels, id);
                    }
                }
                res_.ok = true;
                done();
            });
        });
    });
}

// ---------------- ONVIF ----------------

void DeviceProbe::tryOnvif()
{
    emit progress(tr("Опрос ONVIF…"));
    auto *c = new OnvifClient(this);
    connect(c, &OnvifClient::finished, this, [this, c](const OnvifResult &r) {
        c->deleteLater();
        if (!r.ok) {
            errors_ << (onvifPort_ ? tr("ONVIF (порт %1): %2").arg(onvifPort_).arg(r.error) : r.error);
            if (auto_) {
                nextStep();
                return;
            }
            res_.ok = false;
            res_.error = errors_.join("\n");
            done();
            return;
        }
        res_.vendor = "onvif";
        res_.httpPort = onvifPort_ ? onvifPort_ : port_;
        res_.method = "ONVIF";
        res_.manufacturer = r.manufacturer;
        res_.model = r.model;
        res_.serial = r.serial;
        res_.firmware = r.firmware;
        res_.onvifUris = r.channels;
        res_.channels = r.channels.size();
        res_.type = res_.channels > 1 ? "NVR" : "IPC";
        res_.ok = true;
        done();
    });
    c->query(host_, onvifPort_ ? onvifPort_ : port_, user_, pass_);
}

// ---------------- XMeye / Xiongmai (DVRIP) ----------------

void DeviceProbe::tryXmeye()
{
    emit progress(tr("Опрос XMeye (DVRIP)…"));
    const int port = servicePort_ > 0 && servicePort_ != 37777 && servicePort_ != 8000 ? servicePort_ : Xmeye::kPort;
    QPointer<DeviceProbe> self(this);
    const QString host = host_, user = user_, pass = pass_;
    std::thread([self, host, port, user, pass] {
        const Xmeye::Info info = Xmeye::probe(host, port, user, pass); // блокирующий — не в потоке интерфейса
        QMetaObject::invokeMethod(qApp, [self, info, port] {
            if (!self)
                return;
            if (!info.ok) {
                self->errors_ << tr("XMeye (порт %1): %2").arg(port).arg(info.error);
                if (self->auto_)
                    self->nextStep();
                else
                    self->tryOnvif(); // у части прошивок DVRIP закрыт, но есть ONVIF
                return;
            }
            ProbeResult &r = self->res_;
            r.ok = true;
            r.vendor = "xiongmai";
            r.manufacturer = "Xiongmai (XMeye)";
            r.method = "XMeye DVRIP";
            r.model = info.model;
            r.serial = info.serial;
            r.firmware = info.firmware;
            r.servicePort = port;
            r.channels = std::max(1, info.channels);
            for (int i = 0; i < info.channelNames.size(); ++i)
                if (!info.channelNames[i].trimmed().isEmpty())
                    r.channelNames.insert(i + 1, info.channelNames[i].trimmed());
            const QString t = (info.deviceType + " " + info.model).toUpper();
            r.type = t.contains("NVR") ? "NVR" : t.contains("DVR") || t.contains("XVR") || t.contains("HVR") ? "DVR"
                     : r.channels > 1 ? "NVR" : "IPC";
            self->done();
        });
    }).detach();
}

// ---------------- Подбор адреса RTSP (камеры без API: Raysharp, Beward, Reolink…) ----------------

void DeviceProbe::tryRtspGuess()
{
    emit progress(tr("Подбор адреса видеопотока…"));
    // Популярные первыми; при неверном пароле — сразу стоп (несколько неверных входов блокируют учётную запись)
    const QStringList order{"hikvision", "dahua", "xiongmai", "uniview", "raysharp", "tvt", "tvt_nvr", "milesight",
                            "reolink", "tplink", "tplink_nvr", "hikvision_old", "hanwha", "hanwha_nvr", "milesight_nvr",
                            "axis", "vivotek", "bosch", "beward", "beward_b", "activecam", "polyvision", "satvision",
                            "optimus_p", "trassir", "pelco", "grandstream", "foscam", "vstarcam", "hichip"};
    struct Try {
        QString profile; // пусто — общий адрес (профиль «Другая»)
        QString url;     // с логином — для проверки
        QString main, sub; // для профиля «Другая»: без логина
    };
    QVector<Try> tries;
    for (const QString &key : order) {
        const VendorProfile &vp = VendorProfile::byKey(key);
        if (vp.key != key || vp.mainPath.isEmpty())
            continue;
        DeviceInfo d;
        d.vendor = key;
        d.host = host_;
        d.user = user_;
        d.password = pass_;
        d.rtspPort = open_.contains(vp.rtspPort) ? vp.rtspPort : open_.contains(554) ? 554 : vp.rtspPort;
        if (!open_.contains(d.rtspPort))
            continue;
        tries.push_back({key, buildStreamUrl(d, 1, true), QString(), QString()});
    }
    // Общие адреса без своего профиля — самые частые в базе адресов iSpy (по числу марок, где адрес встречается;
    // база собрана пользователями, поэтому только распространённые) и OEM-камер «Xiaomi» (Anits). Пара — доп. поток.
    static const QVector<QPair<QString, QString>> generic{
        {"/ch0_0.h264", "/ch0_1.h264"}, // в т. ч. камеры Xiaomi / Yi со сторонней прошивкой yi-hack
        {"/h264_stream", ""},
        {"/cam1/h264", ""},
        {"/live/ch0", ""},
        {"/ucast/11", "/ucast/12"},
        {"/onvif1", "/onvif2"},
        {"/live.sdp", ""},
        {"/live0.264", "/live1.264"},
        {"/cam1/onvif-h264", ""},
        {"/mpeg4", ""},
        {"/cam1/mpeg4", ""},
        {"/video.mp4", ""},
        {"/live/mpeg4", ""},
        {"/live/h264", ""},
        {"/ch01.264", ""},
        {"/live/av0", "/live/av1"},
        {"/1/h264major", "/1/h264minor"},
        {"/media/video1", "/media/video2"},
        {"/ipcam.sdp", ""},
        {"/img/video.sav", ""},
        {"/ch0.h264", ""},
        {"/cgi-bin/rtspStreamOvf/0", "/cgi-bin/rtspStreamOvf/1"},
        {"/streaming/channels/0", ""},
        {"/", ""}, // корень: часть камер отдаёт поток по нему
    };
    QVector<int> gports;
    for (int p : {554, 8554, 10554})
        if (open_.contains(p))
            gports << p;
    for (int port : gports)
        for (const auto &g : generic) {
            DeviceInfo d;
            d.vendor = "custom";
            d.host = host_;
            d.user = user_;
            d.password = pass_;
            const QString base = QString("rtsp://%1:%2").arg(host_).arg(port);
            d.customMain = base + g.first;
            tries.push_back({QString(), buildStreamUrl(d, 1, true), d.customMain, g.second.isEmpty() ? QString() : base + g.second});
        }
    QPointer<DeviceProbe> self(this);
    std::thread([self, tries] {
        Try found;
        QString info, err;
        bool ok = false;
        for (const auto &t : tries) {
            const QString r = StreamDecoder::probe(t.url, true, 4000);
            if (r.startsWith("OK")) {
                found = t;
                info = r;
                ok = true;
                break;
            }
            if (r.contains("401") || r.contains("Unauthorized", Qt::CaseInsensitive)) {
                err = tr("RTSP: неверный логин или пароль");
                break;
            }
        }
        QMetaObject::invokeMethod(qApp, [self, found, ok, info, err] {
            if (!self)
                return;
            if (!ok) {
                self->errors_ << (err.isEmpty() ? tr("RTSP: ни один известный адрес потока не подошёл") : err);
                self->nextStep();
                return;
            }
            ProbeResult &r = self->res_;
            r.ok = true;
            r.method = tr("подбор адреса RTSP");
            r.model = info.mid(4);
            r.type = "IPC";
            r.channels = 1;
            if (found.profile.isEmpty()) { // общий адрес — профиль «Другая» с найденными адресами
                r.vendor = "custom";
                r.manufacturer = tr("Камера RTSP");
                r.streamUrl = found.main;
                r.streamSubUrl = found.sub;
                r.rtspPort = QUrl(found.main).port(554);
            } else {
                r.vendor = found.profile;
                r.manufacturer = VendorProfile::byKey(found.profile).name;
            }
            self->done();
        });
    }).detach();
}

void DeviceProbe::tryHttpMjpeg()
{
    emit progress(tr("Подбор адреса MJPEG (HTTP)…"));
    // Адреса старых камер (TRENDnet, D-Link, Foscam старых серий и т. п.); при неверном пароле — сразу стоп
    const QStringList paths{"/cgi/mjpg/mjpg.cgi", "/video.cgi", "/mjpeg.cgi", "/cgi/mjpg/mjpeg.cgi", "/videostream.cgi",
                            "/video.mjpg", "/mjpg/video.mjpg"};
    QVector<int> ports;
    for (int p : {port_, 80, 8080, 88})
        if (open_.contains(p) && !ports.contains(p))
            ports << p;
    QVector<QString> tries;
    for (int p : ports)
        for (const QString &path : paths)
            tries << QString("http://%1:%2%3").arg(host_).arg(p).arg(path);
    const QString user = user_, pass = pass_;
    QPointer<DeviceProbe> self(this);
    std::thread([self, tries, user, pass] {
        QString found, info, err;
        for (const QString &t : tries) {
            QUrl u(t);
            if (!user.isEmpty()) {
                u.setUserName(user);
                u.setPassword(pass);
            }
            const QString r = StreamDecoder::probe(u.toString(QUrl::FullyEncoded), true, 4000);
            if (r.startsWith("OK")) {
                found = t;
                info = r;
                break;
            }
            if (r.contains("401") || r.contains("Unauthorized", Qt::CaseInsensitive)) {
                err = tr("HTTP: неверный логин или пароль");
                break;
            }
        }
        QMetaObject::invokeMethod(qApp, [self, found, info, err] {
            if (!self)
                return;
            if (found.isEmpty()) {
                self->errors_ << (err.isEmpty() ? tr("MJPEG по HTTP: ни один известный адрес не подошёл") : err);
                self->nextStep();
                return;
            }
            ProbeResult &r = self->res_;
            r.ok = true;
            r.vendor = "custom";
            r.streamUrl = found;
            r.manufacturer = tr("Камера MJPEG");
            r.method = tr("подбор адреса MJPEG по HTTP");
            r.model = info.mid(4);
            r.type = "IPC";
            r.channels = 1;
            r.httpPort = QUrl(found).port(80);
            r.rtspPort = r.httpPort; // видео идёт по HTTP: по этому порту и проверяется «в сети»
            self->done();
        });
    }).detach();
}

// ---------------- Автоопределение: открытые порты → порядок опроса ----------------

void DeviceProbe::scanPorts()
{
    emit progress(tr("Проверка портов устройства…"));
    QList<int> ports{port_, 80, 8080, 8899, 2020, 88, Xmeye::kPort, 37777, 8000, 554, 10554, 8554, 555};
    if (servicePort_ > 0)
        ports << servicePort_;
    QSet<int> uniq;
    auto *left = new int(0);
    auto finishOne = [this, left] {
        if (--*left > 0)
            return;
        delete left;
        // Порядок опроса: служебные порты производителей, затем HTTP API, затем ONVIF на открытых портах
        if (open_.contains(37777))
            steps_ << "everfocus" << "dahua";  // EverFocus проверяем перед Dahua на порту 37777
        if (open_.contains(8000))
            steps_ << "hik";
        if (open_.contains(Xmeye::kPort) || (servicePort_ > 0 && open_.contains(servicePort_) &&
                                              servicePort_ != 37777 && servicePort_ != 8000))
            steps_ << "xmeye";
        if (open_.contains(port_)) {
            if (!steps_.contains("dahua"))
                steps_ << "dahua";
            if (!steps_.contains("hik"))
                steps_ << "hik";
        }
        for (int p : {port_, 8899, 80, 8080, 2020, 88})
            if (open_.contains(p) && !steps_.contains(QString("onvif:%1").arg(p)))
                steps_ << QString("onvif:%1").arg(p);
        if (steps_.isEmpty()) // порты не ответили (фильтр?) — всё равно попробовать обычный порядок
            steps_ << "dahua" << "hik" << "xmeye" << QString("onvif:%1").arg(port_);
        for (int p : {554, 10554, 8554, 88})
            if (open_.contains(p)) {
                steps_ << "rtsp"; // последним — подбор адреса потока
                break;
            }
        for (int p : {port_, 80, 8080, 88})
            if (open_.contains(p)) {
                steps_ << "mjpeg"; // и совсем последним — MJPEG по HTTP (старые камеры без RTSP и ONVIF)
                break;
            }
        nextStep();
    };
    for (int p : ports) {
        if (p <= 0 || uniq.contains(p))
            continue;
        uniq.insert(p);
        ++*left;
        auto *s = new QTcpSocket(this);
        auto *t = new QTimer(s);
        t->setSingleShot(true);
        auto end = [s, finishOne](bool ok, int port, DeviceProbe *self) {
            if (s->property("done").toBool())
                return;
            s->setProperty("done", true);
            if (ok)
                self->open_.insert(port);
            s->abort();
            s->deleteLater();
            finishOne();
        };
        connect(s, &QTcpSocket::connected, this, [this, end, p] { end(true, p, this); });
        connect(s, &QAbstractSocket::errorOccurred, this, [this, end, p] { end(false, p, this); });
        connect(t, &QTimer::timeout, this, [this, end, p] { end(false, p, this); });
        t->start(1500);
        s->connectToHost(host_, quint16(p));
    }
    if (*left == 0) {
        *left = 1;
        finishOne();
    }
}

void DeviceProbe::nextStep()
{
    // Неверный логин/пароль: дальше не пробуем — каждая попытка считается устройством, а после 5–7 неверных
    // входов Hikvision, XMeye и др. блокируют учётную запись
    if (!errors_.isEmpty() && errors_.last().contains(QStringLiteral("неверный"), Qt::CaseInsensitive) && !steps_.isEmpty()) {
        steps_.clear();
        errors_ << tr("Проверки остановлены после неверного пароля, чтобы устройство не заблокировало учётную запись.");
    }
    if (steps_.isEmpty()) {
        res_.ok = false;
        res_.error = errors_.isEmpty() ? tr("Устройство не ответило ни по одному протоколу") : errors_.join("\n");
        done();
        return;
    }
    const QString s = steps_.takeFirst();
    if (s == "everfocus")
        tryEverfocus();
    else if (s == "dahua")
        tryDahua();
    else if (s == "hik")
        tryHikvision();
    else if (s == "xmeye")
        tryXmeye();
    else if (s == "rtsp")
        tryRtspGuess();
    else if (s == "mjpeg")
        tryHttpMjpeg();
    else if (s.startsWith("onvif:")) {
        onvifPort_ = s.mid(6).toInt();
        tryOnvif();
    }
}

// ---------------- TRASSIR Server (SDK) ----------------

void DeviceProbe::tryTrassir()
{
    emit progress(tr("Опрос TRASSIR SDK…"));
    DeviceInfo d;
    d.vendor = "trassir_server";
    d.host = host_;
    d.httpPort = port_;
    d.user = user_;
    d.password = pass_;
    d.trustSelfSigned = trust_;
    QPointer<DeviceProbe> self(this);
    std::thread([self, d] {
        const Trassir::ChannelList list = Trassir::channels(d); // блокирующий HTTPS — не в потоке интерфейса
        QMetaObject::invokeMethod(qApp, [self, list] {
            if (!self)
                return;
            if (list.names.isEmpty()) {
                self->res_.ok = false;
                self->res_.error = list.error;
                self->done();
                return;
            }
            self->res_.ok = true;
            self->res_.vendor = "trassir_server";
            self->res_.manufacturer = "TRASSIR (DSSL)";
            self->res_.model = "TRASSIR Server";
            self->res_.method = "TRASSIR SDK";
            self->res_.type = "NVR";
            self->res_.channels = list.names.size();
            for (int i = 0; i < list.names.size(); ++i)
                if (!list.names[i].isEmpty())
                    self->res_.channelNames.insert(i + 1, list.names[i]);
            self->done();
        });
    }).detach();
}

// Сервер ЕЦХД (2-й тип): список камер getcameras — число каналов и их имена
void DeviceProbe::tryEchd()
{
    emit progress(tr("Опрос API ЕЦХД (getcameras)…"));
    DeviceInfo d;
    d.vendor = "echd";
    d.host = host_;
    d.httpPort = port_;
    d.user = user_;
    d.password = pass_;
    QPointer<DeviceProbe> self(this);
    std::thread([self, d] {
        QString err;
        const QVector<Echd::Camera> cams = Echd::cameras(d, &err); // блокирующий HTTP — не в потоке интерфейса
        QMetaObject::invokeMethod(qApp, [self, cams, err] {
            if (!self)
                return;
            if (cams.isEmpty()) {
                self->res_.ok = false;
                self->res_.error = err;
                self->done();
                return;
            }
            ProbeResult &r = self->res_;
            r.ok = true;
            r.vendor = "echd";
            r.manufacturer = tr("Сервер ЕЦХД");
            r.model = tr("API ЕЦХД, камер: %1").arg(cams.size());
            r.method = tr("API ЕЦХД (getcameras)");
            r.type = "NVR";
            // Каналы: по полю channel, если номера есть и не повторяются, иначе по порядку
            QSet<int> chans;
            bool byChannel = true;
            for (const auto &c : cams) {
                if (c.channel <= 0 || chans.contains(c.channel))
                    byChannel = false;
                chans.insert(c.channel);
            }
            int maxCh = 0;
            for (int i = 0; i < cams.size(); ++i) {
                const int ch = byChannel ? cams[i].channel : i + 1;
                maxCh = std::max(maxCh, ch);
                if (!cams[i].name.isEmpty())
                    r.channelNames.insert(ch, cams[i].name);
            }
            r.channels = maxCh;
            self->done();
        });
    }).detach();
}

// =================== Применение результата и очередь ===================

QString onvifVendorProfile(const ProbeResult &r)
{
    static const QRegularExpression unv("uniview|uniarch|\\bunv\\b", QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression vigi("tp-?link|vigi", QRegularExpression::CaseInsensitiveOption);
    const QString who = r.manufacturer + " " + r.model;
    if (who.contains("tiandy", Qt::CaseInsensitive) || r.model.trimmed().startsWith("TC-R", Qt::CaseInsensitive))
        return "tiandy";
    if (r.manufacturer.contains("hikvision", Qt::CaseInsensitive))
        return "hikvision";
    if (unv.match(r.manufacturer).hasMatch())
        return "uniview";
    if (r.model.trimmed().compare(QStringLiteral("C6F0SgZ3N0P6L2"), Qt::CaseInsensitive) == 0)
        return "hichip";
    if (vigi.match(who).hasMatch() && (r.type == "NVR" || r.model.contains("NVR", Qt::CaseInsensitive)))
        return "tplink_nvr";
    return QString();
}

void applyProbe(DeviceInfo &d, const ProbeResult &r)
{
    if (!r.ok)
        return;
    if (!r.model.isEmpty())
        d.model = r.model;
    if (!r.serial.isEmpty())
        d.serial = r.serial;
    if (!r.firmware.isEmpty())
        d.firmware = r.firmware;
    if (!r.type.isEmpty())
        d.type = r.type;
    if (r.channels > 0)
        d.channels = r.channels;
    if (r.httpPort > 0)
        d.httpPort = r.httpPort;
    if (r.rtspPort > 0)
        d.rtspPort = r.rtspPort;
    if (r.servicePort > 0)
        d.port = r.servicePort;
    if (r.vendor == "xiongmai" && d.vendor != "xiongmai") // DVRIP ответил — это XMeye, что бы ни было выбрано
        d.vendor = "xiongmai";
    if (r.vendor == "everfocus") // Live.cgi ответил — EverFocus, даже если по порту 37777 угадан Dahua
        d.vendor = "everfocus";
    if (d.vendor == "auto" && !r.vendor.isEmpty() && r.vendor != "onvif") // подбор RTSP / родной API
        d.vendor = r.vendor;
    d.firstChannel = 1;
    // Имена каналов нужны только у регистраторов; у камеры имя — это имя устройства
    if (d.channels > 1)
        d.channelNames = r.channelNames;
    if (r.vendor == "custom" && !r.streamUrl.isEmpty()) { // подбор MJPEG по HTTP: адрес потока — в профиль «Другая»
        d.vendor = "custom";
        d.customMain = r.streamUrl;
        d.customSub = r.streamSubUrl;
        if (!r.streamSubUrl.isEmpty() || r.streamUrl.startsWith("rtsp://"))
            d.rtspPort = QUrl(r.streamUrl).port(554);
        return;
    }
    if (r.vendor == "onvif") {
        d.onvifUris = r.onvifUris;
        // Для известных моделей выбираем профиль с поддержкой архива.
        const QString own = onvifVendorProfile(r);
        if (d.vendor == "dlink_942l" && own == "hikvision") {
            d.vendor = own;
            if (r.servicePort <= 0)
                d.port = VendorProfile::byKey(own).servicePort;
        } else if ((d.vendor == "onvif" || d.vendor == "custom" || d.vendor == "auto" || d.vendor.isEmpty()) && !own.isEmpty())
            d.vendor = own;
        // Профиль производителя неизвестен — берём адреса из ONVIF
        else if (d.vendor == "onvif" || d.vendor == "custom" || d.vendor == "auto" || d.vendor.isEmpty())
            d.vendor = "onvif";
    } else if (!r.vendor.isEmpty() && (d.vendor == "onvif" || d.vendor == "custom" || d.vendor == "auto")) {
        d.vendor = r.vendor;
    } else if (r.vendor == "hikvision" && (d.vendor == "dahua" || d.vendor == "dlink_942l")) {
        d.vendor = "hikvision";
        if (d.port == 37777 || (d.port == 80 && r.servicePort <= 0))
            d.port = 8000;
    } else if (r.vendor == "dahua" && d.vendor == "hikvision") {
        d.vendor = "dahua";
        if (d.port == 8000)
            d.port = 37777;
    }
}

ProbeQueue::ProbeQueue(DeviceStore *store, QObject *parent) : QObject(parent), store_(store) {}

void ProbeQueue::enqueue(const QVector<QString> &ids)
{
    for (const auto &id : ids)
        if (!queue_.contains(id))
            queue_.push_back(id);
    pump();
}

void ProbeQueue::pump()
{
    while (running_ < 6 && !queue_.isEmpty()) {
        const QString id = queue_.takeFirst();
        const DeviceInfo *d = store_->device(id);
        if (!d)
            continue;
        ++running_;
        auto *p = new DeviceProbe(this);
        connect(p, &DeviceProbe::finished, this, [this, p, id](const ProbeResult &r) {
            p->deleteLater();
            --running_;
            if (const DeviceInfo *cur = store_->device(id)) {
                if (r.ok) {
                    DeviceInfo upd = *cur;
                    applyProbe(upd, r);
                    store_->updateDevice(upd);
                }
            }
            emit progress(pending());
            pump();
        });
        p->setTrustSelfSigned(d->trustSelfSigned);
        p->setServicePort(d->port);
        p->start(d->host, d->httpPort, d->user, d->password, d->vendor);
    }
    emit progress(pending());
}

void DeviceProbe::done()
{
    if (!res_.ok && res_.error.isEmpty())
        res_.error = errors_.join("\n");
    if (res_.ok && auto_) {
        // Порты по найденным открытым: RTSP — сначала обычный порт производителя
        const VendorProfile &vp = VendorProfile::byKey(res_.vendor);
        for (int p : {vp.rtspPort, 554, 10554, 8554, 555, 88})
            if (p > 0 && open_.contains(p)) {
                res_.rtspPort = p;
                break;
            }
        if (res_.servicePort == 0 && vp.servicePort > 0 && open_.contains(vp.servicePort))
            res_.servicePort = vp.servicePort;
    }
    emit finished(res_);
}
