#pragma once
#include <QRectF>
#include <QString>
#include <QVector>
#include <QPair>
#include <atomic>

// Интервалы в миллисекундах от начала фрагмента, координаты зоны от 0 до 1.
QString scanZone(const QString &path, QRectF area, int sensitivity, const std::atomic<bool> &stop,
                 QVector<QPair<int,int>> &hits);
