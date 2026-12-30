#include "Ptz.h"
#include "RemoteSession.h"
#include <QJsonDocument>
#include "Onvif.h"
#include "XiaomiBridge.h"

#include <QAuthenticator>
#include <QHash>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkProxy>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QUrl>
#include <QXmlStreamReader>

#include <algorithm>

namespace {

QHash<QString, int> &knownCache()
{
    static QHash<QString, int> c;
    return c;
}

const char *kPtzNs = "http://www.onvif.org/ver20/ptz/wsdl";
const char *kSchemaNs = "http://www.onvif.org/ver10/schema";

// XAddr службы из GetCapabilities: <tt:PTZ><tt:XAddr>…</tt:XAddr></tt:PTZ>
QString capsXAddr(const QByteArray &xml, const QString &section)
{
    QXmlStreamReader r(xml);
    int depthIn = -1, depth = 0;
    while (!r.atEnd()) {
        const auto t = r.readNext();
        if (t == QXmlStreamReader::StartElement) {
            ++depth;
            if (depthIn < 0 && r.name() == section)
                depthIn = depth;
            else if (depthIn > 0 && r.name() == QLatin1String("XAddr"))
                return r.readElementText().trimmed();
        } else if (t == QXmlStreamReader::EndElement) {
            if (depth == depthIn)
                depthIn = -1;
            --depth;
        }
    }
    return {};
}

int clampSpeed(int s) { return std::clamp(s, 1, 8); }

} // namespace

int PtzClient::known(const QString &camId) { return knownCache().value(camId, -1); }

PtzClient::PtzClient(const DeviceInfo &dev, int channel, QObject *parent)
    : QObject(parent), dev_(dev), channel_(channel), camId_(channelId(dev.id, channel))
{
    if (dev.vendor == "dahua")
        kind_ = Kind::Dahua;
    else if (dev.vendor.startsWith("hikvision"))
        kind_ = Kind::Hik;
    else if (dev.vendor == "xiaomi")
        kind_ = Kind::Xiaomi;
    else
        kind_ = Kind::Onvif;
}

PtzClient::~PtzClient() = default;

QString PtzClient::kindName() const
{
    switch (kind_) {
    case Kind::Dahua: return QStringLiteral("Dahua CGI");
    case Kind::Hik: return QStringLiteral("Hikvision ISAPI");
    case Kind::Onvif: return QStringLiteral("ONVIF");
    case Kind::Xiaomi: return QStringLiteral("Xiaomi Mi Home");
    default: return QString();
    }
}

// ---------- HTTP с Digest: свой менеджер на запрос (Dahua не принимает повторный nonce) ----------
void PtzClient::http(const QByteArray &verb, const QString &path, const QByteArray &body, Reply cb)
{
    QNetworkRequest req(QUrl(QString("http://%1:%2%3").arg(dev_.host).arg(dev_.httpPort).arg(path)));
    req.setTransferTimeout(6000);
    auto *nam = new QNetworkAccessManager(this);
    const QString user = dev_.user, pass = dev_.password;
    connect(nam, &QNetworkAccessManager::authenticationRequired, nam, [user, pass](QNetworkReply *r, QAuthenticator *a) {
        if (r->property("authTried").toBool())
            return; // неверный пароль — не повторяем (иначе устройство заблокирует учётную запись)
        r->setProperty("authTried", true);
        a->setUser(user);
        a->setPassword(pass);
    });
    QNetworkReply *rep;
    if (verb == "GET") {
        rep = nam->get(req);
    } else {
        req.setHeader(QNetworkRequest::ContentTypeHeader, "application/xml");
        rep = nam->sendCustomRequest(req, verb, body);
    }
    connect(rep, &QNetworkReply::finished, this, [rep, nam, cb] {
        rep->deleteLater();
        nam->deleteLater();
        int code = rep->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (code == 0)
            code = -1;
        cb(code, rep->readAll());
    });
}

// ---------- Очередь команд ----------
void PtzClient::enqueue(std::function<void()> cmd, bool isMove)
{
    if (isMove && pendingMoveIdx_ >= 0 && pendingMoveIdx_ < queue_.size()) {
        queue_[pendingMoveIdx_] = std::move(cmd); // ещё не отправлено — заменить на последнее движение
    } else {
        queue_.push_back(std::move(cmd));
        if (isMove)
            pendingMoveIdx_ = queue_.size() - 1;
    }
    if (!busy_)
        next();
}

void PtzClient::next()
{
    if (queue_.isEmpty()) {
        busy_ = false;
        return;
    }
    busy_ = true;
    auto cmd = queue_.takeFirst();
    if (pendingMoveIdx_ == 0)
        pendingMoveIdx_ = -1;
    else if (pendingMoveIdx_ > 0)
        --pendingMoveIdx_;
    cmd();
}

void PtzClient::cmdFinished(int code, const QString &what)
{
    if (code == 401 && !authFailed_) {
        authFailed_ = true;
        emit failed(tr("Нет прав на управление PTZ или неверный пароль"));
    } else if (code < 0) {
        emit failed(tr("%1: нет ответа от устройства").arg(what));
    } else if (code >= 400) {
        emit failed(tr("%1: устройство ответило ошибкой (HTTP %2)").arg(what).arg(code));
    }
    next();
}

void PtzClient::done(bool supported, const QString &msg)
{
    probed_ = true;
    if (!supported)
        kind_ = Kind::None;
    knownCache().insert(camId_, supported ? 1 : 0);
    emit ready(supported, msg);
}

// ---------- Проверка поддержки ----------
void PtzClient::useServer(RemoteSession *server,const QString &id)
{
    server_ = server;
    camId_ = id;
    repeat_ = new QTimer(this);
    repeat_->setInterval(550);
}

void PtzClient::serverCommand(QByteArray action,QJsonObject data,bool repeat)
{
    repeat_->stop();
    repeat_->disconnect(this);
    data["cam"] = camId_;
    auto send = [this, action, body = QJsonDocument(data).toJson(QJsonDocument::Compact)] {
        server_->fetch(this,"/api/ptz/" + action,[this](RemoteSession::Reply r) {
            if (!r.error.isEmpty()) {
                repeat_->stop();
                emit failed(r.error);
            }
            next();
        },body);
    };
    if (repeat && kind_ != Kind::Xiaomi) {
        connect(repeat_,&QTimer::timeout,this,[this,send] { if (!busy_) enqueue(send); });
        repeat_->start();
    }
    enqueue(send,action=="move" || action=="focus");
}

void PtzClient::probe()
{
    if (server_) {
        auto path = "/api/ptz/info?cam=" + QUrl::toPercentEncoding(camId_);
        auto update = [this](const RemoteSession::Reply &r) {
            presets_.clear();
            for (auto v : r.data["presets"].toArray()) {
                auto p = v.toObject();
                presets_.append(Preset{p["token"].toString(),p["name"].toString()});
            }
            emit presetsChanged();
        };
        server_->fetch(this,path,[this,path,update](RemoteSession::Reply r) {
            const bool ok = r.data["ok"].toBool();
            kind_ = ok ? Kind(r.data["kind"].toInt(int(Kind::Onvif))) : Kind::None;
            emit ready(ok,r.error.isEmpty() ? r.data["message"].toString() : r.error);
            update(r);
            if (ok) QTimer::singleShot(1500,this,[this,path,update] { server_->fetch(this,path,update); });
        });
        return;
    }
    switch (kind_) {
    case Kind::Dahua: probeDahua(); break;
    case Kind::Hik: probeHik(); break;
    case Kind::Xiaomi:
        xiaomiMotor({}, [this](int code, const QByteArray &) {
            done(code == 200, code == 200 ? tr("Mi Home · поворот и наклон по шагам")
                                          : tr("Управление Xiaomi недоступно для этой камеры"));
        });
        break;
    default: probeOnvif(); break;
    }
}

void PtzClient::xiaomiMotor(const QString &direction, Reply cb)
{
    const auto key = XiaomiBridge::streamKey(dev_.customMain);
    auto &bridge = XiaomiBridge::instance();
    if (key.isEmpty() || !bridge.ready()) {
        cb(-1, {});
        return;
    }
    const QString path = "/api/xiaomi/motor?src=" + key
                       + (direction.isEmpty() ? QString() : "&direction=" + direction);
    auto req = bridge.apiRequest(path);
    req.setTransferTimeout(18000);
    auto *nam = new QNetworkAccessManager(this);
    nam->setProxy(QNetworkProxy::NoProxy);
    auto *reply = direction.isEmpty() ? nam->get(req) : nam->post(req, QByteArray());
    connect(reply, &QNetworkReply::finished, this, [reply, nam, cb] {
        const auto status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto body = reply->readAll();
        nam->deleteLater();
        cb(status > 0 ? status : -1, body);
    });
}

void PtzClient::probeDahua()
{
    http("GET", QString("/cgi-bin/ptz.cgi?action=getCurrentProtocolCaps&channel=%1").arg(channel_), {},
         [this](int code, const QByteArray &d) {
             if (code == 401) {
                 done(false, tr("Нет прав на управление PTZ или неверный пароль"));
                 return;
             }
             const QString s = QString::fromUtf8(d);
             const bool pan = s.contains(QRegularExpression("caps\\.(Pan|Tile|Tilt)\\s*=\\s*true", QRegularExpression::CaseInsensitiveOption));
             const bool zoom = s.contains(QRegularExpression("caps\\.Zoom\\s*=\\s*true", QRegularExpression::CaseInsensitiveOption));
             if (code == 200 && (pan || zoom)) {
                 kind_ = Kind::Dahua;
                 refreshPresets();
                 done(true, pan ? tr("Поворот и зум (Dahua)") : tr("Только зум (Dahua)"));
                 return;
             }
             kind_ = Kind::Onvif; // не PTZ по CGI — вдруг есть по ONVIF
             probeOnvif();
         });
}

void PtzClient::probeHik()
{
    http("GET", QString("/ISAPI/PTZCtrl/channels/%1/capabilities").arg(channel_), {}, [this](int code, const QByteArray &d) {
        if (code == 401) {
            done(false, tr("Нет прав на управление PTZ или неверный пароль"));
            return;
        }
        if (code == 200 && (d.contains("PTZChanelCap") || d.contains("PTZChannelCap") || d.contains("ContinuousPan") ||
                            d.contains("AbsolutePanTiltSpace") || d.contains("ContinuousPanTiltSpace"))) {
            kind_ = Kind::Hik;
            refreshPresets();
            done(true, tr("Поворот и зум (Hikvision)"));
            return;
        }
        kind_ = Kind::Onvif;
        probeOnvif();
    });
}

void PtzClient::probeOnvif()
{
    kind_ = Kind::Onvif;
    if (!onvif_) {
        onvif_ = new OnvifClient(this);
        onvif_->setTarget(dev_.host, dev_.httpPort, dev_.user, dev_.password);
    }
    onvif_->syncClock([this](const QByteArray &) {
        onvif_->call(onvif_->deviceServiceUrl(),
                     "<GetCapabilities xmlns=\"http://www.onvif.org/ver10/device/wsdl\"><Category>All</Category></GetCapabilities>",
                     true, [this](bool ok, const QByteArray &xml, const QString &err) {
                         if (!ok) {
                             done(false, err.contains("логин") ? tr("Нет прав или неверный пароль (ONVIF)")
                                                               : tr("PTZ не поддерживается (нет ответа ONVIF)"));
                             return;
                         }
                         ptzUrl_ = capsXAddr(xml, "PTZ");
                         mediaUrl_ = capsXAddr(xml, "Media");
                         if (ptzUrl_.isEmpty() || mediaUrl_.isEmpty()) {
                             done(false, tr("Камера не поддерживает PTZ"));
                             return;
                         }
                         ptzUrl_ = onvif_->fixedUrl(ptzUrl_);
                         mediaUrl_ = onvif_->fixedUrl(mediaUrl_);
                         onvifProfiles();
                     });
    });
}

// Профиль канала: N-й видеовход по порядку; из его профилей — тот, где есть PTZConfiguration
void PtzClient::onvifProfiles()
{
    onvif_->call(mediaUrl_, "<GetProfiles xmlns=\"http://www.onvif.org/ver10/media/wsdl\"/>", true,
                 [this](bool ok, const QByteArray &xml, const QString &) {
                     if (!ok) {
                         done(false, tr("PTZ не поддерживается (нет профилей ONVIF)"));
                         return;
                     }
                     struct Prof {
                         QString token, source;
                         bool ptz = false;
                     };
                     QVector<Prof> profs;
                     QXmlStreamReader r(xml);
                     while (!r.atEnd()) {
                         if (r.readNext() != QXmlStreamReader::StartElement)
                             continue;
                         if (r.name() == QLatin1String("Profiles")) {
                             profs.push_back({r.attributes().value("token").toString(), QString(), false});
                         } else if (!profs.isEmpty()) {
                             if (r.name() == QLatin1String("SourceToken") && profs.last().source.isEmpty())
                                 profs.last().source = r.readElementText().trimmed();
                             else if (r.name() == QLatin1String("PTZConfiguration"))
                                 profs.last().ptz = true;
                         }
                     }
                     QStringList sources;
                     for (const auto &p : profs)
                         if (!sources.contains(p.source))
                             sources << p.source;
                     const int idx = std::max(0, channel_ - dev_.firstChannel);
                     const QString src = idx < sources.size() ? sources[idx] : QString();
                     for (const auto &p : profs)
                         if (p.ptz && (p.source == src || sources.size() <= 1)) {
                             profile_ = p.token;
                             break;
                         }
                     if (profile_.isEmpty()) {
                         done(false, tr("Камера не поддерживает PTZ"));
                         return;
                     }
                     refreshPresets();
                     done(true, tr("Поворот и зум (ONVIF)"));
                 });
}

// ---------- Пресеты ----------
void PtzClient::refreshPresets()
{
    auto finish = [this](QVector<Preset> list) {
        presets_ = std::move(list);
        emit presetsChanged();
    };
    if (kind_ == Kind::Dahua) {
        enqueue([this, finish] {
            http("GET", QString("/cgi-bin/ptz.cgi?action=getPresets&channel=%1").arg(channel_), {},
                 [this, finish](int, const QByteArray &d) {
                     QMap<int, Preset> m;
                     static const QRegularExpression re("presets\\[(\\d+)\\]\\.(Index|Name)=(.*)");
                     for (const QString &line : QString::fromUtf8(d).split('\n')) {
                         const auto mt = re.match(line.trimmed());
                         if (!mt.hasMatch())
                             continue;
                         Preset &p = m[mt.captured(1).toInt()];
                         if (mt.captured(2) == "Index")
                             p.token = mt.captured(3).trimmed();
                         else
                             p.name = mt.captured(3).trimmed();
                     }
                     QVector<Preset> list;
                     for (const auto &p : m)
                         if (!p.token.isEmpty())
                             list.push_back(p);
                     finish(list);
                     next();
                 });
        });
    } else if (kind_ == Kind::Hik) {
        enqueue([this, finish] {
            http("GET", QString("/ISAPI/PTZCtrl/channels/%1/presets").arg(channel_), {},
                 [this, finish](int, const QByteArray &d) {
                     QVector<Preset> list;
                     QXmlStreamReader r(d);
                     Preset cur;
                     bool enabled = true, in = false;
                     while (!r.atEnd()) {
                         const auto t = r.readNext();
                         if (t == QXmlStreamReader::StartElement) {
                             if (r.name() == QLatin1String("PTZPreset")) {
                                 cur = {};
                                 enabled = true;
                                 in = true;
                             } else if (in && r.name() == QLatin1String("id")) {
                                 cur.token = r.readElementText().trimmed();
                             } else if (in && r.name() == QLatin1String("presetName")) {
                                 cur.name = r.readElementText().trimmed();
                             } else if (in && r.name() == QLatin1String("enabled")) {
                                 enabled = r.readElementText().trimmed() != "false";
                             }
                         } else if (t == QXmlStreamReader::EndElement && r.name() == QLatin1String("PTZPreset")) {
                             in = false;
                             if (!cur.token.isEmpty() && enabled)
                                 list.push_back(cur);
                         }
                     }
                     finish(list);
                     next();
                 });
        });
    } else if (kind_ == Kind::Onvif && !profile_.isEmpty()) {
        enqueue([this, finish] {
            onvif_->call(ptzUrl_,
                         QString("<GetPresets xmlns=\"%1\"><ProfileToken>%2</ProfileToken></GetPresets>")
                             .arg(kPtzNs, profile_.toHtmlEscaped()),
                         true, [this, finish](bool ok, const QByteArray &xml, const QString &) {
                             QVector<Preset> list;
                             if (ok) {
                                 QXmlStreamReader r(xml);
                                 while (!r.atEnd()) {
                                     if (r.readNext() != QXmlStreamReader::StartElement || r.name() != QLatin1String("Preset"))
                                         continue;
                                     Preset p;
                                     p.token = r.attributes().value("token").toString();
                                     // имя — первый вложенный Name
                                     while (!r.atEnd()) {
                                         const auto t = r.readNext();
                                         if (t == QXmlStreamReader::StartElement && r.name() == QLatin1String("Name")) {
                                             p.name = r.readElementText().trimmed();
                                             break;
                                         }
                                         if (t == QXmlStreamReader::EndElement && r.name() == QLatin1String("Preset"))
                                             break;
                                     }
                                     if (!p.token.isEmpty())
                                         list.push_back(p);
                                 }
                             }
                             finish(list);
                             next();
                         });
        });
    }
}

// ---------- Движение ----------
void PtzClient::move(int pan, int tilt, int zoom, int speed)
{
    if (server_) {
        if (!pan && !tilt && !zoom) return serverCommand("stop",{});
        return serverCommand("move",{{"pan",pan},{"tilt",tilt},{"zoom",zoom},{"speed",speed}},true);
    }
    if (!probed_ || kind_ == Kind::None)
        return;
    speed = clampSpeed(speed);
    pan = std::clamp(pan, -1, 1);
    tilt = std::clamp(tilt, -1, 1);
    zoom = std::clamp(zoom, -1, 1);
    const bool stopAll = !pan && !tilt && !zoom;

    if (kind_ == Kind::Xiaomi) {
        if (stopAll || zoom || (!pan && !tilt))
            return;
        const QString direction = pan ? (pan < 0 ? "left" : "right") : (tilt > 0 ? "up" : "down");
        enqueue([this, direction] {
            xiaomiMotor(direction, [this](int code, const QByteArray &) {
                cmdFinished(code, tr("Поворот Xiaomi"));
            });
        }, true);
        return;
    }

    if (kind_ == Kind::Dahua) {
        QString code;
        if (zoom)
            code = zoom > 0 ? "ZoomTele" : "ZoomWide";
        else if (tilt > 0 && pan < 0)
            code = "LeftUp";
        else if (tilt > 0 && pan > 0)
            code = "RightUp";
        else if (tilt < 0 && pan < 0)
            code = "LeftDown";
        else if (tilt < 0 && pan > 0)
            code = "RightDown";
        else if (tilt)
            code = tilt > 0 ? "Up" : "Down";
        else if (pan)
            code = pan > 0 ? "Right" : "Left";
        enqueue([this, code, speed, stopAll] {
            auto start = [this, code, speed] {
                const bool diag = code == "LeftUp" || code == "RightUp" || code == "LeftDown" || code == "RightDown";
                const QString args = diag ? QString("arg1=%1&arg2=%1&arg3=0").arg(speed) : QString("arg1=0&arg2=%1&arg3=0").arg(speed);
                dahuaCode_ = code;
                http("GET", QString("/cgi-bin/ptz.cgi?action=start&channel=%1&code=%2&%3").arg(channel_).arg(code, args), {},
                     [this](int c, const QByteArray &) { cmdFinished(c, tr("Поворот")); });
            };
            // Сначала остановить прошлое движение (иначе часть камер продолжает старое)
            if (!dahuaCode_.isEmpty() && (stopAll || dahuaCode_ != code)) {
                const QString prev = dahuaCode_;
                dahuaCode_.clear();
                http("GET", QString("/cgi-bin/ptz.cgi?action=stop&channel=%1&code=%2&arg1=0&arg2=0&arg3=0").arg(channel_).arg(prev),
                     {}, [this, stopAll, start](int c, const QByteArray &) {
                         if (stopAll)
                             cmdFinished(c, tr("Остановка"));
                         else
                             start();
                     });
                return;
            }
            if (stopAll) {
                next();
                return;
            }
            start();
        }, true);
        return;
    }

    if (kind_ == Kind::Hik) {
        const int v = speed * 100 / 8;
        const QByteArray body = QString("<?xml version=\"1.0\" encoding=\"UTF-8\"?><PTZData><pan>%1</pan><tilt>%2</tilt>"
                                        "<zoom>%3</zoom></PTZData>")
                                    .arg(pan * v)
                                    .arg(tilt * v)
                                    .arg(zoom * v)
                                    .toUtf8();
        enqueue([this, body, stopAll] {
            http("PUT", QString("/ISAPI/PTZCtrl/channels/%1/continuous").arg(channel_), body,
                 [this, stopAll](int c, const QByteArray &) { cmdFinished(c, stopAll ? tr("Остановка") : tr("Поворот")); });
        }, true);
        return;
    }

    // ONVIF
    const double v = speed / 8.0;
    QString body;
    if (stopAll) {
        body = QString("<Stop xmlns=\"%1\"><ProfileToken>%2</ProfileToken><PanTilt>true</PanTilt><Zoom>true</Zoom></Stop>")
                   .arg(kPtzNs, profile_.toHtmlEscaped());
    } else {
        body = QString("<ContinuousMove xmlns=\"%1\"><ProfileToken>%2</ProfileToken><Velocity>"
                       "<PanTilt xmlns=\"%3\" x=\"%4\" y=\"%5\"/><Zoom xmlns=\"%3\" x=\"%6\"/></Velocity></ContinuousMove>")
                   .arg(kPtzNs, profile_.toHtmlEscaped(), kSchemaNs)
                   .arg(pan * v, 0, 'f', 2)
                   .arg(tilt * v, 0, 'f', 2)
                   .arg(zoom * v, 0, 'f', 2);
    }
    enqueue([this, body, stopAll] {
        onvif_->call(ptzUrl_, body, true, [this, stopAll](bool ok, const QByteArray &, const QString &err) {
            if (!ok)
                emit failed((stopAll ? tr("Остановка") : tr("Поворот")) + ": " + err);
            next();
        });
    }, true);
}

void PtzClient::focus(int dir, int speed)
{
    if (server_) return serverCommand("focus",{{"dir",dir},{"speed",speed}},dir!=0);
    if (kind_ != Kind::Dahua)
        return;
    speed = clampSpeed(speed);
    const QString code = dir < 0 ? "FocusNear" : "FocusFar";
    enqueue([this, code, dir, speed] {
        const QString action = dir ? "start" : "stop";
        const QString c = dir ? code : (dahuaCode_.isEmpty() ? QString("FocusNear") : dahuaCode_);
        dahuaCode_ = dir ? code : QString();
        http("GET", QString("/cgi-bin/ptz.cgi?action=%1&channel=%2&code=%3&arg1=0&arg2=%4&arg3=0").arg(action).arg(channel_).arg(c).arg(speed),
             {}, [this](int s, const QByteArray &) { cmdFinished(s, tr("Фокус")); });
    }, true);
}

void PtzClient::gotoPreset(const QString &token)
{
    if (server_) return serverCommand("goto",{{"token",token}});
    if (token.isEmpty())
        return;
    if (kind_ == Kind::Dahua) {
        enqueue([this, token] {
            http("GET", QString("/cgi-bin/ptz.cgi?action=start&channel=%1&code=GotoPreset&arg1=0&arg2=%2&arg3=0").arg(channel_).arg(token),
                 {}, [this](int c, const QByteArray &) { cmdFinished(c, tr("Переход к предустановке")); });
        });
    } else if (kind_ == Kind::Hik) {
        enqueue([this, token] {
            http("PUT", QString("/ISAPI/PTZCtrl/channels/%1/presets/%2/goto").arg(channel_).arg(token), QByteArray(""),
                 [this](int c, const QByteArray &) { cmdFinished(c, tr("Переход к предустановке")); });
        });
    } else if (kind_ == Kind::Onvif) {
        const QString body = QString("<GotoPreset xmlns=\"%1\"><ProfileToken>%2</ProfileToken><PresetToken>%3</PresetToken></GotoPreset>")
                                 .arg(kPtzNs, profile_.toHtmlEscaped(), token.toHtmlEscaped());
        enqueue([this, body] {
            onvif_->call(ptzUrl_, body, true, [this](bool ok, const QByteArray &, const QString &err) {
                if (!ok)
                    emit failed(tr("Переход к предустановке: %1").arg(err));
                next();
            });
        });
    }
}

void PtzClient::savePreset(const QString &token, const QString &name)
{
    if (server_) return emit failed(tr("Изменение предустановок доступно на главном сервере"));
    if (kind_ == Kind::Dahua) {
        enqueue([this, token] {
            http("GET", QString("/cgi-bin/ptz.cgi?action=start&channel=%1&code=SetPreset&arg1=0&arg2=%2&arg3=0").arg(channel_).arg(token),
                 {}, [this](int c, const QByteArray &) { cmdFinished(c, tr("Сохранение предустановки")); });
        });
        if (!name.isEmpty())
            enqueue([this, token, name] {
                http("GET", QString("/cgi-bin/ptz.cgi?action=setPreset&channel=%1&index=%2&name=%3")
                                .arg(channel_).arg(token, QString::fromLatin1(QUrl::toPercentEncoding(name))),
                     {}, [this](int, const QByteArray &) { next(); }); // переименование поддерживают не все прошивки
            });
    } else if (kind_ == Kind::Hik) {
        const QByteArray body = QString("<?xml version=\"1.0\" encoding=\"UTF-8\"?><PTZPreset><id>%1</id><presetName>%2</presetName></PTZPreset>")
                                    .arg(token, (name.isEmpty() ? QString("Preset %1").arg(token) : name).toHtmlEscaped())
                                    .toUtf8();
        enqueue([this, token, body] {
            http("PUT", QString("/ISAPI/PTZCtrl/channels/%1/presets/%2").arg(channel_).arg(token), body,
                 [this](int c, const QByteArray &) { cmdFinished(c, tr("Сохранение предустановки")); });
        });
    } else if (kind_ == Kind::Onvif) {
        QString body = QString("<SetPreset xmlns=\"%1\"><ProfileToken>%2</ProfileToken>").arg(kPtzNs, profile_.toHtmlEscaped());
        if (!name.isEmpty())
            body += QString("<PresetName>%1</PresetName>").arg(name.toHtmlEscaped());
        if (!token.isEmpty())
            body += QString("<PresetToken>%1</PresetToken>").arg(token.toHtmlEscaped());
        body += "</SetPreset>";
        enqueue([this, body] {
            onvif_->call(ptzUrl_, body, true, [this](bool ok, const QByteArray &, const QString &err) {
                if (!ok)
                    emit failed(tr("Сохранение предустановки: %1").arg(err));
                next();
            });
        });
    }
    refreshPresets();
}
