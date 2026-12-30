#include "Storage.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonObject>
#include <cstdio>
#include <QRegularExpression>
#include <QStorageInfo>
#include <QTextStream>

#include <algorithm>
#include <climits>
#include <map>

#ifdef Q_OS_WIN
#include <windows.h>
#include <winioctl.h>
#endif

namespace {
constexpr qint64 kGB = qint64(1) << 30;
constexpr qint64 kMinFree = 512LL * 1024 * 1024; // меньше — на диск не пишем совсем
constexpr qint64 kHysteresis = 2 * kGB;          // перезапись освобождает запас + 2 ГБ
const char *const kRootName = "DNO.CAM Records";

qint64 nowMs() { return QDateTime::currentMSecsSinceEpoch(); }

QStringList sortedDirs(const QString &path)
{
    QDir d(path);
    QStringList l = d.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    return l;
}

QStringList videoFiles(const QString &dir)
{
    return QDir(dir).entryList({"*.mkv", "*.mp4"}, QDir::Files, QDir::Name);
}
} // namespace

QJsonObject VolumeStatus::toJson() const
{
    return QJsonObject{{"path", QDir::toNativeSeparators(path)},
                       {"enabled", enabled},
                       {"reserveGb", double(reserve) / kGB},
                       {"ok", ok},
                       {"state", state},
                       {"error", error},
                       {"total", double(total)},
                       {"free", double(free)},
                       {"records", double(records)},
                       {"files", files},
                       {"oldest", oldest.isValid() ? oldest.toString(Qt::ISODate) : QString()},
                       {"fs", fs},
                       {"device", device},
                       {"smart", smart},
                       {"smartText", smartText},
                       {"writeErrors", writeErrors}};
}

Storage::Storage(const QString &dataDir) : dataDir_(dataDir) {}

QString Storage::camKey(const QString &camId)
{
    QString s = camId;
    for (QChar &c : s)
        if (!(c.isLetterOrNumber() || c == '-' || c == '.') || c.unicode() > 127)
            c = '_';
    return s.left(100);
}

bool Storage::parseName(const QString &name, QTime *t, char *kind)
{
    // чч-мм-сс_в.mkv (могут быть суффиксы: чч-мм-сс_в-2.mkv)
    if (name.size() < 10 || name[2] != '-' || name[5] != '-')
        return false;
    const QTime tm = QTime::fromString(name.left(8), "HH-mm-ss");
    if (!tm.isValid())
        return false;
    if (t)
        *t = tm;
    if (kind)
        *kind = name.size() > 9 && name[8] == '_' ? name[9].toLatin1() : 'c';
    return true;
}

void Storage::setVolumes(const QVector<StorageVolume> &list)
{
    QVector<StorageVolume> cfg = list;
    if (cfg.isEmpty()) { // пул не настроен — папка по умолчанию
        StorageVolume v;
        v.path = defaultRecordsDir();
        v.reserveGb = 10;
        cfg.push_back(v);
        QDir().mkpath(QDir::cleanPath(v.path) + "/" + kRootName);
    }
    QMutexLocker l(&m_);
    QVector<Vol> next;
    for (const auto &c : cfg) {
        Vol v;
        v.cfg = c;
        for (const auto &old : vols_) // сохранить накопленное (размеры, SMART, ошибки)
            if (old.cfg.path == c.path)
                v.st = old.st;
        v.st.path = c.path;
        v.st.root = QDir::cleanPath(c.path) + "/" + kRootName;
        v.st.enabled = c.enabled;
        v.st.reserve = qint64(c.reserveGb) * kGB;
        next.push_back(v);
    }
    vols_ = next;
    for (auto &v : vols_)
        refreshOne(v);
}

bool Storage::initVolume(const QString &path, QString *error)
{
    const QString p = QDir::cleanPath(QDir::fromNativeSeparators(path));
    if (!QFileInfo(p).isDir()) {
        if (error)
            *error = QObject::tr("Папка не найдена: %1").arg(QDir::toNativeSeparators(p));
        return false;
    }
    if (!QDir().mkpath(p + "/" + kRootName)) {
        if (error)
            *error = QObject::tr("Нет прав на запись в %1").arg(QDir::toNativeSeparators(p));
        return false;
    }
    return true;
}

QVector<VolumeStatus> Storage::status() const
{
    QMutexLocker l(&m_);
    QVector<VolumeStatus> out;
    for (const auto &v : vols_)
        out.push_back(v.st);
    return out;
}

QStringList Storage::roots() const
{
    QMutexLocker l(&m_);
    QStringList out;
    for (const auto &v : vols_)
        out << v.st.root;
    return out;
}

void Storage::refreshOne(Vol &v)
{
    VolumeStatus &s = v.st;
    s.ok = false;
    s.error.clear();
    if (!v.cfg.enabled) {
        s.state = "disabled";
        return;
    }
    if (!QFileInfo(s.root).isDir()) {
        s.state = "missing";
        s.error = QObject::tr("Диск не подключён или папка записей удалена");
        s.total = s.free = 0;
        return;
    }
    QStorageInfo si(s.root);
    si.refresh();
    if (!si.isValid() || !si.isReady() || !QFileInfo(s.root).isDir()) {
        s.state = "missing";
        s.error = QObject::tr("Диск или папка недоступны");
        s.total = s.free = 0;
        return;
    }
    s.total = si.bytesTotal();
    s.free = si.bytesAvailable();
    s.fs = QString::fromLatin1(si.fileSystemType());
    s.device = QString::fromLocal8Bit(si.device());
    if (si.isReadOnly()) {
        s.state = "readonly";
        s.error = QObject::tr("Только чтение");
        return;
    }
    // Проверка записи: маленький файл создаётся и удаляется
    const QString probe = s.root + "/.write-test";
    QFile f(probe);
    if (!f.open(QIODevice::WriteOnly) || f.write("ok", 2) != 2) {
        s.state = "error";
        s.error = QObject::tr("Нет записи на диск: %1").arg(f.errorString());
        f.close();
        QFile::remove(probe);
        return;
    }
    f.close();
    QFile::remove(probe);
    if (s.errorUntilMs > nowMs()) {
        s.state = "error";
        if (s.error.isEmpty())
            s.error = QObject::tr("Недавно была ошибка записи");
        return;
    }
    s.state = "ok";
    s.ok = true;
}

void Storage::refresh()
{
    QMutexLocker l(&m_);
    for (auto &v : vols_)
        refreshOne(v);
}

QString Storage::openDir(const QString &camKey, const QDateTime &start, QString *volumeRoot, QString *error)
{
    QMutexLocker l(&m_);
    Vol *best = nullptr;
    qint64 bestScore = LLONG_MIN;
    const qint64 now = nowMs();
    for (auto &v : vols_) {
        if (!v.cfg.enabled || !v.st.ok || v.st.errorUntilMs > now)
            continue;
        QStorageInfo si(v.st.root);
        si.refresh();
        v.st.free = si.bytesAvailable();
        if (v.st.free < kMinFree)
            continue;
        const qint64 score = v.st.free - v.st.reserve; // место сверх запаса
        if (score > bestScore) {
            bestScore = score;
            best = &v;
        }
    }
    if (!best) {
        if (error)
            *error = vols_.isEmpty() ? QObject::tr("Нет дисков для записи")
                                     : QObject::tr("Нет доступного диска с местом для записи");
        return QString();
    }
    const QString dir = best->st.root + "/" + camKey + "/" + start.date().toString("yyyy-MM-dd");
    if (!QDir().mkpath(dir)) {
        best->st.errorUntilMs = now + 60000;
        best->st.ok = false;
        best->st.state = "error";
        best->st.error = QObject::tr("Не удалось создать папку");
        if (error)
            *error = best->st.error;
        return QString();
    }
    if (volumeRoot)
        *volumeRoot = best->st.root;
    return dir;
}

void Storage::reportWriteError(const QString &volumeRoot, const QString &error)
{
    QMutexLocker l(&m_);
    for (auto &v : vols_)
        if (v.st.root == volumeRoot) {
            v.st.writeErrors++;
            v.st.errorUntilMs = nowMs() + 60000; // минуту не пишем на этот диск
            v.st.ok = false;
            v.st.state = "error";
            v.st.error = error;
            RecLog::write(QString("Диск %1: ошибка записи: %2").arg(v.cfg.path, error));
        }
}

void Storage::setActive(const QString &file, bool on)
{
    QMutexLocker l(&m_);
    if (on)
        active_.insert(file);
    else
        active_.remove(file);
}

bool Storage::isActive(const QString &file) const
{
    QMutexLocker l(&m_);
    return active_.contains(file);
}

bool Storage::needsUrgentCleanup() const
{
    QMutexLocker l(&m_);
    for (const auto &v : vols_)
        if (v.cfg.enabled && v.st.state == "ok" && v.st.free < v.st.reserve)
            return true;
    return false;
}

bool Storage::removeFile(const QString &path)
{
    if (isActive(path))
        return false;
    return QFile::remove(path);
}

// Перезапись по кругу: на диске меньше запаса — удаляем самые старые куски (по всем камерам этого диска)
void Storage::cleanupVolume(const QString &root, qint64 reserve)
{
    auto freeNow = [&] {
        QStorageInfo si(root);
        si.refresh();
        return si.bytesAvailable();
    };
    qint64 free = freeNow();
    if (free >= reserve)
        return;
    const qint64 target = reserve + kHysteresis;
    // дата → папки камер с этой датой
    std::map<QString, QStringList> byDate;
    for (const QString &cam : sortedDirs(root))
        for (const QString &day : sortedDirs(root + "/" + cam))
            if (QDate::fromString(day, "yyyy-MM-dd").isValid())
                byDate[day] << root + "/" + cam + "/" + day;
    const QString today = QDate::currentDate().toString("yyyy-MM-dd");
    int removed = 0;
    qint64 freed = 0;
    for (auto &kv : byDate) {
        // куски всех камер за день — по времени начала
        QVector<QPair<QString, QString>> list; // (имя, путь)
        for (const QString &dir : kv.second)
            for (const QString &f : videoFiles(dir))
                list.push_back({f, dir + "/" + f});
        std::sort(list.begin(), list.end());
        int sinceCheck = 0;
        for (const auto &p : list) {
            const qint64 sz = QFileInfo(p.second).size();
            if (!removeFile(p.second))
                continue;
            ++removed;
            freed += sz;
            if (++sinceCheck >= 10) {
                sinceCheck = 0;
                free = freeNow();
                if (free >= target)
                    break;
            }
        }
        for (const QString &dir : kv.second) // пустые папки дня
            QDir().rmdir(dir);
        free = freeNow();
        if (free >= target || kv.first >= today)
            break;
    }
    for (const QString &cam : sortedDirs(root))
        QDir().rmdir(root + "/" + cam); // если опустела
    if (removed)
        RecLog::write(QString("Перезапись по кругу: %1 удалено %2 файлов, %3 МБ").arg(root).arg(removed).arg(freed >> 20));
}

void Storage::applyRetention(const QString &root, const QHash<QString, int> &keepDays)
{
    const QDate today = QDate::currentDate();
    for (const QString &cam : sortedDirs(root)) {
        const int keep = keepDays.value(cam, 0);
        if (keep <= 0)
            continue;
        const QDate limit = today.addDays(-keep);
        for (const QString &day : sortedDirs(root + "/" + cam)) {
            const QDate d = QDate::fromString(day, "yyyy-MM-dd");
            if (!d.isValid() || d >= limit)
                continue;
            const QString dir = root + "/" + cam + "/" + day;
            int n = 0;
            for (const QString &f : videoFiles(dir))
                n += removeFile(dir + "/" + f) ? 1 : 0;
            QDir().rmdir(dir);
            if (n)
                RecLog::write(QString("Срок хранения (%1 дн.): %2 %3 — удалено %4 файлов").arg(keep).arg(cam, day).arg(n));
        }
    }
    // старые события
    const QString ev = dataDir_ + "/events";
    for (const QString &cam : sortedDirs(ev)) {
        const int keep = keepDays.value(cam, 0);
        const QDate limit = today.addDays(-(keep > 0 ? keep : 400));
        for (const QString &f : QDir(ev + "/" + cam).entryList({"*.txt"}, QDir::Files)) {
            const QDate d = QDate::fromString(f.left(10), "yyyy-MM-dd");
            if (d.isValid() && d < limit)
                QFile::remove(ev + "/" + cam + "/" + f);
        }
    }
}

void Storage::scanSizes()
{
    QVector<QPair<QString, bool>> list;
    {
        QMutexLocker l(&m_);
        for (const auto &v : vols_)
            list.push_back({v.st.root, v.cfg.enabled});
    }
    qint64 totalBytes = 0;
    QDate oldestAll;
    QDateTime oldestStart; // начало самой старой записи (для оценки объёма в сутки)
    for (const auto &p : list) {
        qint64 bytes = 0;
        int files = 0;
        QDate oldest;
        QDirIterator it(p.first, {"*.mkv", "*.mp4"}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            it.next();
            bytes += it.fileInfo().size();
            ++files;
            const QDate d = QDate::fromString(it.fileInfo().dir().dirName(), "yyyy-MM-dd");
            if (d.isValid() && (!oldest.isValid() || d < oldest))
                oldest = d;
            QTime t;
            if (d.isValid() && parseName(it.fileName(), &t, nullptr)) {
                const QDateTime st(d, t);
                if (!oldestStart.isValid() || st < oldestStart)
                    oldestStart = st;
            }
        }
        totalBytes += bytes;
        if (oldest.isValid() && (!oldestAll.isValid() || oldest < oldestAll))
            oldestAll = oldest;
        QMutexLocker l(&m_);
        for (auto &v : vols_)
            if (v.st.root == p.first) {
                v.st.records = bytes;
                v.st.files = files;
                v.st.oldest = oldest;
            }
    }
    if (oldestStart.isValid()) {
        // сутки записи: от начала самой старой записи до сейчас (не меньше часа — иначе оценка случайна)
        const double days = std::max(1.0 / 24, oldestStart.secsTo(QDateTime::currentDateTime()) / 86400.0);
        QMutexLocker l(&m_);
        bytesPerDay_ = qint64(totalBytes / days);
    }
}

qint64 Storage::bytesPerDay() const
{
    QMutexLocker l(&m_);
    return bytesPerDay_;
}

double Storage::daysCapacity() const
{
    QMutexLocker l(&m_);
    if (bytesPerDay_ <= 0)
        return 0;
    qint64 cap = 0;
    for (const auto &v : vols_)
        if (v.cfg.enabled && v.st.state == "ok")
            cap += std::max<qint64>(0, v.st.records + v.st.free - v.st.reserve);
    return double(cap) / double(bytesPerDay_);
}

// SMART: диск сам сообщает о скором отказе (Windows — IOCTL_STORAGE_PREDICT_FAILURE, Linux — smartctl, если есть)
void Storage::checkSmart()
{
    QVector<QPair<QString, QString>> list; // (root, device)
    {
        QMutexLocker l(&m_);
        for (const auto &v : vols_)
            list.push_back({v.st.root, v.st.device});
    }
    for (const auto &p : list) {
        int smart = -1;
        QString text;
#ifdef Q_OS_WIN
        const QString drive = QFileInfo(p.first).absoluteFilePath().left(2); // «D:»
        if (drive.size() == 2 && drive[1] == ':') {
            const std::wstring vol = (L"\\\\.\\" + drive.toStdWString());
            HANDLE hv = CreateFileW(vol.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (hv != INVALID_HANDLE_VALUE) {
                VOLUME_DISK_EXTENTS ext{};
                DWORD got = 0;
                if (DeviceIoControl(hv, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0, &ext, sizeof ext, &got, nullptr) &&
                    ext.NumberOfDiskExtents >= 1) {
                    const std::wstring disk = L"\\\\.\\PhysicalDrive" + std::to_wstring(ext.Extents[0].DiskNumber);
                    HANDLE hd = CreateFileW(disk.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                            nullptr, OPEN_EXISTING, 0, nullptr);
                    if (hd != INVALID_HANDLE_VALUE) {
                        STORAGE_PREDICT_FAILURE pf{};
                        if (DeviceIoControl(hd, IOCTL_STORAGE_PREDICT_FAILURE, nullptr, 0, &pf, sizeof pf, &got, nullptr)) {
                            smart = pf.PredictFailure ? 1 : 0;
                            text = pf.PredictFailure ? QObject::tr("SMART: диск сообщает о скором отказе")
                                                     : QObject::tr("SMART: норма");
                        }
                        CloseHandle(hd);
                    }
                }
                CloseHandle(hv);
            }
        }
#else
        QString dev = p.second;
        if (dev.startsWith("/dev/")) {
            static const QRegularExpression nvme("^(/dev/nvme\\d+n\\d+)p\\d+$");
            static const QRegularExpression sd("^(/dev/[a-z]+)\\d+$");
            auto m = nvme.match(dev);
            if (m.hasMatch())
                dev = m.captured(1);
            else if ((m = sd.match(dev)).hasMatch())
                dev = m.captured(1);
            static const QRegularExpression safe("^/dev/[A-Za-z0-9]+$");
            QString out;
            if (safe.match(dev).hasMatch()) {
                // smartctl (пакет smartmontools), если установлен; служба работает от root
                const QByteArray cmd = "smartctl -H " + dev.toLatin1() + " 2>/dev/null";
                if (FILE *f = popen(cmd.constData(), "r")) {
                    char buf[512];
                    while (fgets(buf, sizeof buf, f))
                        out += QString::fromLocal8Bit(buf);
                    pclose(f);
                }
            }
            {
                if (out.contains("PASSED") || out.contains(": OK")) {
                    smart = 0;
                    text = QObject::tr("SMART: норма");
                } else if (out.contains("FAILED")) {
                    smart = 1;
                    text = QObject::tr("SMART: диск сообщает о скором отказе");
                }
            }
        }
#endif
        QMutexLocker l(&m_);
        for (auto &v : vols_)
            if (v.st.root == p.first) {
                if (smart == 1 && v.st.smart != 1)
                    RecLog::write(QString("Диск %1: %2").arg(v.cfg.path, text));
                v.st.smart = smart;
                v.st.smartText = text;
            }
    }
}

void Storage::maintain(const QHash<QString, int> &keepDays, bool full)
{
    QVector<QPair<QString, qint64>> list;
    {
        QMutexLocker l(&m_);
        for (auto &v : vols_) {
            refreshOne(v);
            if (v.st.state == "ok" || v.st.state == "error")
                list.push_back({v.st.root, v.st.reserve});
        }
    }
    for (const auto &p : list) {
        applyRetention(p.first, keepDays);
        cleanupVolume(p.first, p.second);
    }
    const qint64 now = nowMs();
    if (full || now - lastScanMs_ > 10 * 60 * 1000) {
        lastScanMs_ = now;
        scanSizes();
    }
    if (now - lastSmartMs_ > 30 * 60 * 1000) {
        lastSmartMs_ = now;
        checkSmart();
    }
    refresh();
}

QVector<FileSeg> Storage::files(const QString &camKey, const QDate &day) const
{
    QVector<FileSeg> out;
    const QString dayName = day.toString("yyyy-MM-dd");
    const QDateTime now = QDateTime::currentDateTime();
    for (const QString &root : roots()) {
        const QString dir = root + "/" + camKey + "/" + dayName;
        for (const QString &f : videoFiles(dir)) {
            QTime t;
            char kind = 'c';
            if (!parseName(f, &t, &kind))
                continue;
            FileSeg s;
            s.path = dir + "/" + f;
            s.kind = kind;
            s.start = QDateTime(day, t);
            const QFileInfo fi(s.path);
            s.size = fi.size();
            s.end = isActive(s.path) ? now : fi.lastModified();
            if (s.end <= s.start)
                s.end = s.start.addSecs(1);
            if (s.end > s.start.addSecs(3 * 3600))
                s.end = s.start.addSecs(3 * 3600);
            if (s.size > 0)
                out.push_back(s);
        }
    }
    std::sort(out.begin(), out.end(), [](const FileSeg &a, const FileSeg &b) { return a.start < b.start; });
    for (int i = 0; i + 1 < out.size(); ++i) // конец не позже начала следующего (время изменения неточно)
        if (out[i].end > out[i + 1].start && out[i + 1].start > out[i].start)
            out[i].end = out[i + 1].start;
    return out;
}

QVector<EventMark> Storage::events(const QString &camKey, const QDate &day) const
{
    QVector<EventMark> out;
    QFile f(dataDir_ + "/events/" + camKey + "/" + day.toString("yyyy-MM-dd") + ".txt");
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return out;
    while (!f.atEnd()) {
        const QList<QByteArray> p = f.readLine().trimmed().split(' ');
        if (p.size() < 3)
            continue;
        const QTime a = QTime::fromString(QString::fromLatin1(p[0]), "HH:mm:ss");
        const QTime b = QTime::fromString(QString::fromLatin1(p[1]), "HH:mm:ss");
        if (!a.isValid() || !b.isValid())
            continue;
        EventMark e;
        e.start = QDateTime(day, a);
        e.end = b >= a ? QDateTime(day, b) : QDateTime(day.addDays(1), QTime(0, 0));
        e.kind = p[2].isEmpty() ? 'm' : p[2][0];
        out.push_back(e);
    }
    return out;
}

void Storage::appendEvent(const QString &camKey, const EventMark &e)
{
    // через полночь — режем на два дня
    if (e.end.date() > e.start.date()) {
        EventMark a = e, b = e;
        a.end = QDateTime(e.start.date(), QTime(23, 59, 59));
        b.start = QDateTime(e.start.date().addDays(1), QTime(0, 0));
        appendEvent(camKey, a);
        if (b.end > b.start)
            appendEvent(camKey, b);
        return;
    }
    const QString dir = dataDir_ + "/events/" + camKey;
    QDir().mkpath(dir);
    QFile f(dir + "/" + e.start.date().toString("yyyy-MM-dd") + ".txt");
    if (f.open(QIODevice::Append | QIODevice::Text))
        f.write(QString("%1 %2 %3\n").arg(e.start.toString("HH:mm:ss"), e.end.toString("HH:mm:ss")).arg(QChar(e.kind)).toLatin1());
}

QVector<QDate> Storage::days(const QString &camKey, const QDate &from, const QDate &to) const
{
    QSet<QDate> set;
    for (const QString &root : roots())
        for (const QString &day : sortedDirs(root + "/" + camKey)) {
            const QDate d = QDate::fromString(day, "yyyy-MM-dd");
            if (d.isValid() && d >= from && d <= to && !videoFiles(root + "/" + camKey + "/" + day).isEmpty())
                set.insert(d);
        }
    QVector<QDate> out(set.begin(), set.end());
    std::sort(out.begin(), out.end());
    return out;
}
