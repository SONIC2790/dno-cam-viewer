#pragma once
#include <QColor>
#include <QIcon>
#include <QRectF>
#include <QString>

class QApplication;
struct LayoutTemplate;

namespace Theme {

// Палитра (тёмная, в духе SmartPSS)
inline const QColor kBg("#1d1f23");
inline const QColor kPanel("#25282d");
inline const QColor kPanel2("#2b2e34");
inline const QColor kHeader("#141619");
inline const QColor kBorder("#3a3e45");
inline const QColor kText("#d0d4da");
inline const QColor kTextDim("#8b9099");
inline const QColor kAccent("#2196f3");
inline const QColor kOnline("#2ecc40");
inline const QColor kOffline("#8a8f98");
inline const QColor kDanger("#e74c3c");
inline const QColor kWarning("#f39c12");

void apply(QApplication &app);
void darkTitleBar(class QWidget *w); // тёмный заголовок окна (Windows 10+)
// Перед showFullScreen(): окно с OpenGL во весь экран Windows переводит в монопольный режим, и выпадающие
// списки и меню (раскладки, виды) открываются под ним — их не видно. Рамка в 1 пиксель это отключает.
void fullScreenFriendly(class QWidget *w);

// Векторные иконки: camera, nvr, dvr, folder, add, search, trash, import, export, edit, web,
// refresh, fullscreen, info, gpu, close, clear, view, settings, scan, rec, snapshot, sound, mute,
// maximize, restore, stream, user, lock, logout, folderopen
QIcon icon(const QString &name, const QColor &color = kText, int size = 20);
QIcon layoutIcon(const LayoutTemplate &t, int size = 22);
// Нарисовать векторную иконку в прямоугольнике (для оверлея плиток)
void paintIcon(class QPainter &p, const QString &name, const QColor &color, const QRectF &r);

} // namespace Theme
