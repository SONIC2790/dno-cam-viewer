#include "DeviceDetails.h"
#include "Onvif.h"

#include <QAuthenticator>
#include <QDateTime>
#include <QHash>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QSet>
#include <QUrl>
#include <QXmlStreamReader>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <memory>

namespace {

using Record = QHash<QString, QString>;

// Записи XML с именем recordName (пустое — корневой элемент). Ключи: путь от записи («Video/videoCodecType»)
// и, если не занято, просто имя элемента («videoCodecType»); атрибуты — «@имя» и «путь@имя».
QVector<Record> xmlRecords(const QByteArray &xml, const QString &recordName = QString())
{
    QVector<Record> out;
    QXmlStreamReader r(xml);
    while (!r.atEnd()) {
        r.readNext();
        if (!r.isStartElement() || (!recordName.isEmpty() && r.name() != recordName))
            continue;
        Record rec;
        for (const auto &a : r.attributes())
            rec.insert("@" + a.name().toString(), a.value().toString());
        QStringList path;
        QString text;
        int depth = 1;
        while (!r.atEnd() && depth > 0) {
            r.readNext();
            if (r.isStartElement()) {
                path << r.name().toString();
                ++depth;
                text.clear();
                for (const auto &a : r.attributes())
                    rec.insert(path.join('/') + "@" + a.name().toString(), a.value().toString());
            } else if (r.isCharacters()) {
                text += r.text();
            } else if (r.isEndElement()) {
                if (--depth == 0)
                    break;
                const QString t = text.trimmed();
                if (!t.isEmpty() && !path.isEmpty()) {
                    const QString key = path.join('/');
                    if (!rec.contains(key))
                        rec.insert(key, t);
                    if (!rec.contains(path.last()))
                        rec.insert(path.last(), t);
                }
                if (!path.isEmpty())
                    path.removeLast();
                text.clear();
            }
        }
        out.push_back(rec);
        if (recordName.isEmpty())
            break;
    }
    return out;
}

// Значение по окончанию пути: suffix("VideoEncoderConfiguration/Encoding")
QString bySuffix(const Record &rec, const QString &suffix)
{
    if (rec.contains(suffix))
        return rec.value(suffix);
    for (auto it = rec.begin(); it != rec.end(); ++it)
        if (it.key().endsWith("/" + suffix))
            return it.value();
    return QString();
}

// Dahua: строки «ключ=значение»
QMap<QString, QString> kvAll(const QByteArray &data)
{
    QMap<QString, QString> m;
    for (const QByteArray &line : data.split('\n')) {
        const QString l = QString::fromUtf8(line).trimmed();
        const int eq = l.indexOf('=');
        if (eq > 0)
            m.insert(l.left(eq), l.mid(eq + 1).trimmed());
    }
    return m;
}

void add(KeyValues &kv, const QString &key, const QString &value)
{
    if (!value.trimmed().isEmpty())
        kv.push_back({key, value.trimmed()});
}

QString withDate(const QString &version, const QString &date)
{
    if (date.isEmpty())
        return version;
    return QObject::tr("%1 (от %2)").arg(version, date);
}

QString uptimeText(qint64 sec)
{
    if (sec <= 0)
        return QString();
    const qint64 d = sec / 86400, h = sec % 86400 / 3600, m = sec % 3600 / 60;
    if (d > 0)
        return QObject::tr("%1 д %2 ч %3 мин").arg(d).arg(h).arg(m);
    return QObject::tr("%1 ч %2 мин").arg(h).arg(m);
}

bool isTrue(const QString &s) { return s.compare("true", Qt::CaseInsensitive) == 0 || s == "1"; }

// Состояние диска Hikvision → текст, неисправность
QString hikDiskStatus(const QString &st, bool *alarm)
{
    static const QHash<QString, QString> names = {
        {"ok", QObject::tr("Норма")},
        {"normal", QObject::tr("Норма")},
        {"idle", QObject::tr("Норма (простой)")},
        {"sleep", QObject::tr("Норма (сон)")},
        {"hibernate", QObject::tr("Норма (сон)")},
        {"formating", QObject::tr("Форматируется")},
        {"formatting", QObject::tr("Форматируется")},
        {"unformatted", QObject::tr("Не отформатирован — запись не ведётся")},
        {"error", QObject::tr("ОШИБКА")},
        {"abnormal", QObject::tr("НЕИСПРАВЕН")},
        {"smartfailed", QObject::tr("SMART: диск неисправен")},
        {"mismatch", QObject::tr("Не соответствует устройству")},
        {"offline", QObject::tr("Нет связи с диском")},
        {"notexist", QObject::tr("Диск отсутствует")},
        {"reparing", QObject::tr("Восстановление")},
        {"repairing", QObject::tr("Восстановление")},
        {"unrecordhostformatted", QObject::tr("Отформатирован другим устройством")},
        {"exception", QObject::tr("ОШИБКА")},
    };
    static const QSet<QString> fine = {"ok", "normal", "idle", "sleep", "hibernate", "formating", "formatting"};
    const QString k = st.toLower();
    *alarm = !k.isEmpty() && !fine.contains(k);
    return names.value(k, st);
}

StreamFormat hikFormat(const Record &r)
{
    StreamFormat f;
    f.codec = bySuffix(r, "Video/videoCodecType");
    f.width = bySuffix(r, "Video/videoResolutionWidth").toInt();
    f.height = bySuffix(r, "Video/videoResolutionHeight").toInt();
    double fps = bySuffix(r, "Video/maxFrameRate").toDouble();
    if (fps >= 100)
        fps /= 100; // Hikvision: 2500 = 25 к/с
    f.fps = fps;
    f.rateControl = bySuffix(r, "Video/videoQualityControlType").toUpper();
    f.kbps = (f.rateControl == "CBR" ? bySuffix(r, "Video/constantBitRate") : bySuffix(r, "Video/vbrUpperCap")).toInt();
    if (!f.kbps)
        f.kbps = bySuffix(r, "Video/constantBitRate").toInt();
    if (isTrue(bySuffix(r, "Audio/enabled")))
        f.audio = bySuffix(r, "Audio/audioCompressionType");
    return f;
}

} // namespace

QString formatSizeMB(qint64 mb)
{
    if (mb < 0)
        return QString();
    if (mb >= 1024LL * 1024)
        return QObject::tr("%1 ТБ").arg(QString::number(mb / 1048576.0, 'f', 2).replace('.', ','));
    if (mb >= 1024)
        return QObject::tr("%1 ГБ").arg(QString::number(mb / 1024.0, 'f', 1).replace('.', ','));
    return QObject::tr("%1 МБ").arg(mb);
}

QString StreamFormat::text() const
{
    QStringList p;
    if (!codec.isEmpty())
        p << codec;
    if (width > 0 && height > 0)
        p << QString("%1×%2").arg(width).arg(height);
    if (fps > 0)
        p << QObject::tr("%1 к/с").arg(fps, 0, 'g', 3);
    if (kbps > 0)
        p << QObject::tr("%1 кбит/с").arg(kbps) + (rateControl.isEmpty() ? QString() : " " + rateControl);
    if (!p.isEmpty())
        p << (audio.isEmpty() ? QObject::tr("без звука") : QObject::tr("звук %1").arg(audio));
    return p.join(" · ");
}

// =================== Сборщик ===================

DetailsCollector::DetailsCollector(QObject *parent) : QObject(parent) {}

void DetailsCollector::start(const DeviceInfo &d)
{
    dev_ = d;
    res_ = DeviceDetails();
    chans_.clear();
    errors_.clear();
    queue_.clear();
    finished_ = false;
    const QString v = d.vendor;
    if (v == "hikvision" || v == "hikvision_old")
        methods_ = QStringList{"hik", "onvif"};
    else if (v == "dahua" || v == "rvi")
        methods_ = QStringList{"dahua", "hik", "onvif"};
    else if (v == "trassir_server") {
        methods_ = QStringList();
        errors_ << tr("Для TRASSIR Server технические сведения пока не собираются. "
                      "Каналы и их названия — кнопка «Определить» в настройках устройства");
    } else
        methods_ = QStringList{"onvif", "dahua", "hik"}; // другие производители: ONVIF, затем на всякий случай родные API
    tryNext();
}

void DetailsCollector::tryNext()
{
    if (methods_.isEmpty()) {
        res_.ok = false;
        res_.error = errors_.join("\n");
        finish();
        return;
    }
    const QString m = methods_.takeFirst();
    if (m == "hik")
        hikvision();
    else if (m == "dahua")
        dahua();
    else
        onvif();
}

void DetailsCollector::get(const QString &path, Handler cb)
{
    QNetworkRequest req(QUrl(QString("http://%1:%2%3").arg(dev_.host).arg(dev_.httpPort).arg(path)));
    req.setTransferTimeout(7000);
    // Dahua отвергает повторно использованный nonce Digest — на каждый запрос свой менеджер
    auto *nam = new QNetworkAccessManager(this);
    const QString user = dev_.user, pass = dev_.password;
    connect(nam, &QNetworkAccessManager::authenticationRequired, nam,
            [user, pass](QNetworkReply *r, QAuthenticator *auth) {
                if (r->property("authTried").toBool())
                    return; // неверный пароль — не зацикливаемся (и не блокируем учётную запись)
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

void DetailsCollector::task(std::function<void()> fn) { queue_.push_back(std::move(fn)); }

void DetailsCollector::step(const QString &path, Handler cb)
{
    task([this, path, cb] {
        get(path, [this, cb](int http, const QByteArray &d) {
            cb(http, d);
            next();
        });
    });
}

void DetailsCollector::soap(const QString &url, const QString &body, std::function<void(bool, const QByteArray &)> cb)
{
    task([this, url, body, cb] {
        onvif_->call(url.isEmpty() ? onvif_->deviceServiceUrl() : url, body, true,
                     [this, cb](bool ok, const QByteArray &xml, const QString &) {
                         cb(ok, xml);
                         next();
                     });
    });
}

void DetailsCollector::next()
{
    if (queue_.isEmpty()) {
        res_.ok = true;
        finish();
        return;
    }
    auto fn = queue_.takeFirst();
    fn();
}

void DetailsCollector::noteFail(const QString &what, int http)
{
    if (http == 404 || http == 400 || http == 501)
        res_.notes << tr("%1: устройство не поддерживает запрос").arg(what);
    else if (http == 401 || http == 403)
        res_.notes << tr("%1: нет прав у пользователя «%2»").arg(what, dev_.user);
    else if (http != 200)
        res_.notes << tr("%1: нет ответа (%2)").arg(what).arg(http ? QString::number(http) : tr("тайм-аут"));
}

ChannelDetail &DetailsCollector::chan(int ch)
{
    ChannelDetail &c = chans_[ch];
    c.channel = ch;
    return c;
}

void DetailsCollector::checkClock(const QDateTime &deviceTime, bool)
{
    if (!deviceTime.isValid())
        return;
    // secsTo учитывает пояс: время без пояса считается местным временем этого ПК
    const qint64 diff = QDateTime::currentDateTimeUtc().secsTo(deviceTime);
    const qint64 ad = std::llabs(diff);
    QString text;
    if (ad < 3)
        text = tr("совпадает");
    else
        text = (diff > 0 ? tr("спешит на %1") : tr("отстаёт на %1"))
                   .arg(ad >= 120 ? tr("%1 мин").arg(ad / 60) : tr("%1 с").arg(ad));
    add(res_.time, tr("Сравнение с часами ПК"), text);
    if (ad >= 120)
        res_.warnings << tr("Часы устройства %1 — проверьте NTP и часовой пояс").arg(text);
}

void DetailsCollector::finish()
{
    if (finished_)
        return;
    finished_ = true;
    // Все каналы устройства — даже те, о которых API ничего не сообщил
    for (int i = 0; i < dev_.channels; ++i)
        chan(dev_.firstChannel + i);
    QStringList offline;
    for (auto it = chans_.begin(); it != chans_.end(); ++it) {
        res_.channels.push_back(it.value());
        if (it.value().state == 0)
            offline << QString::number(it.key());
    }
    if (!offline.isEmpty())
        res_.warnings.prepend(tr("Нет связи с каналами: %1").arg(offline.join(", ")));
    for (const auto &dk : res_.disks)
        if (dk.alarm)
            res_.alarms << tr("Диск «%1»: %2").arg(dk.name, dk.status + (dk.extra.isEmpty() ? QString() : " · " + dk.extra));
    const bool anyDisk = std::any_of(res_.disks.begin(), res_.disks.end(), [](const DiskDetail &k) { return !k.absent; });
    if (res_.disksKnown && !anyDisk && dev_.type != "IPC")
        res_.alarms << tr("Жёсткие диски не обнаружены — архив не записывается");
    emit finished(res_);
}

// =================== Hikvision ISAPI ===================

void DetailsCollector::hikvision()
{
    emit progress(tr("Опрос Hikvision ISAPI…"));
    get("/ISAPI/System/deviceInfo", [this](int http, const QByteArray &d) {
        if (http != 200 || !d.contains("<DeviceInfo")) {
            errors_ << (http == 401 ? tr("Hikvision ISAPI: неверный логин/пароль")
                                    : tr("Hikvision ISAPI недоступен (%1)").arg(http));
            tryNext();
            return;
        }
        res_.method = "Hikvision ISAPI";
        const Record f = xmlRecords(d).value(0);
        add(res_.general, tr("Производитель"), f.value("manufacturer", "Hikvision"));
        add(res_.general, tr("Модель"), f.value("model"));
        add(res_.general, tr("Тип"), f.value("deviceType"));
        add(res_.general, tr("Имя устройства"), f.value("deviceName"));
        add(res_.general, tr("Серийный номер"), f.value("serialNumber"));
        add(res_.general, tr("MAC-адрес"), f.value("macAddress"));
        add(res_.general, tr("Прошивка"), withDate(f.value("firmwareVersion"), f.value("firmwareReleasedDate")));
        add(res_.general, tr("Версия кодера"), withDate(f.value("encoderVersion"), f.value("encoderReleasedDate")));
        add(res_.general, tr("Загрузчик"), withDate(f.value("bootVersion"), f.value("bootReleasedDate")));
        add(res_.general, tr("Аппаратная версия"), f.value("hardwareVersion"));
        add(res_.general, tr("ID устройства"), f.value("deviceID"));
        add(res_.general, tr("Аналоговых каналов"), f.value("analogChannelNum"));
        add(res_.general, tr("IP-каналов"), f.value("digitalChannelNum"));

        emit progress(tr("Hikvision: состояние, каналы, диски…"));
        step("/ISAPI/System/status", [this](int http, const QByteArray &d) {
            if (http != 200)
                return;
            const Record s = xmlRecords(d).value(0);
            add(res_.state, tr("Время работы"), uptimeText(s.value("deviceUpTime").toLongLong()));
            if (s.contains("cpuUtilization"))
                add(res_.state, tr("Загрузка процессора"), s.value("cpuUtilization") + " %");
            const qint64 used = s.value("memoryUsage").toLongLong(), avail = s.value("memoryAvailable").toLongLong();
            if (used > 0)
                add(res_.state, tr("Память"), avail > 0 ? tr("занято %1 из %2").arg(formatSizeMB(used), formatSizeMB(used + avail))
                                                        : tr("занято %1").arg(formatSizeMB(used)));
        });

        // Аналоговые входы (DVR и гибридные)
        auto analog = std::make_shared<QSet<int>>();
        step("/ISAPI/System/Video/inputs/channels", [this, analog](int http, const QByteArray &d) {
            if (http != 200)
                return;
            for (const Record &r : xmlRecords(d, "VideoInputChannel")) {
                const int id = r.value("id").toInt();
                if (id <= 0)
                    continue;
                analog->insert(id);
                ChannelDetail &c = chan(id);
                c.source = tr("Аналоговый вход");
                if (c.deviceName.isEmpty())
                    c.deviceName = r.value("name");
                const QString res = r.value("resDesc");
                if (!res.isEmpty()) {
                    const bool noVideo = res.contains("NO VIDEO", Qt::CaseInsensitive);
                    c.state = noVideo ? 0 : 1;
                    c.stateText = noVideo ? tr("Нет видеосигнала") : tr("Сигнал %1").arg(res);
                }
            }
        });

        // Потоки (настройки кодирования). ID 101 — канал 1 основной, 102 — доп., 201 — канал 2…
        auto streamCh = std::make_shared<QSet<int>>();
        auto streams = [this, streamCh](int http, const QByteArray &d) {
            if (http != 200)
                return;
            for (const Record &r : xmlRecords(d, "StreamingChannel")) {
                const int id = r.value("id").toInt();
                const int ch = id / 100, st = id % 100;
                if (ch <= 0)
                    continue;
                streamCh->insert(ch);
                ChannelDetail &c = chan(ch);
                if (c.deviceName.isEmpty())
                    c.deviceName = r.value("channelName");
                const StreamFormat f = hikFormat(r);
                if (st == 1 && !c.main.known())
                    c.main = f;
                else if (st == 2 && !c.sub.known())
                    c.sub = f;
            }
        };
        step("/ISAPI/Streaming/channels", streams);
        step("/ISAPI/ContentMgmt/StreamingProxy/channels", streams);

        // IP-камеры регистратора
        auto proxyMap = std::make_shared<QMap<int, int>>(); // id канала-прокси → номер канала в программе
        step("/ISAPI/ContentMgmt/InputProxy/channels", [this, analog, streamCh, proxyMap](int http, const QByteArray &d) {
            if (http != 200)
                return;
            const auto list = xmlRecords(d, "InputProxyChannel");
            // Каналы без аналоговых входов по порядку соответствуют IP-камерам
            QVector<int> digital;
            for (int ch : *streamCh)
                if (!analog->contains(ch))
                    digital.push_back(ch);
            std::sort(digital.begin(), digital.end());
            QVector<int> ids;
            for (const Record &r : list)
                ids.push_back(r.value("id").toInt());
            std::sort(ids.begin(), ids.end());
            for (int i = 0; i < ids.size(); ++i) {
                const int id = ids[i];
                int ch = id;
                if (!analog->isEmpty())
                    ch = i < digital.size() ? digital[i] : (id > analog->size() ? id : analog->size() + id);
                proxyMap->insert(id, ch);
            }
            for (const Record &r : list) {
                const int id = r.value("id").toInt();
                ChannelDetail &c = chan(proxyMap->value(id, id));
                if (!r.value("name").isEmpty())
                    c.deviceName = r.value("name");
                const QString ip = r.value("ipAddress").isEmpty() ? r.value("hostName") : r.value("ipAddress");
                const QString port = r.value("managePortNo");
                c.source = port.isEmpty() || port == "0" ? ip : ip + ":" + port;
                c.protocol = r.value("proxyProtocol");
                c.model = r.value("model");
            }
        });
        step("/ISAPI/ContentMgmt/InputProxy/channels/status", [this, proxyMap](int http, const QByteArray &d) {
            if (http != 200)
                return;
            for (const Record &r : xmlRecords(d, "InputProxyChannelStatus")) {
                const int id = r.value("id").toInt();
                ChannelDetail &c = chan(proxyMap->value(id, id));
                if (r.contains("online")) {
                    c.state = isTrue(r.value("online")) ? 1 : 0;
                    const QString det = r.value("chanDetectResult");
                    c.stateText = c.state ? tr("В сети") : (det.isEmpty() ? tr("Нет связи") : tr("Нет связи (%1)").arg(det));
                }
                if (c.source.isEmpty())
                    c.source = r.value("ipAddress");
            }
        });

        // Сеть
        step("/ISAPI/System/Network/interfaces", [this](int http, const QByteArray &d) {
            if (http != 200) {
                noteFail(tr("Сеть"), http);
                return;
            }
            const auto list = xmlRecords(d, "NetworkInterface");
            for (const Record &r : list) {
                const QString pre = list.size() > 1 ? tr("[%1] ").arg(r.value("id")) : QString();
                const QString mode = bySuffix(r, "IPAddress/addressingType");
                add(res_.network, pre + tr("IP-адрес"),
                    bySuffix(r, "IPAddress/ipAddress") + (mode.isEmpty() ? QString() : QString(" (%1)").arg(mode == "dynamic" ? "DHCP" : tr("статический"))));
                add(res_.network, pre + tr("Маска"), bySuffix(r, "IPAddress/subnetMask"));
                add(res_.network, pre + tr("Шлюз"), bySuffix(r, "DefaultGateway/ipAddress"));
                add(res_.network, pre + tr("DNS"), QStringList({bySuffix(r, "PrimaryDNS/ipAddress"), bySuffix(r, "SecondaryDNS/ipAddress")})
                                                         .filter(QRegularExpression("\\S")).join(", "));
                add(res_.network, pre + tr("MAC-адрес"), bySuffix(r, "Link/MACAddress"));
                const QString speed = bySuffix(r, "Link/speed");
                if (speed.toInt() > 0)
                    add(res_.network, pre + tr("Скорость порта"), tr("%1 Мбит/с").arg(speed));
                add(res_.network, pre + tr("MTU"), bySuffix(r, "Link/MTU"));
            }
        });
        step("/ISAPI/Security/adminAccesses", [this](int http, const QByteArray &d) {
            if (http != 200)
                return;
            QStringList ports;
            for (const Record &r : xmlRecords(d, "AdminAccessProtocol"))
                if (r.value("enabled") != "false")
                    ports << QString("%1 %2").arg(r.value("protocol"), r.value("portNo"));
            add(res_.network, tr("Порты служб"), ports.join(", "));
        });

        // Время и NTP
        step("/ISAPI/System/time", [this](int http, const QByteArray &d) {
            if (http != 200) {
                noteFail(tr("Время"), http);
                return;
            }
            const Record t = xmlRecords(d).value(0);
            const QString mode = t.value("timeMode");
            add(res_.time, tr("Синхронизация"), mode.compare("NTP", Qt::CaseInsensitive) == 0 ? tr("по NTP")
                                                : mode.compare("manual", Qt::CaseInsensitive) == 0 ? tr("вручную")
                                                                                                   : mode);
            const QString local = t.value("localTime");
            add(res_.time, tr("Время устройства"), local);
            add(res_.time, tr("Часовой пояс"), t.value("timeZone"));
            checkClock(QDateTime::fromString(local, Qt::ISODate), true);
        });
        step("/ISAPI/System/time/ntpServers", [this](int http, const QByteArray &d) {
            if (http != 200) {
                noteFail(tr("NTP"), http);
                return;
            }
            for (const Record &r : xmlRecords(d, "NTPServer")) {
                const QString fmt = r.value("addressingFormatType");
                QString host = fmt == "hostname" ? r.value("hostName") : r.value("ipAddress");
                if (host.isEmpty())
                    host = r.value("hostName").isEmpty() ? r.value("ipAddress") : r.value("hostName");
                const QString port = r.value("portNo");
                add(res_.time, tr("NTP-сервер"), port.isEmpty() || port == "123" ? host : host + ":" + port);
                if (r.value("synchronizeInterval").toInt() > 0)
                    add(res_.time, tr("Интервал синхронизации"), tr("%1 мин").arg(r.value("synchronizeInterval")));
            }
        });

        hikDisks();
        next();
    });
}

void DetailsCollector::hikDisks()
{
    // Диски (и SD-карта камеры), затем SMART по каждому
    step("/ISAPI/ContentMgmt/Storage", [this](int http, const QByteArray &d) {
        res_.diskHttp = http;
        if (http != 200) {
            noteFail(tr("Диски"), http);
            return;
        }
        res_.disksKnown = true;
        for (const Record &r : xmlRecords(d, "hdd")) {
            DiskDetail k;
            const QString id = r.value("id");
            k.name = r.value("hddName").isEmpty() ? tr("HDD %1").arg(id) : r.value("hddName");
            k.type = QStringList({r.value("hddType"), r.value("property")}).filter(QRegularExpression("\\S")).join(", ");
            k.totalMB = r.contains("capacity") ? r.value("capacity").toLongLong() : -1;
            k.freeMB = r.contains("freeSpace") ? r.value("freeSpace").toLongLong() : -1;
            k.status = hikDiskStatus(r.value("status"), &k.alarm);
            // Пустой отсек: «notexist» или «offline» без объёма — диска просто нет, это не неисправность
            const QString raw = r.value("status").toLower();
            if (raw == "notexist" || (raw == "offline" && k.totalMB <= 0)) {
                k.absent = true;
                k.alarm = false;
                k.status = tr("Не установлен");
            }
            const int idx = res_.disks.size();
            res_.disks.push_back(k);
            if (k.absent || r.value("hddType").contains("SD", Qt::CaseInsensitive))
                continue;
            // SMART: температура, наработка, самооценка
            step(QString("/ISAPI/ContentMgmt/Storage/hdd/%1/SMARTTest/status").arg(id), [this, idx](int http, const QByteArray &d) {
                if (http != 200 || idx >= res_.disks.size())
                    return;
                const Record s = xmlRecords(d).value(0);
                QStringList ex;
                const QString temp = s.value("temprature").isEmpty() ? s.value("temperature") : s.value("temprature");
                if (!temp.isEmpty())
                    ex << tr("%1 °C").arg(temp);
                if (!s.value("powerOnDay").isEmpty())
                    ex << tr("наработка %1 дн.").arg(s.value("powerOnDay"));
                const QString self = s.value("selfEvaluaingStatus"), all = s.value("allEvaluaingStatus");
                DiskDetail &k = res_.disks[idx];
                // Hikvision: selfEvaluaingStatus ok/error, allEvaluaingStatus functional/notFunctional (у разных прошивок — pass/fail)
                auto good = [](const QString &v) {
                    const QString x = v.trimmed().toLower();
                    return x.isEmpty() || x == "ok" || x == "functional" || x == "pass" || x == "passed" || x == "normal";
                };
                if (!good(self) || !good(all)) {
                    ex << tr("SMART: %1").arg(QStringList({self, all}).filter(QRegularExpression("\\S")).join(" / "));
                    k.alarm = true;
                } else if (!self.isEmpty()) {
                    ex << tr("SMART: норма");
                }
                k.extra = ex.join(" · ");
            });
        }
        for (const Record &r : xmlRecords(d, "nas")) {
            DiskDetail k;
            k.name = tr("NAS %1").arg(QStringList({r.value("ipAddress"), r.value("path")}).join(":"));
            k.type = r.value("nasType").isEmpty() ? "NAS" : r.value("nasType");
            k.totalMB = r.contains("capacity") ? r.value("capacity").toLongLong() : -1;
            k.freeMB = r.contains("freeSpace") ? r.value("freeSpace").toLongLong() : -1;
            k.status = hikDiskStatus(r.value("status"), &k.alarm);
            res_.disks.push_back(k);
        }
    });
}

// =================== Dahua CGI ===================

void DetailsCollector::dahua()
{
    emit progress(tr("Опрос Dahua API…"));
    get("/cgi-bin/magicBox.cgi?action=getDeviceType", [this](int http, const QByteArray &d) {
        if (http != 200 || !d.contains("type=")) {
            errors_ << (http == 401 ? tr("Dahua API: неверный логин/пароль") : tr("Dahua API недоступен (%1)").arg(http));
            tryNext();
            return;
        }
        res_.method = "Dahua HTTP API";
        const QString model = kvAll(d).value("type");
        auto info = std::make_shared<QMap<QString, QString>>();
        info->insert("model", model);

        step("/cgi-bin/magicBox.cgi?action=getVendor", [info](int, const QByteArray &d) { info->insert("vendor", kvAll(d).value("vendor")); });
        step("/cgi-bin/magicBox.cgi?action=getSystemInfo", [info](int, const QByteArray &d) {
            const auto m = kvAll(d);
            for (const char *k : {"deviceType", "processor", "serialNumber", "hardwareVersion", "updateSerial"})
                if (!m.value(k).isEmpty())
                    info->insert(k, m.value(k));
        });
        step("/cgi-bin/magicBox.cgi?action=getSerialNo", [info](int, const QByteArray &d) {
            if (info->value("serialNumber").isEmpty())
                info->insert("serialNumber", kvAll(d).value("sn"));
        });
        step("/cgi-bin/magicBox.cgi?action=getMachineName", [info](int, const QByteArray &d) { info->insert("name", kvAll(d).value("name")); });
        step("/cgi-bin/magicBox.cgi?action=getDeviceClass", [info](int, const QByteArray &d) { info->insert("class", kvAll(d).value("class")); });
        step("/cgi-bin/magicBox.cgi?action=getSoftwareVersion", [info](int, const QByteArray &d) {
            const QString v = kvAll(d).value("version"); // 4.001.0000000.1.R,build:2021-07-16
            info->insert("firmware", v.section(',', 0, 0));
            info->insert("build", v.section("build:", 1).trimmed());
        });
        step("/cgi-bin/magicBox.cgi?action=getHardwareVersion", [info](int, const QByteArray &d) {
            if (info->value("hardwareVersion").isEmpty())
                info->insert("hardwareVersion", kvAll(d).value("version"));
        });
        step("/cgi-bin/magicBox.cgi?action=getProductDefinition", [info](int http, const QByteArray &d) {
            if (http != 200)
                return;
            const auto m = kvAll(d);
            for (auto it = m.begin(); it != m.end(); ++it) {
                const QString k = it.key().section('.', -1);
                if (k == "MaxRemoteInputChannels" || k == "VideoInChannel" || k == "MaxHardDiskNum" || k == "AlarmInChannel" ||
                    k == "AlarmOutChannel")
                    info->insert(k, it.value());
            }
        });
        task([this, info] {
            const auto &i = *info;
            add(res_.general, tr("Производитель"), i.value("vendor").isEmpty() || i.value("vendor") == "General" ? "Dahua" : i.value("vendor"));
            add(res_.general, tr("Модель"), i.value("model"));
            add(res_.general, tr("Тип"), QStringList({i.value("class"), i.value("deviceType")}).filter(QRegularExpression("\\S")).join(" / "));
            add(res_.general, tr("Имя устройства"), i.value("name"));
            add(res_.general, tr("Серийный номер"), i.value("serialNumber"));
            add(res_.general, tr("Прошивка"), withDate(i.value("firmware"), i.value("build")));
            add(res_.general, tr("Аппаратная версия"), i.value("hardwareVersion"));
            add(res_.general, tr("Процессор"), i.value("processor"));
            add(res_.general, tr("Серия обновлений"), i.value("updateSerial"));
            add(res_.general, tr("Аналоговых входов"), i.value("VideoInChannel"));
            add(res_.general, tr("IP-каналов (макс.)"), i.value("MaxRemoteInputChannels"));
            add(res_.general, tr("Отсеков для дисков"), i.value("MaxHardDiskNum"));
            add(res_.general, tr("Тревожных входов / выходов"),
                i.value("AlarmInChannel").isEmpty() ? QString() : i.value("AlarmInChannel") + " / " + i.value("AlarmOutChannel"));
            next();
        });

        emit progress(tr("Dahua: каналы, диски, сеть…"));
        // Названия каналов
        step("/cgi-bin/configManager.cgi?action=getConfig&name=ChannelTitle", [this](int http, const QByteArray &d) {
            if (http != 200)
                return;
            static const QRegularExpression re("ChannelTitle\\[(\\d+)\\]\\.Name");
            const auto m = kvAll(d);
            for (auto it = m.begin(); it != m.end(); ++it) {
                const auto mm = re.match(it.key());
                if (mm.hasMatch())
                    chan(mm.captured(1).toInt() + 1).deviceName = it.value();
            }
        });
        // Кодирование: Encode[N].MainFormat[0].Video.Compression=H.265 …
        step("/cgi-bin/configManager.cgi?action=getConfig&name=Encode", [this](int http, const QByteArray &d) {
            if (http != 200) {
                noteFail(tr("Форматы потоков"), http);
                return;
            }
            static const QRegularExpression re("Encode\\[(\\d+)\\]\\.(MainFormat|ExtraFormat)\\[0\\]\\.(.+)$");
            QMap<QString, QMap<QString, QString>> byStream; // "N/Main" → поле → значение
            const auto m = kvAll(d);
            for (auto it = m.begin(); it != m.end(); ++it) {
                const auto mm = re.match(it.key());
                if (mm.hasMatch())
                    byStream[mm.captured(1) + "/" + mm.captured(2)].insert(mm.captured(3), it.value());
            }
            for (auto it = byStream.begin(); it != byStream.end(); ++it) {
                const auto &f = it.value();
                if (f.value("VideoEnable") == "false")
                    continue;
                StreamFormat s;
                s.codec = f.value("Video.Compression");
                s.width = f.value("Video.Width").toInt();
                s.height = f.value("Video.Height").toInt();
                s.fps = f.value("Video.FPS").toDouble();
                s.kbps = f.value("Video.BitRate").toInt();
                s.rateControl = f.value("Video.BitRateControl").toUpper();
                if (f.value("AudioEnable") == "true")
                    s.audio = f.value("Audio.Compression");
                ChannelDetail &c = chan(it.key().section('/', 0, 0).toInt() + 1);
                if (it.key().endsWith("Main"))
                    c.main = s;
                else
                    c.sub = s;
            }
        });
        // IP-камеры регистратора и их состояние
        step("/cgi-bin/LogicDeviceManager.cgi?action=getCameraAll", [this](int http, const QByteArray &d) {
            if (http != 200) {
                if (dev_.type != "IPC")
                    noteFail(tr("IP-камеры"), http);
                return;
            }
            static const QRegularExpression re("camera\\[(\\d+)\\]\\.(.+)$");
            QMap<int, QMap<QString, QString>> cams;
            const auto m = kvAll(d);
            for (auto it = m.begin(); it != m.end(); ++it) {
                const auto mm = re.match(it.key());
                if (mm.hasMatch())
                    cams[mm.captured(1).toInt()].insert(mm.captured(2), it.value());
            }
            for (auto it = cams.begin(); it != cams.end(); ++it) {
                const auto &c = it.value();
                const int ch = (c.contains("Channel") ? c.value("Channel").toInt() : it.key()) + 1;
                ChannelDetail &x = chan(ch);
                const QString addr = c.value("DeviceInfo.Address");
                const bool local = c.value("Type") == "Local" || addr.isEmpty();
                if (local) {
                    if (x.source.isEmpty())
                        x.source = c.value("Type") == "Local" ? tr("Аналоговый вход") : QString();
                } else {
                    const QString port = c.value("DeviceInfo.Port");
                    x.source = port.isEmpty() || port == "0" ? addr : addr + ":" + port;
                    x.protocol = c.value("DeviceInfo.ProtocolType");
                    x.model = c.value("DeviceInfo.DeviceType");
                }
                if (c.value("Enable") == "false") {
                    x.state = -1;
                    x.stateText = tr("Отключён");
                }
            }
        });
        step("/cgi-bin/LogicDeviceManager.cgi?action=getCameraState&uniqueChannels[0]=-1", [this](int http, const QByteArray &d) {
            if (http != 200)
                return;
            static const QRegularExpression re("states\\[(\\d+)\\]\\.(channel|connectionState)$");
            QMap<int, QMap<QString, QString>> st;
            const auto m = kvAll(d);
            for (auto it = m.begin(); it != m.end(); ++it) {
                const auto mm = re.match(it.key());
                if (mm.hasMatch())
                    st[mm.captured(1).toInt()].insert(mm.captured(2), it.value());
            }
            for (const auto &s : st) {
                const int ch = s.value("channel").toInt() + 1;
                const QString cs = s.value("connectionState");
                if (cs.isEmpty())
                    continue;
                ChannelDetail &x = chan(ch);
                if (x.stateText == tr("Отключён"))
                    continue;
                x.state = cs == "Connected" ? 1 : 0;
                x.stateText = cs == "Connected" ? tr("В сети") : cs == "Connecting" ? tr("Подключение…") : tr("Нет связи");
                if (cs == "Connecting")
                    x.state = -1;
            }
        });
        dahuaDisks();
        // Сеть
        step("/cgi-bin/configManager.cgi?action=getConfig&name=Network", [this](int http, const QByteArray &d) {
            if (http != 200) {
                noteFail(tr("Сеть"), http);
                return;
            }
            const auto m = kvAll(d);
            add(res_.network, tr("Имя хоста"), m.value("table.Network.Hostname"));
            static const QRegularExpression re("^table\\.Network\\.([^.]+)\\.IPAddress$");
            for (auto it = m.begin(); it != m.end(); ++it) {
                const auto mm = re.match(it.key());
                if (!mm.hasMatch() || it.value().isEmpty() || it.value() == "0.0.0.0")
                    continue;
                const QString p = "table.Network." + mm.captured(1) + ".";
                const QString pre = QString("[%1] ").arg(mm.captured(1));
                add(res_.network, pre + tr("IP-адрес"), it.value() + (m.value(p + "DhcpEnable") == "true" ? " (DHCP)" : tr(" (статический)")));
                add(res_.network, pre + tr("Маска"), m.value(p + "SubnetMask"));
                add(res_.network, pre + tr("Шлюз"), m.value(p + "DefaultGateway"));
                add(res_.network, pre + tr("DNS"), QStringList({m.value(p + "DnsServers[0]"), m.value(p + "DnsServers[1]")})
                                                       .filter(QRegularExpression("\\S")).join(", "));
                add(res_.network, pre + tr("MAC-адрес"), m.value(p + "PhysicalAddress"));
                add(res_.network, pre + tr("MTU"), m.value(p + "MTU"));
            }
            add(res_.network, tr("TCP-порт (SmartPSS)"), m.value("table.Network.TCPPort"));
            add(res_.network, tr("HTTP-порт"), m.value("table.Network.HttpPort"));
            add(res_.network, tr("RTSP-порт"), m.value("table.RTSP.Port"));
        });
        // Время и NTP
        step("/cgi-bin/global.cgi?action=getCurrentTime", [this](int http, const QByteArray &d) {
            if (http != 200)
                return;
            const QString t = kvAll(d).value("result");
            add(res_.time, tr("Время устройства"), t);
            checkClock(QDateTime::fromString(t, "yyyy-MM-dd HH:mm:ss"), false);
        });
        step("/cgi-bin/configManager.cgi?action=getConfig&name=NTP", [this](int http, const QByteArray &d) {
            if (http != 200) {
                noteFail(tr("NTP"), http);
                return;
            }
            const auto m = kvAll(d);
            const bool on = m.value("table.NTP.Enable") == "true";
            add(res_.time, tr("Синхронизация"), on ? tr("по NTP") : tr("NTP выключен"));
            const QString port = m.value("table.NTP.Port");
            const QString addr = m.value("table.NTP.Address");
            add(res_.time, tr("NTP-сервер"), port.isEmpty() || port == "123" ? addr : addr + ":" + port);
            if (m.value("table.NTP.UpdatePeriod").toInt() > 0)
                add(res_.time, tr("Интервал синхронизации"), tr("%1 мин").arg(m.value("table.NTP.UpdatePeriod")));
            add(res_.time, tr("Часовой пояс"), m.value("table.NTP.TimeZoneDesc").isEmpty() ? m.value("table.NTP.TimeZone")
                                                                                          : m.value("table.NTP.TimeZoneDesc"));
        });
        next();
    });
}

// =================== ONVIF ===================

void DetailsCollector::dahuaDisks()
{
    // Диски
    step("/cgi-bin/storageDevice.cgi?action=getDeviceAllInfo", [this](int http, const QByteArray &d) {
        res_.diskHttp = http;
        if (http == 401 || http == 403) {
            noteFail(tr("Диски"), http);
            return; // нет прав — второй запрос с тем же паролем не шлём
        }
        res_.disksKnown = true;
        static const QRegularExpression re("info\\[(\\d+)\\]\\.(.+)$");
        QMap<int, QMap<QString, QString>> disks;
        const auto m = kvAll(d);
        for (auto it = m.begin(); it != m.end(); ++it) {
            const auto mm = re.match(it.key());
            if (mm.hasMatch())
                disks[mm.captured(1).toInt()].insert(mm.captured(2), it.value());
        }
        for (auto it = disks.begin(); it != disks.end(); ++it) {
            const auto &f = it.value();
            DiskDetail k;
            k.name = f.value("Name").isEmpty() ? tr("HDD %1").arg(it.key() + 1) : f.value("Name");
            double total = 0, used = 0;
            bool error = false;
            QStringList types;
            for (int p = 0; p < 64; ++p) {
                const QString pre = QString("Detail[%1].").arg(p);
                if (!f.contains(pre + "TotalBytes"))
                    break;
                total += f.value(pre + "TotalBytes").toDouble();
                used += f.value(pre + "UsedBytes").toDouble();
                error |= isTrue(f.value(pre + "IsError"));
                const QString t = f.value(pre + "Type");
                if (!t.isEmpty() && !types.contains(t))
                    types << t;
            }
            k.type = types.join(", ");
            if (total > 0) {
                k.totalMB = qint64(total / 1048576.0);
                k.freeMB = qint64((total - used) / 1048576.0);
            }
            const QString st = f.value("State");
            const bool ok = st.isEmpty() || st == "Success" || st == "Normal";
            k.alarm = error || !ok;
            k.status = error ? tr("ОШИБКА") : ok ? tr("Норма") : st;
            // Пустой отсек — только если устройство так и пишет. Объём старые прошивки (HCVR 2016) не сообщают,
            // поэтому «нет объёма» само по себе ничего не значит
            static const QRegularExpression none("nodisk|notexist|not exist|absent|empty|none", QRegularExpression::CaseInsensitiveOption);
            if (!error && none.match(st).hasMatch()) {
                k.absent = true;
                k.alarm = false;
                k.status = tr("Не установлен");
            }
            res_.disks.push_back(k);
        }
        if (res_.disks.isEmpty()) {
            // Ответ без сведений о дисках (старая прошивка) — не утверждаем, что дисков нет; пробуем список устройств хранения
            res_.disksKnown = false;
            step("/cgi-bin/storageDevice.cgi?action=factory.getCollect", [this](int http, const QByteArray &d) {
                if (http != 200)
                    return;
                static const QRegularExpression item("^list\\[(\\d+)\\]$");
                const auto m = kvAll(d);
                for (auto it = m.begin(); it != m.end(); ++it) {
                    const auto mm = item.match(it.key());
                    if (!mm.hasMatch() || it.value().isEmpty())
                        continue;
                    DiskDetail k;
                    k.name = it.value();
                    k.status = tr("Установлен (состояние устройство не сообщает)");
                    res_.disks.push_back(k);
                }
                if (!res_.disks.isEmpty())
                    res_.disksKnown = true;
                else
                    res_.notes << tr("Диски: устройство не сообщает сведений о дисках");
            });
        }
    });
}

void DetailsCollector::startDisks(const DeviceInfo &d)
{
    dev_ = d;
    res_ = DeviceDetails();
    chans_.clear();
    errors_.clear();
    queue_.clear();
    methods_.clear();
    finished_ = false;
    if (d.vendor == "hikvision" || d.vendor == "hikvision_old") {
        res_.method = "Hikvision ISAPI";
        hikDisks();
    } else if (d.vendor == "dahua") {
        res_.method = "Dahua HTTP API";
        dahuaDisks();
    } else {
        res_.ok = false;
        finish();
        return;
    }
    next();
}

void DetailsCollector::onvif()
{
    emit progress(tr("Опрос ONVIF…"));
    if (!onvif_)
        onvif_ = new OnvifClient(this);
    onvif_->setTarget(dev_.host, dev_.httpPort, dev_.user, dev_.password);
    onvif_->syncClock([this](const QByteArray &timeXml) {
        onvif_->call(onvif_->deviceServiceUrl(), "<GetDeviceInformation xmlns=\"http://www.onvif.org/ver10/device/wsdl\"/>", true,
                     [this, timeXml](bool ok, const QByteArray &xml, const QString &err) {
            if (!ok) {
                errors_ << tr("ONVIF: %1").arg(err.isEmpty() ? tr("нет ответа") : err);
                tryNext();
                return;
            }
            res_.method = "ONVIF";
            const Record f = xmlRecords(xml, "GetDeviceInformationResponse").value(0);
            add(res_.general, tr("Производитель"), f.value("Manufacturer"));
            add(res_.general, tr("Модель"), f.value("Model"));
            add(res_.general, tr("Серийный номер"), f.value("SerialNumber"));
            add(res_.general, tr("Прошивка"), f.value("FirmwareVersion"));
            add(res_.general, tr("Аппаратный ID"), f.value("HardwareId"));

            // Время (ответ уже получен при синхронизации часов)
            if (!timeXml.isEmpty()) {
                const Record t = xmlRecords(timeXml, "SystemDateAndTime").value(0);
                const QString type = t.value("DateTimeType");
                add(res_.time, tr("Синхронизация"), type == "NTP" ? tr("по NTP") : type == "Manual" ? tr("вручную") : type);
                add(res_.time, tr("Часовой пояс"), bySuffix(t, "TimeZone/TZ"));
                add(res_.time, tr("Летнее время"), t.value("DaylightSavings") == "true" ? tr("да") : QString());
                const QDate ld(bySuffix(t, "LocalDateTime/Date/Year").toInt(), bySuffix(t, "LocalDateTime/Date/Month").toInt(),
                               bySuffix(t, "LocalDateTime/Date/Day").toInt());
                const QTime lt(bySuffix(t, "LocalDateTime/Time/Hour").toInt(), bySuffix(t, "LocalDateTime/Time/Minute").toInt(),
                               bySuffix(t, "LocalDateTime/Time/Second").toInt());
                if (ld.isValid())
                    add(res_.time, tr("Время устройства"), QDateTime(ld, lt).toString("yyyy-MM-dd HH:mm:ss"));
                const QDate ud(bySuffix(t, "UTCDateTime/Date/Year").toInt(), bySuffix(t, "UTCDateTime/Date/Month").toInt(),
                               bySuffix(t, "UTCDateTime/Date/Day").toInt());
                const QTime ut(bySuffix(t, "UTCDateTime/Time/Hour").toInt(), bySuffix(t, "UTCDateTime/Time/Minute").toInt(),
                               bySuffix(t, "UTCDateTime/Time/Second").toInt());
                if (ud.isValid())
                    checkClock(QDateTime(ud, ut, Qt::UTC), true);
            }
            const QString dev = "http://www.onvif.org/ver10/device/wsdl";
            soap(QString(), QString("<GetHostname xmlns=\"%1\"/>").arg(dev), [this](bool ok, const QByteArray &x) {
                if (ok)
                    res_.network.prepend({tr("Имя хоста"), xmlRecords(x, "HostnameInformation").value(0).value("Name")});
            });
            soap(QString(), QString("<GetNetworkInterfaces xmlns=\"%1\"/>").arg(dev), [this](bool ok, const QByteArray &x) {
                if (!ok)
                    return;
                for (const Record &r : xmlRecords(x, "NetworkInterfaces")) {
                    QString ip = bySuffix(r, "Manual/Address");
                    QString prefix = bySuffix(r, "Manual/PrefixLength");
                    const bool dhcp = bySuffix(r, "IPv4/Config/DHCP") == "true";
                    if (dhcp || ip.isEmpty()) {
                        ip = bySuffix(r, "FromDHCP/Address").isEmpty() ? ip : bySuffix(r, "FromDHCP/Address");
                        prefix = bySuffix(r, "FromDHCP/PrefixLength").isEmpty() ? prefix : bySuffix(r, "FromDHCP/PrefixLength");
                    }
                    add(res_.network, tr("IP-адрес"), ip.isEmpty() ? QString() : ip + (prefix.isEmpty() ? QString() : "/" + prefix) +
                                                                                 (dhcp ? " (DHCP)" : tr(" (статический)")));
                    add(res_.network, tr("MAC-адрес"), bySuffix(r, "Info/HwAddress"));
                    add(res_.network, tr("MTU"), bySuffix(r, "Info/MTU"));
                }
            });
            soap(QString(), QString("<GetNetworkDefaultGateway xmlns=\"%1\"/>").arg(dev), [this](bool ok, const QByteArray &x) {
                if (ok)
                    add(res_.network, tr("Шлюз"), xmlRecords(x, "NetworkGateway").value(0).value("IPv4Address"));
            });
            soap(QString(), QString("<GetDNS xmlns=\"%1\"/>").arg(dev), [this](bool ok, const QByteArray &x) {
                if (!ok)
                    return;
                QStringList dns;
                QXmlStreamReader r(x);
                while (!r.atEnd())
                    if (r.readNext() == QXmlStreamReader::StartElement && r.name() == QLatin1String("IPv4Address"))
                        dns << r.readElementText().trimmed();
                add(res_.network, tr("DNS"), dns.join(", "));
            });
            soap(QString(), QString("<GetNetworkProtocols xmlns=\"%1\"/>").arg(dev), [this](bool ok, const QByteArray &x) {
                if (!ok)
                    return;
                QStringList ports;
                for (const Record &r : xmlRecords(x, "NetworkProtocols"))
                    if (r.value("Enabled") != "false")
                        ports << QString("%1 %2").arg(r.value("Name"), r.value("Port"));
                add(res_.network, tr("Порты служб"), ports.join(", "));
            });
            soap(QString(), QString("<GetNTP xmlns=\"%1\"/>").arg(dev), [this](bool ok, const QByteArray &x) {
                if (!ok) {
                    res_.notes << tr("NTP: устройство не сообщает настройки по ONVIF");
                    return;
                }
                const Record r = xmlRecords(x, "NTPInformation").value(0);
                const bool dhcp = r.value("FromDHCP") == "true";
                QStringList servers;
                QXmlStreamReader rd(x);
                bool inList = false;
                while (!rd.atEnd()) {
                    rd.readNext();
                    const auto n = rd.name();
                    if (rd.isStartElement() && (n == QLatin1String("NTPManual") || n == QLatin1String("NTPFromDHCP")))
                        inList = true;
                    else if (rd.isEndElement() && (n == QLatin1String("NTPManual") || n == QLatin1String("NTPFromDHCP")))
                        inList = false;
                    else if (inList && rd.isStartElement() &&
                             (n == QLatin1String("DNSname") || n == QLatin1String("IPv4Address") || n == QLatin1String("IPv6Address"))) {
                        const QString s = rd.readElementText().trimmed();
                        if (!s.isEmpty() && !servers.contains(s))
                            servers << s;
                    }
                }
                add(res_.time, tr("NTP-сервер"), servers.isEmpty() ? tr("не задан") : servers.join(", ") + (dhcp ? tr(" (от DHCP)") : QString()));
            });
            // Адреса служб: Media2 умеет H.265, Media1 есть у всех
            auto media1 = std::make_shared<QString>(), media2 = std::make_shared<QString>();
            soap(QString(), QString("<GetServices xmlns=\"%1\"><IncludeCapability>false</IncludeCapability></GetServices>").arg(dev),
                 [this, media1, media2](bool ok, const QByteArray &x) {
                     if (!ok)
                         return;
                     for (const Record &r : xmlRecords(x, "Service")) {
                         const QString ns = r.value("Namespace"), addr = r.value("XAddr");
                         if (ns.contains("ver20/media/wsdl"))
                             *media2 = onvif_->fixedUrl(addr);
                         else if (ns.contains("ver10/media/wsdl"))
                             *media1 = onvif_->fixedUrl(addr);
                     }
                 });
            task([this, media1, media2] {
                const bool v2 = !media2->isEmpty();
                const QString url = v2 ? *media2
                                       : (media1->isEmpty() ? QString("http://%1:%2/onvif/media_service").arg(dev_.host).arg(dev_.httpPort)
                                                            : *media1);
                const QString body = v2 ? "<GetProfiles xmlns=\"http://www.onvif.org/ver20/media/wsdl\"><Type>All</Type></GetProfiles>"
                                        : "<GetProfiles xmlns=\"http://www.onvif.org/ver10/media/wsdl\"/>";
                onvif_->call(url, body, true, [this, v2](bool ok, const QByteArray &x, const QString &) {
                    if (!ok) {
                        res_.notes << tr("Форматы потоков: устройство не отдало профили ONVIF");
                        next();
                        return;
                    }
                    struct P {
                        QString source;
                        StreamFormat f;
                    };
                    QVector<P> profiles;
                    QStringList sources;
                    const QString enc = v2 ? "VideoEncoder" : "VideoEncoderConfiguration";
                    const QString aenc = v2 ? "AudioEncoder" : "AudioEncoderConfiguration";
                    for (const Record &r : xmlRecords(x, "Profiles")) {
                        P p;
                        p.source = bySuffix(r, (v2 ? "VideoSource" : "VideoSourceConfiguration") + QString("/SourceToken"));
                        p.f.codec = bySuffix(r, enc + "/Encoding");
                        p.f.width = bySuffix(r, enc + "/Resolution/Width").toInt();
                        p.f.height = bySuffix(r, enc + "/Resolution/Height").toInt();
                        p.f.fps = bySuffix(r, enc + "/RateControl/FrameRateLimit").toDouble();
                        p.f.kbps = bySuffix(r, enc + "/RateControl/BitrateLimit").toInt();
                        const QString cbr = bySuffix(r, enc + "/RateControl@ConstantBitRate");
                        if (!cbr.isEmpty())
                            p.f.rateControl = cbr == "true" ? "CBR" : "VBR";
                        p.f.audio = bySuffix(r, aenc + "/Encoding");
                        if (p.f.codec == "H264")
                            p.f.codec = "H.264";
                        else if (p.f.codec == "H265")
                            p.f.codec = "H.265";
                        if (!p.f.known())
                            continue;
                        if (p.source.isEmpty())
                            p.source = r.value("@token");
                        if (!sources.contains(p.source))
                            sources << p.source;
                        profiles.push_back(p);
                    }
                    for (int i = 0; i < sources.size(); ++i) {
                        QVector<StreamFormat> fs;
                        for (const auto &p : profiles)
                            if (p.source == sources[i])
                                fs.push_back(p.f);
                        std::stable_sort(fs.begin(), fs.end(), [](const StreamFormat &a, const StreamFormat &b) {
                            return a.width * a.height > b.width * b.height;
                        });
                        ChannelDetail &c = chan(dev_.firstChannel + i);
                        c.main = fs.value(0);
                        if (fs.size() > 1)
                            c.sub = fs[1];
                    }
                    next();
                });
            });
            res_.notes << tr("Состояние дисков по ONVIF не передаётся — смотрите веб-интерфейс устройства");
            next();
        });
    });
}
