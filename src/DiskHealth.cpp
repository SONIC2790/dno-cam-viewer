#include "DiskHealth.h"
#include "DeviceDetails.h"
#include "DeviceStore.h"
#include "RecServer.h"

#include <QDir>
#include <algorithm>
#include <QJsonArray>
#include <QJsonObject>

namespace {
DiskHealth *g_instance = nullptr;
constexpr int kRoundMs = 30 * 60 * 1000; // полный обход устройств
constexpr int kFirstMs = 20 * 1000;      // первый — вскоре после запуска

bool checkable(const QString &vendor)
{
    return vendor == "hikvision" || vendor == "hikvision_old" || vendor == "dahua";
}
} // namespace

DiskHealth::DiskHealth(DeviceStore *store, QObject *parent) : QObject(parent), store_(store)
{
    g_instance = this;
    round_.setInterval(kRoundMs);
    connect(&round_, &QTimer::timeout, this, &DiskHealth::startRound);
    round_.start();
    QTimer::singleShot(kFirstMs, this, &DiskHealth::startRound);
    // Изменили устройство (пароль, адрес) — проверить заново; удалили — забыть
    connect(store_, &DeviceStore::deviceUpdated, this, [this](const QString &id) {
        authFailed_.remove(id);
        if (!queue_.contains(id))
            queue_.push_back(id);
        if (!busy_)
            QTimer::singleShot(3000, this, &DiskHealth::checkNext);
    });
    connect(store_, &DeviceStore::devicesChanged, this, [this] {
        bool removed = false;
        for (auto it = dev_.begin(); it != dev_.end();)
            if (!store_->device(it.key())) {
                it = dev_.erase(it);
                removed = true;
            } else {
                ++it;
            }
        if (removed)
            emit changed();
    });
    if (RecServer *rs = RecServer::instance())
        connect(rs, &RecServer::changed, this, &DiskHealth::updateServer);
}

DiskHealth::~DiskHealth()
{
    if (g_instance == this)
        g_instance = nullptr;
}

DiskHealth *DiskHealth::instance() { return g_instance; }

DiskHealth::Problem DiskHealth::forCamera(const QString &camId) const
{
    Problem p = dev_.value(camId.section('/', 0, 0));
    if (server_.level > 0 && RecServer::instance() && RecServer::instance()->records(camId)) {
        p.level = std::max(p.level, server_.level);
        p.text = p.text.isEmpty() ? server_.text : p.text + "\n" + server_.text;
    }
    return p;
}

void DiskHealth::startRound()
{
    for (const auto &d : store_->devices())
        if (checkable(d.vendor) && !authFailed_.contains(d.id) && !queue_.contains(d.id))
            queue_.push_back(d.id);
    if (!busy_)
        checkNext();
}

void DiskHealth::checkNext()
{
    if (busy_)
        return;
    while (!queue_.isEmpty()) {
        const QString id = queue_.takeFirst();
        const DeviceInfo *d = store_->device(id);
        if (!d || !checkable(d->vendor) || authFailed_.contains(id) || d->host.isEmpty())
            continue;
        if (store_->online(id) == DeviceStore::Online::Offline)
            continue; // нет связи — значок не меняем, проверим в следующий обход
        auto *c = new DetailsCollector(this);
        busy_ = c;
        const DeviceInfo dev = *d;
        connect(c, &DetailsCollector::finished, this, [this, c, dev](const DeviceDetails &r) {
            c->deleteLater();
            Problem p;
            if (r.diskHttp == 401 || r.diskHttp == 403) {
                authFailed_.insert(dev.id); // повторно пароль не шлём
            } else if (r.disksKnown) {
                QStringList lines;
                for (const auto &dk : r.disks)
                    if (dk.alarm) {
                        lines << tr("Диск «%1»: %2").arg(dk.name, dk.status + (dk.extra.isEmpty() ? QString() : " · " + dk.extra));
                        // «не отформатирован» / «другим устройством» — предупреждение, остальное — неисправность
                        const QString st = dk.status.toLower();
                        const bool soft = st.contains(tr("отформатирован")) || st.contains(tr("форматир"));
                        p.level = std::max(p.level, soft ? 1 : 2);
                    }
                const bool recorder = dev.type == "NVR" || dev.type == "DVR" || dev.type == "XVR" || dev.channels > 1;
                const bool anyDisk = std::any_of(r.disks.begin(), r.disks.end(), [](const DiskDetail &k) { return !k.absent; });
                if (!anyDisk && recorder) {
                    lines << tr("Жёсткие диски не обнаружены — архив не записывается");
                    p.level = std::max(p.level, 1);
                }
                p.text = lines.join("\n");
            } else {
                // Нет ответа о дисках (тайм-аут, устройство не поддерживает) — прежнее состояние не трогаем
                QTimer::singleShot(500, this, &DiskHealth::checkNext);
                return;
            }
            const Problem old = dev_.value(dev.id);
            if (p.level > 0)
                dev_.insert(dev.id, p);
            else
                dev_.remove(dev.id);
            if (old.level != p.level || old.text != p.text)
                emit changed();
            QTimer::singleShot(500, this, &DiskHealth::checkNext);
        });
        c->startDisks(dev);
        return;
    }
}

void DiskHealth::updateServer()
{
    RecServer *rs = RecServer::instance();
    Problem p;
    if (rs && rs->state() == RecServer::State::Online) {
        QStringList lines;
        for (const auto &v : rs->status()["volumes"].toArray()) {
            const QJsonObject o = v.toObject();
            const QString path = o["path"].toString();
            if (o["smart"].toInt(-1) == 1) {
                lines << tr("Сервер записи, диск %1: %2").arg(path, o["smartText"].toString());
                p.level = 2;
            } else if (o["enabled"].toBool() && o["state"].toString() != "ok" && !o["state"].toString().isEmpty()) {
                lines << tr("Сервер записи, диск %1: %2").arg(path, o["error"].toString());
                p.level = std::max(p.level, 1);
            }
        }
        p.text = lines.join("\n");
    }
    if (p.level != server_.level || p.text != server_.text) {
        server_ = p;
        emit changed();
    }
}
