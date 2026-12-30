#include "MotionMarks.h"
#include "DeviceStore.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <algorithm>

namespace MotionMarks {
QString path(const DeviceStore &store, const QString &camera, const QDate &day, bool server)
{
    if (!day.isValid() || camera.isEmpty() || !store.visible(camera,DeviceStore::Right::Archive)) return {};
    const auto key = QJsonDocument(QJsonArray{store.clientKey(),store.viewer(),camera,server})
                         .toJson(QJsonDocument::Compact);
    const auto folder = QString::fromLatin1(QCryptographicHash::hash(key,QCryptographicHash::Sha256).toHex());
    return QFileInfo(store.configPath()).dir().filePath("motion-marks/" + folder + "/" + day.toString(Qt::ISODate) + ".json");
}

bool read(const QString &file, List &marks)
{
    marks.clear();
    if (file.isEmpty()) return false;
    QFile input(file);
    if (!input.exists()) return true;
    if (!input.open(QIODevice::ReadOnly) || input.size()>4*1024*1024) return false;
    const auto doc = QJsonDocument::fromJson(input.readAll());
    if (!doc.isArray()) return false;
    List parsed;
    for (const auto &value : doc.array()) {
        const auto pair = value.toArray();
        const int a = pair.at(0).toInt(-1), b = pair.at(1).toInt(-1);
        if (pair.size()!=2 || a<0 || b<=a || b>86400 || (!parsed.isEmpty() && a<parsed.last().second))
            return false;
        parsed.append(qMakePair(a,b));
    }
    marks.swap(parsed);
    return true;
}

bool append(const QString &file, const List &hits, List &result)
{
    List old;
    if (!read(file,old)) return false;
    List all = old;
    all += hits;
    std::sort(all.begin(),all.end());
    List merged;
    for (const auto &pair : all) {
        if (pair.first<0 || pair.second<=pair.first || pair.second>86400) return false;
        if (!merged.isEmpty() && pair.first<=merged.last().second)
            merged.last().second = std::max(merged.last().second,pair.second);
        else merged.append(pair);
    }
    if (merged!=old) {
        if (!QDir().mkpath(QFileInfo(file).absolutePath())) return false;
        QJsonArray rows;
        for (const auto &pair : merged) rows.append(QJsonArray{pair.first,pair.second});
        const auto data=QJsonDocument(rows).toJson(QJsonDocument::Compact);
        QSaveFile out(file);
        if (!out.open(QIODevice::WriteOnly) || out.write(data)!=data.size() || !out.commit()) return false;
    }
    result.swap(merged);
    return true;
}

bool clear(const QString &file)
{
    return !file.isEmpty() && (!QFile::exists(file) || QFile::remove(file));
}
}
