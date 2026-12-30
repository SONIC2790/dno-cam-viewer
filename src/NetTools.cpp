#include "NetTools.h"
#include <QUrl>
#include "DeviceStore.h"

#include <QHostAddress>
#include <QRegularExpression>
#include <QTcpSocket>

QStringList expandIpRanges(const QString &text, QString *error, int limit)
{
    QStringList out;
    const QStringList parts = text.split(QRegularExpression("[,;\\s]+"), Qt::SkipEmptyParts);
    for (const QString &p : parts) {
        quint32 from = 0, to = 0;
        if (p.contains('/')) {
            const QHostAddress a(p.section('/', 0, 0));
            const int bits = p.section('/', 1).toInt();
            if (a.protocol() != QAbstractSocket::IPv4Protocol || bits < 8 || bits > 32) {
                if (error) *error = QObject::tr("Неверная подсеть: %1").arg(p);
                return {};
            }
            const quint32 mask = bits == 32 ? 0xFFFFFFFFu : ~((1u << (32 - bits)) - 1);
            from = (a.toIPv4Address() & mask) + (bits < 31 ? 1 : 0);
            to = (a.toIPv4Address() | ~mask) - (bits < 31 ? 1 : 0);
        } else if (p.contains('-')) {
            const QString left = p.section('-', 0, 0);
            QString right = p.section('-', 1);
            const QHostAddress a(left);
            if (!right.contains('.')) // 10.0.0.1-254
                right = left.section('.', 0, 2) + "." + right;
            const QHostAddress b(right);
            if (a.protocol() != QAbstractSocket::IPv4Protocol || b.protocol() != QAbstractSocket::IPv4Protocol) {
                if (error) *error = QObject::tr("Неверный диапазон: %1").arg(p);
                return {};
            }
            from = a.toIPv4Address();
            to = b.toIPv4Address();
        } else {
            const QHostAddress a(p);
            if (a.protocol() != QAbstractSocket::IPv4Protocol) {
                out << p; // имя хоста
                continue;
            }
            from = to = a.toIPv4Address();
        }
        if (to < from)
            std::swap(from, to);
        for (quint64 ip = from; ip <= to; ++ip) {
            if (out.size() >= limit) {
                if (error) *error = QObject::tr("Слишком много адресов (больше %1)").arg(limit);
                return out;
            }
            out << QHostAddress(quint32(ip)).toString();
        }
    }
    return out;
}

// =================== PortScanner ===================

PortScanner::PortScanner(QObject *parent) : QObject(parent) {}

void PortScanner::start(const QStringList &hosts, const QList<int> &ports, int timeoutMs, int parallel)
{
    queue_.clear();
    open_.clear();
    remaining_.clear();
    for (const QString &h : hosts) {
        remaining_[h] = ports.size();
        for (int p : ports)
            queue_.push_back({h, p});
    }
    next_ = 0;
    inFlight_ = 0;
    doneJobs_ = 0;
    timeout_ = timeoutMs;
    parallel_ = parallel;
    running_ = true;
    if (queue_.isEmpty()) {
        running_ = false;
        emit finished();
        return;
    }
    pump();
}

void PortScanner::stop()
{
    next_ = queue_.size();
    running_ = false;
}

void PortScanner::pump()
{
    while (inFlight_ < parallel_ && next_ < queue_.size()) {
        const Job job = queue_[next_++];
        ++inFlight_;
        auto *s = new QTcpSocket(this);
        auto *timer = new QTimer(s);
        timer->setSingleShot(true);
        auto finish = [this, s, job](bool ok) {
            if (s->property("done").toBool())
                return;
            s->setProperty("done", true);
            s->abort();
            s->deleteLater();
            --inFlight_;
            ++doneJobs_;
            if (ok)
                open_[job.host].push_back(job.port);
            if (--remaining_[job.host] == 0) {
                if (!open_.value(job.host).isEmpty())
                    emit hostDone(job.host, open_.value(job.host));
                remaining_.remove(job.host);
            }
            if (doneJobs_ % 64 == 0 || doneJobs_ == queue_.size())
                emit progress(doneJobs_, queue_.size());
            if (inFlight_ == 0 && next_ >= queue_.size()) {
                if (running_ || doneJobs_ > 0) {
                    running_ = false;
                    emit finished();
                }
                return;
            }
            QTimer::singleShot(0, this, &PortScanner::pump);
        };
        connect(s, &QTcpSocket::connected, this, [finish] { finish(true); });
        connect(s, &QTcpSocket::errorOccurred, this, [finish](QAbstractSocket::SocketError) { finish(false); });
        connect(timer, &QTimer::timeout, this, [finish] { finish(false); });
        timer->start(timeout_);
        s->connectToHost(job.host, quint16(job.port));
    }
}

// =================== StatusMonitor ===================

StatusMonitor::StatusMonitor(DeviceStore *store, QObject *parent) : QObject(parent), store_(store)
{
    timer_.setInterval(30000);
    connect(&timer_, &QTimer::timeout, this, &StatusMonitor::checkNow);
    timer_.start();
    QTimer::singleShot(500, this, &StatusMonitor::checkNow);
}

void StatusMonitor::checkNow()
{
    if (busy_)
        return;
    busy_ = true;
    // Группируем устройства по (адрес, порт видео). Порт — тот, откуда реально идёт видео: у камер MJPEG по HTTP
    // (TRENDnet и т. п.) это порт HTTP, у «Другой» — порт из адреса потока; иначе порт RTSP.
    auto videoPort = [](const DeviceInfo &d) {
        if (VendorProfile::byKey(d.vendor).httpStream)
            return d.httpPort > 0 ? d.httpPort : 80;
        if (d.vendor == "custom" && !d.customMain.trimmed().isEmpty()) {
            const QUrl u(d.customMain.trimmed());
            const QString sc = u.scheme().toLower();
            if (sc == "http" || sc == "https" || sc == "rtsp" || sc == "rtsps")
                return u.port(sc == "http" ? 80 : sc == "https" ? 443 : sc == "rtsps" ? 322 : 554);
        }
        return d.rtspPort;
    };
    QHash<QString, QStringList> byHostPort;
    for (const auto &d : store_->devices())
        byHostPort[d.host + ":" + QString::number(videoPort(d))] << d.id;
    if (byHostPort.isEmpty()) {
        busy_ = false;
        return;
    }
    auto pending = std::make_shared<int>(byHostPort.size());
    for (auto it = byHostPort.begin(); it != byHostPort.end(); ++it) {
        const QString host = it.key().section(':', 0, -2);
        const int port = it.key().section(':', -1).toInt();
        const QStringList ids = it.value();
        auto *s = new QTcpSocket(this);
        auto *timer = new QTimer(s);
        timer->setSingleShot(true);
        auto finish = [this, s, ids, pending](bool ok) {
            if (s->property("done").toBool())
                return;
            s->setProperty("done", true);
            s->abort();
            s->deleteLater();
            for (const QString &id : ids)
                store_->setOnline(id, ok);
            if (--*pending == 0)
                busy_ = false;
        };
        connect(s, &QTcpSocket::connected, this, [finish] { finish(true); });
        connect(s, &QTcpSocket::errorOccurred, this, [finish](QAbstractSocket::SocketError) { finish(false); });
        connect(timer, &QTimer::timeout, this, [finish] { finish(false); });
        timer->start(3000);
        s->connectToHost(host, quint16(port));
    }
}
