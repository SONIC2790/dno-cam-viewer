#pragma once
#include <QDate>
#include <QPair>
#include <QVector>

class DeviceStore;

// Только результаты локального анализа. Интервалы в секундах от начала суток.
namespace MotionMarks {
using List = QVector<QPair<int,int>>;
QString path(const DeviceStore &store, const QString &camera, const QDate &day, bool server);
bool read(const QString &file, List &marks);
bool append(const QString &file, const List &hits, List &result);
bool clear(const QString &file);
}
