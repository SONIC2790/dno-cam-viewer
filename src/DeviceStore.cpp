#include <QUrl>
#include "DeviceStore.h"
#include "Crypto.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QDateTime>
#include <QSaveFile>
#include <QSignalBlocker>
#include <tuple>
#include <QSettings>
#include <QStandardPaths>
#include <QUuid>

#include <algorithm>

static QString newId() { return QUuid::createUuid().toString(QUuid::WithoutBraces).left(13); }

// Старый формат (до шифрования): пароль только «замаскирован». Читается для перехода на шифрование.
static QString obfuscate(const QString &s)
{
    QByteArray b = s.toUtf8();
    for (int i = 0; i < b.size(); ++i)
        b[i] = char(b[i] ^ (0x5A + i * 7));
    return QString::fromLatin1(b.toBase64());
}
static QString deobfuscate(const QString &s)
{
    QByteArray b = QByteArray::fromBase64(s.toLatin1());
    for (int i = 0; i < b.size(); ++i)
        b[i] = char(b[i] ^ (0x5A + i * 7));
    return QString::fromUtf8(b);
}

DeviceStore::DeviceStore(QObject *parent) : QObject(parent)
{
    const QString dir = configDir();
    QDir().mkpath(dir);
    path_ = dir + "/camviewer.json";
    saveTimer_.setSingleShot(true);
    saveTimer_.setInterval(500);
    connect(&saveTimer_, &QTimer::timeout, this, [this] { save(); });
}

bool DeviceStore::load()
{
    QFile f(path_);
    if (!f.open(QIODevice::ReadOnly)) {
        currentView_ = addView(tr("Основной"), "4x4");
        // Файл удалили, а настройки доступа уже были — не открываемся без защиты
        if (QSettings().value(kSealedKey).toBool())
            securityTampered_ = true;
        return false;
    }
    const QJsonObject root = QJsonDocument::fromJson(f.readAll()).object();

    bool migrate = false;
    lostPasswords_ = 0;
    groups_.clear();
    for (const auto &v : root["groups"].toArray()) {
        const auto o = v.toObject();
        groups_.push_back({o["id"].toString(), o["name"].toString(), o["parent"].toString()});
    }
    devices_.clear();
    for (const auto &v : root["devices"].toArray()) {
        const auto o = v.toObject();
        DeviceInfo d;
        d.id = o["id"].toString();
        d.name = o["name"].toString();
        d.vendor = o["vendor"].toString("dahua");
        d.type = o["type"].toString("IPC");
        d.host = o["host"].toString();
        d.port = o["port"].toInt(37777);
        d.rtspPort = o["rtspPort"].toInt(554);
        d.httpPort = o["httpPort"].toInt(80);
        d.user = o["user"].toString();
        if (o.contains("passEnc")) {
            bool ok = true;
            d.password = Crypto::unprotectLocal(o["passEnc"].toString(), &ok);
            if (!ok)
                ++lostPasswords_; // файл настроек с другого компьютера или ключ удалён
        } else if (o.contains("pass")) {
            d.password = deobfuscate(o["pass"].toString());
            migrate = !d.password.isEmpty(); // пересохранить уже зашифрованным
        }
        d.channels = std::max(1, o["channels"].toInt(1));
        d.firstChannel = o["firstChannel"].toInt(1);
        d.model = o["model"].toString();
        d.serial = o["serial"].toString();
        d.firmware = o["firmware"].toString();
        d.groupId = o["group"].toString();
        d.tcp = o["tcp"].toBool(true);
        d.trustSelfSigned = o["trustSelfSigned"].toBool(false);
        d.customMain = o["customMain"].toString();
        d.customSub = o["customSub"].toString();
        for (const auto &u : o["onvifUris"].toArray()) {
            const auto uo = u.toObject();
            d.onvifUris.push_back({uo["main"].toString(), uo["sub"].toString(), uo["sourceToken"].toString()});
        }
        const auto names = o["channelNames"].toObject();
        for (auto it = names.begin(); it != names.end(); ++it)
            d.channelNames.insert(it.key().toInt(), it.value().toString());
        const auto aliases = o["channelAliases"].toObject();
        for (auto it = aliases.begin(); it != aliases.end(); ++it)
            if (!it.value().toString().trimmed().isEmpty())
                d.channelAliases.insert(it.key().toInt(), it.value().toString());
        devices_.push_back(d);
    }
    views_.clear();
    for (const auto &v : root["views"].toArray()) {
        const auto o = v.toObject();
        ViewInfo w;
        w.id = o["id"].toString();
        w.name = o["name"].toString();
        w.layout = o["layout"].toString("4x4");
        for (const auto &c : o["cells"].toArray())
            w.cells.push_back(c.toString());
        for (const auto &c : o["streams"].toArray())
            w.streams.push_back(c.toInt());
        views_.push_back(w);
    }
    currentView_ = root["currentView"].toString();
    hwDecode_ = root["hwDecode"].toString("auto");
    mainThreshold_ = root["mainStreamThreshold"].toInt(540);
    recordDir_ = root["recordDir"].toString();
    snapshotDir_ = root["snapshotDir"].toString();
    monitors_.clear();
    for (const auto &v : root["monitors"].toArray()) {
        const auto o = v.toObject();
        monitors_.push_back({o["screen"].toString(), o["title"].toString(), o["view"].toString(), o["autoOpen"].toBool()});
    }
    mainScreen_ = root["mainScreen"].toString();
    recordTasks_.clear();
    for (const auto &v : root["recordTasks"].toArray()) {
        const RecordTask t = RecordTask::fromJson(v.toObject());
        if (!t.id.isEmpty())
            recordTasks_.push_back(t);
    }
    const QJsonObject sec = verifiedSecurity(root["security"].toObject());
    securityOn_ = sec["enabled"].toBool(false);
    exitNeedsAdmin_ = sec["exitNeedsAdmin"].toBool(false);
    lockOnTray_ = sec["lockOnTray"].toBool(true);
    autoLockMin_ = sec["autoLockMinutes"].toInt(0);
    lastUser_ = sec["lastUser"].toString();
    users_.clear();
    for (const auto &v : sec["users"].toArray()) {
        const auto o = v.toObject();
        User u{o["name"].toString(), o["role"].toString("operator"), o["salt"].toString(), o["hash"].toString()};
        u.allCams = o["allCams"].toBool(true);
        for (const auto &c : o["cams"].toArray())
            u.cams << c.toString();
        if (o.contains("allArch")) {
            u.allArch = o["allArch"].toBool(true);
            for (const auto &c : o["arch"].toArray())
                u.arch << c.toString();
        } else { // настройки до разделения прав: архив — как живое видео
            u.allArch = u.allCams;
            u.arch = u.cams;
        }
        users_.push_back(u);
    }
    autoLogin_ = sec["autoLogin"].toString();
    if (views_.isEmpty())
        addView(tr("Основной"), "4x4");
    if (!view(currentView_))
        currentView_ = views_.first().id;
    if ((migrate || needResave_) && Crypto::localKeyAvailable() && !securityTampered_)
        save(); // убрать из файла пароли в старом виде; подписать / восстановить раздел доступа
    needResave_ = false;
    return true;
}

bool DeviceStore::save()
{
    saveTimer_.stop();
    if (remote_) return !archiveTree_ && saveClient();
    return !securityTampered_ && writeConfig(configJson(false));
}

bool DeviceStore::saveDialogSettings(const std::function<void()> &apply)
{
    // До записи файла изменения диалога не должны попасть к подписчикам или в отложенное сохранение.
    const QSignalBlocker block(this);
    auto fields = std::tie(recordDir_, snapshotDir_, exportDir_, mainThreshold_, hwDecode_, users_, autoLogin_,
                           securityOn_, exitNeedsAdmin_, lockOnTray_, autoLockMin_, monitors_, mainScreen_,
                           currentView_, recordTasks_);
    const auto previous = std::apply([](const auto &...values) { return std::make_tuple(values...); }, fields);
    const bool pending = saveTimer_.isActive();
    apply();
    if (save())
        return true;
    fields = previous;
    if (pending)
        scheduleSave();
    return false;
}

QJsonObject DeviceStore::portableConfig() const
{
    return configJson(true);
}

QJsonObject DeviceStore::configJson(bool portable) const
{
    QJsonArray ga, da, va;
    const bool keyOk = !portable && Crypto::localKeyAvailable();
    for (const auto &g : groups_)
        ga.append(QJsonObject{{"id", g.id}, {"name", g.name}, {"parent", g.parentId}});
    for (const auto &d : devices_) {
        QJsonArray uris;
        for (const auto &u : d.onvifUris)
            uris.append(QJsonObject{{"main", u.main}, {"sub", u.sub}, {"sourceToken", u.sourceToken}});
        QJsonObject names;
        for (auto it = d.channelNames.begin(); it != d.channelNames.end(); ++it)
            names.insert(QString::number(it.key()), it.value());
        QJsonObject aliases;
        for (auto it = d.channelAliases.begin(); it != d.channelAliases.end(); ++it)
            aliases.insert(QString::number(it.key()), it.value());
        QJsonObject o{{"id", d.id},
                              {"name", d.name},
                              {"vendor", d.vendor},
                              {"type", d.type},
                              {"host", d.host},
                              {"port", d.port},
                              {"rtspPort", d.rtspPort},
                              {"httpPort", d.httpPort},
                              {"user", d.user},
                              {"channels", d.channels},
                              {"firstChannel", d.firstChannel},
                              {"model", d.model},
                              {"serial", d.serial},
                              {"firmware", d.firmware},
                              {"group", d.groupId},
                              {"tcp", d.tcp},
                              {"trustSelfSigned", d.trustSelfSigned},
                              {"customMain", d.customMain},
                              {"customSub", d.customSub},
                              {"onvifUris", uris},
                              {"channelNames", names},
                              {"channelAliases", aliases}};
        // Пароль — только зашифрованным ключом этого компьютера
        if (portable)
            o.insert("password", d.password); // только внутри защищённого файла переноса
        else if (keyOk)
            o.insert("passEnc", Crypto::protectLocal(d.password));
        else
            o.insert("pass", obfuscate(d.password)); // ключ создать не удалось (нет доступа к папке настроек)
        da.append(o);
    }
    for (const auto &w : views_) {
        QJsonArray cells;
        for (const auto &c : w.cells)
            cells.append(c);
        QJsonArray streams;
        for (int m : w.streams)
            streams.append(m);
        va.append(QJsonObject{{"id", w.id}, {"name", w.name}, {"layout", w.layout}, {"cells", cells}, {"streams", streams}});
    }
    QJsonArray ua;
    for (const auto &u : users_)
        ua.append(QJsonObject{{"name", u.name}, {"role", u.role}, {"salt", u.salt}, {"hash", u.hash},
                              {"allCams", u.allCams}, {"cams", QJsonArray::fromStringList(u.cams)},
                              {"allArch", u.allArch}, {"arch", QJsonArray::fromStringList(u.arch)}});
    QJsonObject sec{{"enabled", securityOn_},
                    {"exitNeedsAdmin", exitNeedsAdmin_},
                    {"lockOnTray", lockOnTray_},
                    {"autoLockMinutes", autoLockMin_},
                    {"lastUser", lastUser_},
                    {"autoLogin", autoLogin_},
                    {"users", ua}};
    QJsonArray ma;
    for (const auto &m : monitors_)
        ma.append(QJsonObject{{"screen", m.screen}, {"title", m.title}, {"view", m.viewId}, {"autoOpen", m.autoOpen}});
    QJsonArray rta;
    for (const auto &t : recordTasks_)
        rta.append(t.toJson());
    return QJsonObject{{"version", 2},
                           {"recordTasks", rta},
                           {"monitors", ma},
                           {"mainScreen", mainScreen_},
                           {"groups", ga},
                           {"devices", da},
                           {"views", va},
                           {"currentView", currentView_},
                           {"hwDecode", hwDecode_},
                           {"mainStreamThreshold", mainThreshold_},
                           {"recordDir", recordDir_},
                           {"snapshotDir", snapshotDir_},
                           {"security", sec}};
}

bool DeviceStore::writeConfig(QJsonObject root)
{
    auto sec = root.value("security").toObject();
    const QString seal = Crypto::protectLocal(QString::fromUtf8(QJsonDocument(sec).toJson(QJsonDocument::Compact)));
    if (!seal.isEmpty()) {
        sec["seal"] = seal;
        root["security"] = sec;
    }
    QSaveFile f(path_);
    if (!f.open(QIODevice::WriteOnly))
        return false;
    const QByteArray data = QJsonDocument(root).toJson(QJsonDocument::Indented);
    if (f.write(data) != data.size() || !f.commit())
        return false;
    if (!seal.isEmpty()) {
        QSettings st;
        st.setValue(kSealKey, seal);
        st.setValue(kSealedKey, true);
    }
    return true;
}

bool DeviceStore::writeImportedConfig(QJsonObject root)
{
    if (!Crypto::localKeyAvailable())
        return false;
    QJsonArray devices;
    for (const auto &value : root.value("devices").toArray()) {
        auto device = value.toObject();
        const QString password = device.take("password").toString();
        const QString encrypted = Crypto::protectLocal(password);
        if (!password.isEmpty() && encrypted.isEmpty())
            return false;
        device.remove("pass");
        device["passEnc"] = encrypted;
        devices.append(device);
    }
    root["devices"] = devices;
    auto security = root.value("security").toObject();
    security.remove("seal");
    root["security"] = security;
    return writeConfig(root);
}

void DeviceStore::scheduleSave() { if (!archiveTree_) saveTimer_.start(); }

// ---------------- Перенос дерева на другой компьютер ----------------

bool DeviceStore::looksLikeTree(const QByteArray &head) { return head.contains("\"dnocamTree\""); }

QByteArray DeviceStore::exportTree(const QString &passphrase) const
{
    const bool enc = !passphrase.isEmpty();
    Crypto::PassKey key;
    if (enc)
        key = Crypto::deriveKey(passphrase);

    QJsonArray ga;
    for (const auto &g : groups_)
        ga.append(QJsonObject{{"id", g.id}, {"name", g.name}, {"parent", g.parentId}});

    QJsonArray da;
    for (const auto &d : devices_) {
        QJsonArray uris;
        for (const auto &u : d.onvifUris)
            uris.append(QJsonObject{{"main", u.main}, {"sub", u.sub}, {"sourceToken", u.sourceToken}});
        QJsonObject names, aliases;
        for (auto it = d.channelNames.begin(); it != d.channelNames.end(); ++it)
            names.insert(QString::number(it.key()), it.value());
        for (auto it = d.channelAliases.begin(); it != d.channelAliases.end(); ++it)
            aliases.insert(QString::number(it.key()), it.value());
        QJsonObject o{{"id", d.id},
                      {"name", d.name},
                      {"vendor", d.vendor},
                      {"type", d.type},
                      {"host", d.host},
                      {"port", d.port},
                      {"rtspPort", d.rtspPort},
                      {"httpPort", d.httpPort},
                      {"user", d.user},
                      {"channels", d.channels},
                      {"firstChannel", d.firstChannel},
                      {"model", d.model},
                      {"serial", d.serial},
                      {"firmware", d.firmware},
                      {"group", d.groupId},
                      {"tcp", d.tcp},
                      {"trustSelfSigned", d.trustSelfSigned},
                      {"customMain", d.customMain},
                      {"customSub", d.customSub},
                      {"onvifUris", uris},
                      {"channelNames", names},
                      {"channelAliases", aliases}};
        if (enc && !d.password.isEmpty())
            o.insert("passExport", Crypto::seal(d.password, key)); // «pwd1:…», открытым текстом пароль не пишется
        da.append(o);
    }

    QJsonArray va;
    for (const auto &w : views_) {
        QJsonArray cells;
        for (const auto &c : w.cells)
            cells.append(c);
        QJsonArray streams;
        for (int m : w.streams)
            streams.append(m);
        va.append(QJsonObject{{"id", w.id}, {"name", w.name}, {"layout", w.layout}, {"cells", cells}, {"streams", streams}});
    }

    const QJsonObject root{{"dnocamTree", 1},
                           {"exported", QDateTime::currentDateTime().toString(Qt::ISODate)},
                           {"encrypted", enc},
                           {"groups", ga},
                           {"devices", da},
                           {"views", va},
                           {"currentView", currentView_}};
    return QJsonDocument(root).toJson(QJsonDocument::Indented);
}

bool DeviceStore::treeHasPasswords(const QByteArray &data)
{
    const QJsonArray devs = QJsonDocument::fromJson(data).object()["devices"].toArray();
    for (const auto &v : devs)
        if (Crypto::isSealed(v.toObject()["passExport"].toString()))
            return true;
    return false;
}

bool DeviceStore::importTree(const QByteArray &data, const QString &passphrase, ImportStat *stat, bool *wrongPass,
                             QString *error)
{
    if (wrongPass)
        *wrongPass = false;
    QJsonParseError pe{};
    const QJsonObject root = QJsonDocument::fromJson(data, &pe).object();
    if (pe.error != QJsonParseError::NoError || !root.contains("dnocamTree")) {
        if (error)
            *error = tr("Это не файл переноса DNO.CAM.");
        return false;
    }
    const QJsonArray devs = root["devices"].toArray();

    // Пароль файла: пустой — зашифрованные пароли пропускаем; непустой и неверный — не импортируем, просим повторить
    QString sample;
    for (const auto &v : devs) {
        const QString s = v.toObject()["passExport"].toString();
        if (Crypto::isSealed(s)) {
            sample = s;
            break;
        }
    }
    QHash<QByteArray, QByteArray> keyCache;
    bool decryptOk = false;
    if (!passphrase.isEmpty() && !sample.isEmpty()) {
        Crypto::unseal(sample, passphrase, &decryptOk, &keyCache);
        if (!decryptOk) {
            if (wrongPass)
                *wrongPass = true;
            return false;
        }
    }

    auto groupExists = [&](const QString &id) {
        for (const auto &g : groups_)
            if (g.id == id)
                return true;
        return false;
    };

    ImportStat st;
    // Группы — с сохранением id (ссылки видов и устройств остаются валидны)
    for (const auto &v : root["groups"].toArray()) {
        const auto o = v.toObject();
        const QString id = o["id"].toString();
        if (id.isEmpty() || groupExists(id))
            continue;
        groups_.push_back({id, o["name"].toString(), o["parent"].toString()});
        ++st.groups;
    }
    for (auto &g : groups_) // родитель мог не попасть в файл
        if (!g.parentId.isEmpty() && !groupExists(g.parentId))
            g.parentId.clear();

    // Устройства — с сохранением id; пропускаем уже имеющиеся (тот же id или host+логин+адрес)
    for (const auto &v : devs) {
        const auto o = v.toObject();
        DeviceInfo d;
        d.id = o["id"].toString();
        d.host = o["host"].toString();
        d.user = o["user"].toString();
        d.customMain = o["customMain"].toString();
        const bool dup = (!d.id.isEmpty() && device(d.id)) ||
                         std::any_of(devices_.begin(), devices_.end(), [&](const DeviceInfo &x) {
                             return x.host == d.host && x.user == d.user && x.customMain == d.customMain;
                         });
        if (dup) {
            ++st.skipped;
            continue;
        }
        d.name = o["name"].toString();
        d.vendor = o["vendor"].toString("dahua");
        d.type = o["type"].toString("IPC");
        d.port = o["port"].toInt(37777);
        d.rtspPort = o["rtspPort"].toInt(554);
        d.httpPort = o["httpPort"].toInt(80);
        d.channels = std::max(1, o["channels"].toInt(1));
        d.firstChannel = o["firstChannel"].toInt(1);
        d.model = o["model"].toString();
        d.serial = o["serial"].toString();
        d.firmware = o["firmware"].toString();
        d.groupId = o["group"].toString();
        d.tcp = o["tcp"].toBool(true);
        d.trustSelfSigned = o["trustSelfSigned"].toBool(false);
        d.customSub = o["customSub"].toString();
        for (const auto &u : o["onvifUris"].toArray()) {
            const auto uo = u.toObject();
            d.onvifUris.push_back({uo["main"].toString(), uo["sub"].toString(), uo["sourceToken"].toString()});
        }
        const auto names = o["channelNames"].toObject();
        for (auto it = names.begin(); it != names.end(); ++it)
            d.channelNames.insert(it.key().toInt(), it.value().toString());
        const auto aliases = o["channelAliases"].toObject();
        for (auto it = aliases.begin(); it != aliases.end(); ++it)
            if (!it.value().toString().trimmed().isEmpty())
                d.channelAliases.insert(it.key().toInt(), it.value().toString());
        const QString s = o["passExport"].toString();
        if (!s.isEmpty()) {
            bool ok = false;
            d.password = decryptOk ? Crypto::unseal(s, passphrase, &ok, &keyCache) : QString();
            if (!ok)
                ++st.noPass;
        }
        if (!d.groupId.isEmpty() && !groupExists(d.groupId))
            d.groupId.clear();
        devices_.push_back(d);
        ++st.devices;
    }

    // Виды — добавить отсутствующие (ячейки ссылаются на сохранённые id устройств)
    auto viewExists = [&](const QString &id) {
        for (const auto &w : views_)
            if (w.id == id)
                return true;
        return false;
    };
    for (const auto &v : root["views"].toArray()) {
        const auto o = v.toObject();
        if (o["id"].toString().isEmpty() || viewExists(o["id"].toString()))
            continue;
        ViewInfo w;
        w.id = o["id"].toString();
        w.name = o["name"].toString();
        w.layout = o["layout"].toString("4x4");
        for (const auto &c : o["cells"].toArray())
            w.cells.push_back(c.toString());
        for (const auto &c : o["streams"].toArray())
            w.streams.push_back(c.toInt());
        views_.push_back(w);
        ++st.views;
    }
    if (currentView_.isEmpty())
        currentView_ = root["currentView"].toString();

    if (stat)
        *stat = st;
    save();
    emit devicesChanged();
    return true;
}

QString DeviceStore::recordDir() const
{
    if (!recordDir_.isEmpty())
        return recordDir_;
    return QStandardPaths::writableLocation(QStandardPaths::MoviesLocation) + "/DNO.CAM Viewer";
}

QString DeviceStore::snapshotDir() const
{
    if (!snapshotDir_.isEmpty())
        return snapshotDir_;
    return QStandardPaths::writableLocation(QStandardPaths::PicturesLocation) + "/DNO.CAM Viewer";
}

// ---------------- Группы ----------------

const GroupInfo *DeviceStore::group(const QString &id) const
{
    for (const auto &g : groups_)
        if (g.id == id)
            return &g;
    return nullptr;
}

QString DeviceStore::groupPath(const QString &id) const
{
    QStringList parts;
    QString cur = id;
    for (int guard = 0; !cur.isEmpty() && guard < 64; ++guard) {
        const GroupInfo *g = group(cur);
        if (!g)
            break;
        parts.prepend(g->name);
        cur = g->parentId;
    }
    return parts.isEmpty() ? tr("По умолчанию") : parts.join(" / ");
}

QString DeviceStore::addGroup(const QString &name, const QString &parentId)
{
    GroupInfo g{newId(), name, parentId};
    groups_.push_back(g);
    scheduleSave();
    emit devicesChanged();
    return g.id;
}

void DeviceStore::renameGroup(const QString &id, const QString &name)
{
    for (auto &g : groups_)
        if (g.id == id) {
            g.name = name;
            scheduleSave();
            emit devicesChanged();
        }
}

bool DeviceStore::isDescendant(const QString &groupId, const QString &ancestorId) const
{
    QString cur = groupId;
    for (int guard = 0; !cur.isEmpty() && guard < 1000; ++guard) {
        if (cur == ancestorId)
            return true;
        const GroupInfo *g = group(cur);
        cur = g ? g->parentId : QString();
    }
    return false;
}

void DeviceStore::moveGroup(const QString &id, const QString &newParent)
{
    if (id == newParent || (!newParent.isEmpty() && isDescendant(newParent, id)))
        return;
    for (auto &g : groups_)
        if (g.id == id) {
            g.parentId = newParent;
            scheduleSave();
            emit devicesChanged();
        }
}

void DeviceStore::removeGroup(const QString &id)
{
    const GroupInfo *g = group(id);
    if (!g)
        return;
    const QString parent = g->parentId;
    for (auto &d : devices_)
        if (d.groupId == id)
            d.groupId = parent;
    for (auto &c : groups_)
        if (c.parentId == id)
            c.parentId = parent;
    groups_.erase(std::remove_if(groups_.begin(), groups_.end(), [&](const GroupInfo &x) { return x.id == id; }),
                  groups_.end());
    scheduleSave();
    emit devicesChanged();
}

// ---------------- Устройства ----------------

const DeviceInfo *DeviceStore::device(const QString &id) const
{
    for (const auto &d : devices_)
        if (d.id == id)
            return &d;
    return nullptr;
}

const DeviceInfo *DeviceStore::deviceByHost(const QString &host) const
{
    for (const auto &d : devices_)
        if (d.host.compare(host, Qt::CaseInsensitive) == 0)
            return &d;
    return nullptr;
}

bool DeviceStore::saveRemoteDevice(DeviceInfo device,bool remove)
{
    const auto previous = devices_;
    const bool pending = saveTimer_.isActive();
    const bool added = device.id.isEmpty();
    if (added) {
        device.id = newId();
        devices_.append(device);
    } else {
        for (int i=0; i<devices_.size(); ++i) {
            if (devices_[i].id!=device.id) continue;
            if (remove) devices_.removeAt(i);
            else devices_[i]=device;
            break;
        }
    }
    if (!save()) {
        devices_ = previous;
        if (pending) scheduleSave();
        return false;
    }
    if (remove) online_.remove(device.id);
    emit devicesChanged();
    if (!added) emit deviceUpdated(device.id);
    return true;
}

QString DeviceStore::addDevice(DeviceInfo d)
{
    if (d.id.isEmpty())
        d.id = newId();
    if (d.name.isEmpty())
        d.name = d.host;
    devices_.push_back(d);
    scheduleSave();
    emit devicesChanged();
    return d.id;
}

void DeviceStore::updateDevice(const DeviceInfo &d)
{
    for (auto &x : devices_)
        if (x.id == d.id) {
            const auto aliases = x.channelAliases; // локальные имена меняются только через setChannelAlias
            x = d;
            x.channelAliases = aliases;
            scheduleSave();
            emit devicesChanged();
            emit deviceUpdated(d.id);
            return;
        }
}

void DeviceStore::moveDevice(const QString &id, const QString &groupId)
{
    for (auto &d : devices_)
        if (d.id == id && d.groupId != groupId) {
            d.groupId = groupId;
            scheduleSave();
            emit devicesChanged();
        }
}

void DeviceStore::removeDevices(const QVector<QString> &ids)
{
    devices_.erase(std::remove_if(devices_.begin(), devices_.end(),
                                  [&](const DeviceInfo &d) { return ids.contains(d.id); }),
                   devices_.end());
    for (const auto &id : ids) {
        online_.remove(id);
        emit deviceUpdated(id);
    }
    scheduleSave();
    emit devicesChanged();
}

QVector<QString> DeviceStore::devicesInGroup(const QString &groupId, bool recursive) const
{
    QVector<QString> out;
    for (const auto &d : devices_)
        if (d.groupId == groupId || (recursive && !d.groupId.isEmpty() && isDescendant(d.groupId, groupId)))
            out.push_back(d.id);
    return out;
}

void DeviceStore::setChannelAlias(const QString &deviceId, int channel, const QString &name)
{
    for (auto &d : devices_)
        if (d.id == deviceId) {
            const QString n = name.trimmed();
            if (n.isEmpty())
                d.channelAliases.remove(channel);
            else
                d.channelAliases.insert(channel, n);
            scheduleSave();
            emit devicesChanged();
            emit namesChanged(deviceId);
            return;
        }
}

bool DeviceStore::channel(const QString &id, CameraInfo *out) const
{
    QString devId;
    int ch = 0;
    if (!parseChannelId(id, &devId, &ch))
        return false;
    const DeviceInfo *d = device(devId);
    if (!d || ch < d->firstChannel || ch >= d->firstChannel + d->channels)
        return false;
    if (remote_) {
        if (!visible(id)) return false;
        if (out) {
            const auto c = remote_->channels.value(id);
            out->id = id;
            out->deviceId = devId;
            out->channel = ch;
            out->name = c["name"].toString();
            const auto path = QStringLiteral("/api/live?cam=") + QString::fromLatin1(QUrl::toPercentEncoding(id));
            out->mainUrl = path + "&q=main";
            out->subUrl = c["sub"].toBool() ? path + "&q=sub" : QString();
            out->tcp = true;
        }
        return true;
    }
    if (out)
        *out = makeChannel(*d, ch);
    return true;
}

QVector<QString> DeviceStore::channelsOfDevice(const QString &deviceId) const
{
    QVector<QString> out;
    if (const DeviceInfo *d = device(deviceId))
        for (int i = 0; i < d->channels; ++i) {
            const QString id = channelId(d->id, d->firstChannel + i);
            if (visible(id)) // только каналы, доступные вошедшему пользователю
                out.push_back(id);
        }
    return out;
}

const DeviceStore::User *DeviceStore::user(const QString &name) const
{
    for (const auto &u : users_)
        if (u.name == name)
            return &u;
    return nullptr;
}

// Раздел «security» из файла сверяется с зашифрованной копией (seal в файле, затем копия в настройках программы).
// Совпадает — как есть; отличается — берётся копия (правка вне программы отменяется, securityRestored);
// копии нет или не расшифровывается, а раздел уже подписывался — securityTampered (программа не запускается).
// Подписи никогда не было (настройки старой версии) — принимается как есть и подписывается при сохранении.
QJsonObject DeviceStore::verifiedSecurity(const QJsonObject &fileSec)
{
    QJsonObject plain = fileSec;
    const QString fileSeal = plain.take("seal").toString();
    if (!Crypto::localKeyAvailable())
        return plain;
    QSettings st;
    const QString regSeal = st.value(kSealKey).toString();
    for (const QString &blob : {fileSeal, regSeal}) {
        if (blob.isEmpty())
            continue;
        bool ok = false;
        const QString json = Crypto::unprotectLocal(blob, &ok);
        const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8());
        if (!ok || !doc.isObject())
            continue;
        const QJsonObject trusted = doc.object();
        if (trusted != plain || blob != fileSeal) {
            securityRestored_ = true;
            needResave_ = true;
        }
        if (regSeal != blob)
            needResave_ = true; // копию в настройках программы удалили или она старая
        return trusted;
    }
    if (!fileSeal.isEmpty() || !regSeal.isEmpty() || st.value(kSealedKey).toBool()) {
        securityTampered_ = true;
        return plain;
    }
    needResave_ = true; // первая подпись
    return plain;
}

bool DeviceStore::canSee(const QString &userName, const QString &chId, Right r) const
{
    if (userName.isEmpty())
        return true;
    const User *u = user(userName);
    if (!u)
        return false;
    if (u->role == "admin")
        return true;
    const bool live = u->allCams || u->cams.contains(chId);
    const bool arch = u->allArch || u->arch.contains(chId);
    return r == Right::Live ? live : r == Right::Archive ? arch : (live || arch);
}

void DeviceStore::setViewer(const QString &u)
{
    viewer_ = u;
    emit accessChanged();
}

QVector<QString> DeviceStore::channelsInGroup(const QString &groupId) const
{
    QVector<QString> out;
    for (const auto &id : devicesInGroup(groupId, true))
        out += channelsOfDevice(id);
    return out;
}

void DeviceStore::setOnline(const QString &deviceId, bool on)
{
    const Online v = on ? Online::Online : Online::Offline;
    if (online_.value(deviceId, Online::Unknown) == v)
        return;
    online_[deviceId] = v;
    emit onlineChanged(deviceId);
}

int DeviceStore::onlineCount() const
{
    int n = 0;
    for (const auto &d : devices_)
        if (online_.value(d.id) == Online::Online)
            ++n;
    return n;
}

// ---------------- Виды ----------------

const DeviceStore::MonitorCfg *DeviceStore::monitor(const QString &screen) const
{
    for (const auto &m : monitors_)
        if (m.screen == screen)
            return &m;
    return nullptr;
}

void DeviceStore::setMonitor(const MonitorCfg &m)
{
    for (auto &x : monitors_)
        if (x.screen == m.screen) {
            x = m;
            scheduleSave();
            return;
        }
    monitors_.push_back(m);
    scheduleSave();
}

ViewInfo *DeviceStore::view(const QString &id)
{
    for (auto &v : views_)
        if (v.id == id)
            return &v;
    return nullptr;
}

QString DeviceStore::addView(const QString &name, const QString &layout)
{
    ViewInfo v;
    v.id = newId();
    v.name = name;
    v.layout = layout;
    views_.push_back(v);
    scheduleSave();
    return v.id;
}

void DeviceStore::removeView(const QString &id)
{
    views_.erase(std::remove_if(views_.begin(), views_.end(), [&](const ViewInfo &v) { return v.id == id; }),
                 views_.end());
    if (views_.isEmpty())
        addView(tr("Основной"), "4x4");
    if (!view(currentView_))
        currentView_ = views_.first().id;
    scheduleSave();
}

void DeviceStore::setRecordTasks(const QVector<RecordTask> &list)
{
    recordTasks_ = list;
    scheduleSave();
    emit recordTasksChanged();
}

void DeviceStore::loadRemote(RemoteSession *session, bool archive)
{
    remote_ = session;
    archiveTree_ = archive;
    viewer_ = session->user;
    mainThreshold_ = session->settings["threshold"].toInt(mainThreshold_);
    for (auto v : session->tree["groups"].toArray()) {
        auto g = v.toObject();
        groups_.append(GroupInfo{g["id"].toString(), g["name"].toString(), g["parent"].toString()});
    }
    for (auto v : session->tree["devices"].toArray()) {
        auto o = v.toObject();
        DeviceInfo d;
        d.vendor = "custom";
        d.user.clear();
        d.id = o["id"].toString();
        d.name = o["name"].toString();
        d.type = o["type"].toString();
        d.groupId = o["group"].toString();
        d.firstChannel = o["first"].toInt(1);
        d.channels = 0;
        for (auto item : o["channels"].toArray()) {
            auto c = item.toObject();
            int ch = c["ch"].toInt();
            if (ch < 0 || ch > 65535) continue;
            d.firstChannel = qMin(ch, d.firstChannel);
            d.channels = qMax(ch, d.channels);
            auto title = c["title"].toString();
            if (title.isEmpty()) title = c["label"].toString().section(". ", 1);
            d.channelNames[ch] = title;
        }
        d.channels = qBound(1, qMax(o["count"].toInt(), d.channels - d.firstChannel + 1), 65536);
        devices_.append(d);
        if (o["online"].toInt(-1) >= 0) setOnline(d.id, o["online"].toInt() == 1);
    }
    loadClient();
    if (archive || !views_.isEmpty()) return;
    for (auto v : session->settings["views"].toArray()) {
        auto o = v.toObject();
        ViewInfo view;
        view.id = o["id"].toString();
        view.name = o["name"].toString();
        view.layout = o["layout"].toString();
        for (auto cell : o["cells"].toArray())
            view.cells.append(session->live.contains(cell.toString()) ? cell.toString() : QString());
        for (auto mode : o["streams"].toArray()) view.streams.append(mode.toInt());
        views_.append(view);
    }
    currentView_ = session->settings["current"].toString();
    if (views_.isEmpty()) currentView_ = addView(tr("Основной"),"2x2");
    if (!view(currentView_)) currentView_ = views_.first().id;
}

QString DeviceStore::clientKey() const
{
    if (!remote_) return {};
    return "remote/workspaces/" + QString::fromLatin1(
        (remote_->address.authority() + "/" + remote_->user).toUtf8().toHex()) + "/";
}

QString DeviceStore::exportDir() const
{
    return exportDir_.isEmpty() ? recordDir() + "/" + tr("Экспорт") : exportDir_;
}

bool DeviceStore::saveClient()
{
    if (!remote_ || archiveTree_) return false;
    QJsonArray monitors, views;
    for (const auto &m : monitors_)
        monitors.append(QJsonObject{{"screen",m.screen},{"title",m.title},{"view",m.viewId},{"open",m.autoOpen}});
    for (const auto &v : views_) {
        QJsonArray cells, streams;
        for (const auto &id : v.cells) cells.append(id);
        for (int stream : v.streams) streams.append(stream);
        views.append(QJsonObject{{"id",v.id},{"name",v.name},{"layout",v.layout},{"cells",cells},{"streams",streams}});
    }
    QJsonObject data{{"record",recordDir_},{"snapshot",snapshotDir_},{"export",exportDir_},{"threshold",mainThreshold_},
        {"hw",hwDecode_},{"monitors",monitors},{"screen",mainScreen_},{"views",views},{"current",currentView_}};
    QSettings prefs;
    prefs.setValue(clientKey()+"profile",QJsonDocument(data).toJson(QJsonDocument::Compact));
    prefs.sync();
    return prefs.status() == QSettings::NoError;
}

void DeviceStore::loadClient()
{
    if (!remote_) return;
    const auto data = QJsonDocument::fromJson(QSettings().value(clientKey()+"profile").toByteArray()).object();
    recordDir_ = data["record"].toString();
    snapshotDir_ = data["snapshot"].toString();
    exportDir_ = data["export"].toString();
    mainThreshold_ = data["threshold"].toInt(mainThreshold_);
    hwDecode_ = data["hw"].toString(hwDecode_);
    if (archiveTree_) return;
    mainScreen_ = data["screen"].toString();
    for (auto item : data["monitors"].toArray()) {
        auto m = item.toObject();
        monitors_.append({m["screen"].toString(),m["title"].toString(),m["view"].toString(),m["open"].toBool()});
    }
    for (auto item : data["views"].toArray()) {
        auto o = item.toObject();
        ViewInfo v;
        v.id = o["id"].toString();
        v.name = o["name"].toString();
        v.layout = o["layout"].toString();
        for (auto cell : o["cells"].toArray())
            v.cells.append(visible(cell.toString(),Right::Live) ? cell.toString() : QString());
        for (auto stream : o["streams"].toArray()) v.streams.append(stream.toInt());
        views_.append(v);
    }
    currentView_ = data["current"].toString();
    if (!views_.isEmpty() && !view(currentView_)) currentView_ = views_.first().id;
}
