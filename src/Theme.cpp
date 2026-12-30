#include "Theme.h"
#include "Model.h"

#include <QApplication>
#include <QDir>
#include <QWidget>
#ifdef _WIN32
#include <windows.h>
#include <QWindow>
#include <QtPlatformHeaders/QWindowsWindowFunctions>
#endif
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPixmap>
#include <QStyleFactory>

namespace Theme {

// Стрелка для выпадающих списков: QSS принимает только файл, поэтому рисуем PNG во временную папку
static QString arrowFile()
{
    const QString path = QDir::temp().filePath("camviewer_arrow.png");
    QPixmap pm(20, 12);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(QPen(kText, 2.2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.drawPolyline(QPolygonF({QPointF(3, 3), QPointF(10, 9), QPointF(17, 3)}));
    p.end();
    pm.save(path, "PNG");
    return path;
}

static QString css()
{
    return QString(R"(
* { outline: none; }
QWidget { background: %1; color: %2; font-size: 9pt; }
QMainWindow, QDialog { background: %1; }
QToolTip { background: %3; color: %2; border: 1px solid %4; padding: 4px; }

/* ---- Шапка ---- */
#Header { background: %5; border-bottom: 2px solid %6; }
#Header QLabel { background: transparent; }
#Logo { font-size: 15pt; color: #e8eaee; letter-spacing: 1px; }
#HeaderTab { background: transparent; border: none; color: %7; font-size: 10pt;
             padding: 0 22px; border-bottom: 3px solid transparent; }
#HeaderTab:hover { color: #ffffff; }
#HeaderTab:checked { color: #ffffff; border-bottom: 3px solid %6; }
#Clock { color: #e8eaee; font-size: 10pt; }
#HeaderInfo { color: %7; }
#HeaderBtn { background: transparent; border: none; padding: 4px; border-radius: 3px; }
#HeaderBtn:hover { background: %3; }

/* ---- Панели инструментов ---- */
#ToolRow { background: %1; border-bottom: 1px solid %4; }
#BottomBar { background: %5; border-top: 1px solid %4; }
QToolButton { background: transparent; border: 1px solid transparent; border-radius: 3px;
              padding: 4px 8px; color: %2; }
QToolButton:hover { background: %3; border-color: %4; }
QToolButton:pressed, QToolButton:checked { background: #1b3a5c; border-color: %6; }
#LayoutBtn { padding: 3px; }
#Counter { color: %2; }
#CounterValue { color: #ffffff; font-weight: bold; }

/* ---- Кнопки ---- */
QPushButton { background: %3; border: 1px solid %4; border-radius: 3px; padding: 5px 14px; color: %2; }
QPushButton:hover { background: #353940; border-color: #50555e; }
QPushButton:pressed { background: #1b3a5c; }
QPushButton:disabled { color: #5c616a; }
QPushButton#Primary { background: %6; border-color: %6; color: white; }
QPushButton#Primary:hover { background: #42a5f5; }
QPushButton#Danger:hover { background: %8; border-color: %8; color: white; }

/* ---- Поля ввода ---- */
QLineEdit, QSpinBox, QComboBox, QPlainTextEdit, QTextEdit {
    background: #17191c; border: 1px solid %4; border-radius: 2px; padding: 4px 6px; color: %2;
    selection-background-color: %6; }
QLineEdit:focus, QSpinBox:focus, QComboBox:focus, QPlainTextEdit:focus { border-color: %6; }
QLineEdit:disabled, QSpinBox:disabled, QComboBox:disabled { color: #5c616a; background: #1f2125; }
QComboBox::drop-down { border: none; width: 20px; }
QComboBox::down-arrow { image: url(%10); width: 10px; height: 6px; margin-right: 6px; }
QComboBox QAbstractItemView { background: %3; border: 1px solid %4; selection-background-color: %6; }
QSpinBox::up-button, QSpinBox::down-button { width: 18px; background: %3; border: none; }
QSpinBox::up-button:hover, QSpinBox::down-button:hover { background: %6; }
QSpinBox::up-arrow { image: url(:/spin_plus.svg); width: 9px; height: 9px; }
QSpinBox::down-arrow { image: url(:/spin_minus.svg); width: 9px; height: 9px; }

/* ---- Таблицы и деревья ---- */
QTreeView, QTableView, QListView {
    background: %9; alternate-background-color: %3; border: 1px solid %4; gridline-color: #34373d;
    selection-background-color: #1e4a7a; selection-color: #ffffff; }
QTreeView::item, QTableView::item { padding: 3px; }
QTreeView::item:hover, QTableView::item:hover { background: #30343b; }
QTreeView::item:selected, QTableView::item:selected { background: #1e4a7a; }
QHeaderView { background: %5; }
QHeaderView::section { background: %5; color: %7; border: none; border-right: 1px solid %4;
                       border-bottom: 1px solid %4; padding: 6px 6px; }
QTableCornerButton::section { background: %5; border: none; }

/* ---- Прочее ---- */
QScrollBar:vertical { background: %1; width: 10px; margin: 0; }
QScrollBar::handle:vertical { background: #4a4f58; min-height: 30px; border-radius: 4px; margin: 2px; }
QScrollBar:horizontal { background: %1; height: 10px; margin: 0; }
QScrollBar::handle:horizontal { background: #4a4f58; min-width: 30px; border-radius: 4px; margin: 2px; }
QScrollBar::add-line, QScrollBar::sub-line { width: 0; height: 0; }
QScrollBar::add-page, QScrollBar::sub-page { background: none; }
QSplitter::handle { background: %4; }
QSplitter::handle:horizontal { width: 1px; }
QMenu { background: %3; border: 1px solid %4; padding: 4px; }
QMenu::item { padding: 5px 24px 5px 22px; }
QMenu::item:selected { background: %6; color: white; }
QMenu::separator { height: 1px; background: %4; margin: 4px 6px; }
QCheckBox::indicator, QAbstractItemView::indicator { width: 14px; height: 14px; border: 1px solid #5a5f68; background: #17191c; border-radius: 2px; }
QCheckBox::indicator:hover, QAbstractItemView::indicator:hover { border-color: %6; }
QCheckBox::indicator:checked, QAbstractItemView::indicator:checked { background: %6; border-color: %6; image: url(:/check.svg); }
QCheckBox::indicator:indeterminate, QAbstractItemView::indicator:indeterminate { background: %6; border-color: %6; image: url(:/check_partial.svg); }
QCheckBox::indicator:disabled { border-color: #3a3e45; background: #1d1f23; }
QProgressBar { background: #17191c; border: 1px solid %4; border-radius: 2px; text-align: center; height: 16px; }
QProgressBar::chunk { background: %6; }
QTabWidget::pane { border: 1px solid %4; top: -1px; }
QTabBar::tab { background: transparent; color: %7; padding: 8px 16px; border-bottom: 2px solid transparent; }
QTabBar::tab:selected { color: white; border-bottom: 2px solid %6; }
QGroupBox { border: 1px solid %4; border-radius: 3px; margin-top: 10px; padding-top: 8px; }
QGroupBox::title { subcontrol-origin: margin; left: 8px; color: %7; }
QStatusBar { background: %5; color: %7; }
#Hint { color: %7; }
#Required { color: %8; }
)")
        .arg(kBg.name(), kText.name(), kPanel2.name(), kBorder.name(), kHeader.name(), kAccent.name(),
             kTextDim.name(), kDanger.name(), kPanel.name())
        .arg(arrowFile());
}

void darkTitleBar(QWidget *w)
{
#ifdef _WIN32
    // Windows 10 1809+: тёмный заголовок окна. На Win7 функции нет — просто ничего не делаем.
    using Fn = long(__stdcall *)(void *, unsigned long, const void *, unsigned long);
    static Fn fn = [] {
        HMODULE m = LoadLibraryW(L"dwmapi.dll");
        return m ? reinterpret_cast<Fn>(reinterpret_cast<void *>(GetProcAddress(m, "DwmSetWindowAttribute"))) : nullptr;
    }();
    if (!fn)
        return;
    const BOOL on = TRUE;
    if (fn(reinterpret_cast<void *>(w->winId()), 20, &on, sizeof(on)) != 0) // DWMWA_USE_IMMERSIVE_DARK_MODE
        fn(reinterpret_cast<void *>(w->winId()), 19, &on, sizeof(on));      // старые сборки Win10
#else
    Q_UNUSED(w);
#endif
}

void fullScreenFriendly(QWidget *w)
{
#ifdef _WIN32
    w->winId();
    if (QWindow *h = w->windowHandle())
        QWindowsWindowFunctions::setHasBorderInFullScreen(h, true);
#else
    Q_UNUSED(w);
#endif
}

// Тёмный заголовок у каждого показываемого окна верхнего уровня (главное окно, диалоги)
class DarkTitleFilter : public QObject {
public:
    using QObject::QObject;
    bool eventFilter(QObject *o, QEvent *e) override
    {
        if (e->type() == QEvent::Show && o->isWidgetType()) {
            auto *w = static_cast<QWidget *>(o);
            if (w->isWindow() && !w->property("darkTitle").toBool()) {
                w->setProperty("darkTitle", true);
                darkTitleBar(w);
            }
        }
        return false;
    }
};

void apply(QApplication &app)
{
    app.installEventFilter(new DarkTitleFilter(&app));
    app.setStyle(QStyleFactory::create("Fusion"));
    QPalette p;
    p.setColor(QPalette::Window, kBg);
    p.setColor(QPalette::WindowText, kText);
    p.setColor(QPalette::Base, kPanel);
    p.setColor(QPalette::AlternateBase, kPanel2);
    p.setColor(QPalette::Text, kText);
    p.setColor(QPalette::Button, kPanel2);
    p.setColor(QPalette::ButtonText, kText);
    p.setColor(QPalette::Highlight, kAccent);
    p.setColor(QPalette::HighlightedText, Qt::white);
    p.setColor(QPalette::ToolTipBase, kPanel2);
    p.setColor(QPalette::ToolTipText, kText);
    p.setColor(QPalette::Link, kAccent);
    p.setColor(QPalette::Disabled, QPalette::Text, QColor("#5c616a"));
    p.setColor(QPalette::Disabled, QPalette::ButtonText, QColor("#5c616a"));
    p.setColor(QPalette::Disabled, QPalette::WindowText, QColor("#5c616a"));
    app.setPalette(p);
    QFont f = app.font();
#ifdef _WIN32
    f.setFamily("Segoe UI");
#endif
    f.setPointSizeF(9);
    app.setFont(f);
    app.setStyleSheet(css());
}

// ---------------- Иконки ----------------

static void drawIcon(QPainter &p, const QString &n, const QColor &c)
{
    // Рисуем в системе координат 24x24
    QPen pen(c, 1.8, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    p.setPen(pen);
    p.setBrush(Qt::NoBrush);
    if (n == "camera") {
        p.drawRoundedRect(QRectF(3, 7, 13, 10), 2, 2);
        QPainterPath tri;
        tri.moveTo(16, 10.5);
        tri.lineTo(21, 7.5);
        tri.lineTo(21, 16.5);
        tri.lineTo(16, 13.5);
        tri.closeSubpath();
        p.drawPath(tri);
        p.setBrush(c);
        p.drawEllipse(QPointF(7, 12), 1.3, 1.3);
    } else if (n == "nvr" || n == "dvr") {
        p.drawRoundedRect(QRectF(2.5, 7, 19, 10), 1.5, 1.5);
        p.setBrush(c);
        p.drawEllipse(QPointF(6.5, 12), 1.1, 1.1);
        p.drawEllipse(QPointF(10, 12), 1.1, 1.1);
        p.setBrush(Qt::NoBrush);
        p.drawLine(QPointF(14, 12), QPointF(19, 12));
        p.drawLine(QPointF(5, 17), QPointF(5, 19));
        p.drawLine(QPointF(19, 17), QPointF(19, 19));
    } else if (n == "folder") {
        QPainterPath f;
        f.moveTo(3, 7);
        f.lineTo(3, 18);
        f.lineTo(21, 18);
        f.lineTo(21, 8.5);
        f.lineTo(11.5, 8.5);
        f.lineTo(9.5, 6);
        f.lineTo(3, 6);
        f.closeSubpath();
        p.drawPath(f);
    } else if (n == "add") {
        p.drawLine(QPointF(12, 5), QPointF(12, 19));
        p.drawLine(QPointF(5, 12), QPointF(19, 12));
    } else if (n == "search" || n == "scan") {
        p.drawEllipse(QPointF(10.5, 10.5), 5.5, 5.5);
        p.drawLine(QPointF(14.5, 14.5), QPointF(20, 20));
        if (n == "scan") {
            p.drawLine(QPointF(8, 10.5), QPointF(13, 10.5));
        }
    } else if (n == "trash") {
        p.drawLine(QPointF(4, 7), QPointF(20, 7));
        p.drawLine(QPointF(9.5, 7), QPointF(10, 4.5));
        p.drawLine(QPointF(10, 4.5), QPointF(14, 4.5));
        p.drawLine(QPointF(14, 4.5), QPointF(14.5, 7));
        QPainterPath b;
        b.moveTo(6, 7);
        b.lineTo(7, 20);
        b.lineTo(17, 20);
        b.lineTo(18, 7);
        p.drawPath(b);
        p.drawLine(QPointF(10, 10.5), QPointF(10, 16.5));
        p.drawLine(QPointF(14, 10.5), QPointF(14, 16.5));
    } else if (n == "import" || n == "export") {
        p.drawLine(QPointF(4, 15), QPointF(4, 20));
        p.drawLine(QPointF(4, 20), QPointF(20, 20));
        p.drawLine(QPointF(20, 20), QPointF(20, 15));
        p.drawLine(QPointF(12, 3.5), QPointF(12, 15));
        if (n == "import") {
            p.drawLine(QPointF(7.5, 10.5), QPointF(12, 15));
            p.drawLine(QPointF(16.5, 10.5), QPointF(12, 15));
        } else {
            p.drawLine(QPointF(7.5, 8), QPointF(12, 3.5));
            p.drawLine(QPointF(16.5, 8), QPointF(12, 3.5));
        }
    } else if (n == "edit") {
        QPainterPath b;
        b.moveTo(5, 19);
        b.lineTo(6, 15);
        b.lineTo(16, 5);
        b.lineTo(19, 8);
        b.lineTo(9, 18);
        b.closeSubpath();
        p.drawPath(b);
        p.drawLine(QPointF(14, 7), QPointF(17, 10));
    } else if (n == "web" || n == "settings") {
        if (n == "web") {
            p.drawEllipse(QPointF(12, 12), 8, 8);
            p.drawEllipse(QRectF(8.5, 4, 7, 16));
            p.drawLine(QPointF(4, 12), QPointF(20, 12));
        } else {
            p.drawEllipse(QPointF(12, 12), 3, 3);
            for (int i = 0; i < 8; ++i) {
                p.save();
                p.translate(12, 12);
                p.rotate(i * 45);
                p.drawLine(QPointF(0, -6), QPointF(0, -8.5));
                p.restore();
            }
            p.drawEllipse(QPointF(12, 12), 6, 6);
        }
    } else if (n == "refresh") {
        p.drawArc(QRectF(5, 5, 14, 14), 40 * 16, 290 * 16);
        p.drawLine(QPointF(17.5, 4.5), QPointF(17.8, 8.8));
        p.drawLine(QPointF(17.8, 8.8), QPointF(13.5, 8.6));
    } else if (n == "fullscreen") {
        for (int sx : {-1, 1})
            for (int sy : {-1, 1}) {
                const QPointF c0(12 + sx * 8, 12 + sy * 8);
                p.drawLine(c0, c0 - QPointF(sx * 5, 0));
                p.drawLine(c0, c0 - QPointF(0, sy * 5));
            }
    } else if (n == "info") {
        p.drawEllipse(QPointF(12, 12), 8, 8);
        p.drawLine(QPointF(12, 11), QPointF(12, 16.5));
        p.setBrush(c);
        p.drawEllipse(QPointF(12, 8), 0.9, 0.9);
    } else if (n == "load") {
        p.drawArc(QRectF(3, 5, 18, 18), 0, 180 * 16);
        p.drawLine(QPointF(12, 14), QPointF(16.5, 9.5));
        p.setBrush(c);
        p.drawEllipse(QPointF(12, 14), 1.3, 1.3);
    } else if (n == "gpu") {
        p.drawRect(QRectF(6, 6, 12, 12));
        p.drawRect(QRectF(9.5, 9.5, 5, 5));
        for (int i = 0; i < 3; ++i) {
            const double x = 8.5 + i * 3.5;
            p.drawLine(QPointF(x, 3), QPointF(x, 6));
            p.drawLine(QPointF(x, 18), QPointF(x, 21));
            p.drawLine(QPointF(3, x), QPointF(6, x));
            p.drawLine(QPointF(18, x), QPointF(21, x));
        }
    } else if (n == "close" || n == "clear") {
        p.drawLine(QPointF(6, 6), QPointF(18, 18));
        p.drawLine(QPointF(18, 6), QPointF(6, 18));
    } else if (n == "view") {
        p.drawRect(QRectF(3.5, 5, 17, 14));
        p.drawLine(QPointF(12, 5), QPointF(12, 19));
        p.drawLine(QPointF(3.5, 12), QPointF(20.5, 12));
    } else if (n == "dot") {
        p.setPen(Qt::NoPen);
        p.setBrush(c);
        p.drawEllipse(QPointF(12, 12), 5, 5);
    } else if (n == "save") {
        p.drawRoundedRect(QRectF(4, 4, 16, 16), 2, 2);
        p.drawRect(QRectF(8, 4, 8, 5));
        p.drawRect(QRectF(7, 13, 10, 7));
    } else if (n == "rec") {
        p.drawEllipse(QPointF(12, 12), 8, 8);
        p.setPen(Qt::NoPen);
        p.setBrush(c);
        p.drawEllipse(QPointF(12, 12), 4.2, 4.2);
    } else if (n == "snapshot") {
        QPainterPath b;
        b.moveTo(3.5, 8);
        b.lineTo(7.5, 8);
        b.lineTo(9, 5.5);
        b.lineTo(15, 5.5);
        b.lineTo(16.5, 8);
        b.lineTo(20.5, 8);
        b.lineTo(20.5, 18.5);
        b.lineTo(3.5, 18.5);
        b.closeSubpath();
        p.drawPath(b);
        p.drawEllipse(QPointF(12, 13), 3.4, 3.4);
    } else if (n == "sound" || n == "mute") {
        QPainterPath s;
        s.moveTo(4, 9.5);
        s.lineTo(7.5, 9.5);
        s.lineTo(12, 5.5);
        s.lineTo(12, 18.5);
        s.lineTo(7.5, 14.5);
        s.lineTo(4, 14.5);
        s.closeSubpath();
        p.drawPath(s);
        if (n == "sound") {
            p.drawArc(QRectF(10, 8.5, 7, 7), -50 * 16, 100 * 16);
            p.drawArc(QRectF(8.5, 5, 12, 14), -50 * 16, 100 * 16);
        } else {
            p.drawLine(QPointF(15, 9.5), QPointF(20, 14.5));
            p.drawLine(QPointF(20, 9.5), QPointF(15, 14.5));
        }
    } else if (n == "maximize") {
        p.drawRect(QRectF(4.5, 4.5, 15, 15));
        p.drawLine(QPointF(4.5, 8), QPointF(19.5, 8));
    } else if (n == "restore") {
        p.drawRect(QRectF(4.5, 8.5, 11, 11));
        p.drawLine(QPointF(8.5, 8.5), QPointF(8.5, 4.5));
        p.drawLine(QPointF(8.5, 4.5), QPointF(19.5, 4.5));
        p.drawLine(QPointF(19.5, 4.5), QPointF(19.5, 15.5));
        p.drawLine(QPointF(19.5, 15.5), QPointF(15.5, 15.5));
    } else if (n == "stream") {
        p.drawRoundedRect(QRectF(3.5, 6, 17, 12), 2, 2);
        QFont f;
        f.setPixelSize(8);
        f.setBold(true);
        p.setFont(f);
        p.drawText(QRectF(3.5, 6, 17, 12), Qt::AlignCenter, "HD");
    } else if (n == "user") {
        p.drawEllipse(QPointF(12, 8.5), 3.8, 3.8);
        p.drawArc(QRectF(4.5, 13.5, 15, 13), 0, 180 * 16);
    } else if (n == "hdd") {
        p.drawRoundedRect(QRectF(4, 5.5, 16, 13), 2, 2);
        p.drawLine(QPointF(4, 14), QPointF(20, 14));
        p.setBrush(c);
        p.drawEllipse(QPointF(16.5, 16.2), 1.1, 1.1);
        p.drawEllipse(QPointF(12, 9.8), 2.2, 2.2);
        p.setBrush(Qt::NoBrush);
    } else if (n == "lock") {
        p.drawRoundedRect(QRectF(5, 11, 14, 9.5), 1.5, 1.5);
        p.drawArc(QRectF(8, 4, 8, 12), 0, 180 * 16);
        p.drawLine(QPointF(8, 10), QPointF(8, 11));
        p.drawLine(QPointF(16, 10), QPointF(16, 11));
        p.drawLine(QPointF(12, 14.5), QPointF(12, 17));
    } else if (n == "logout") {
        p.drawLine(QPointF(13, 4.5), QPointF(5, 4.5));
        p.drawLine(QPointF(5, 4.5), QPointF(5, 19.5));
        p.drawLine(QPointF(5, 19.5), QPointF(13, 19.5));
        p.drawLine(QPointF(10, 12), QPointF(20, 12));
        p.drawLine(QPointF(16.5, 8.5), QPointF(20, 12));
        p.drawLine(QPointF(16.5, 15.5), QPointF(20, 12));
    } else if (n == "play" || n == "pause" || n == "rewind" || n == "forward" || n == "next" ||
               n == "left" || n == "right") {
        p.setPen(Qt::NoPen);
        p.setBrush(c);
        auto tri = [&p](double x, double y, double w, double h, bool right) {
            QPainterPath t;
            if (right) {
                t.moveTo(x, y);
                t.lineTo(x + w, y + h / 2);
                t.lineTo(x, y + h);
            } else {
                t.moveTo(x + w, y);
                t.lineTo(x, y + h / 2);
                t.lineTo(x + w, y + h);
            }
            t.closeSubpath();
            p.drawPath(t);
        };
        if (n == "play") {
            tri(7, 5, 12, 14, true);
        } else if (n == "pause") {
            p.drawRoundedRect(QRectF(6.5, 5, 4, 14), 1, 1);
            p.drawRoundedRect(QRectF(13.5, 5, 4, 14), 1, 1);
        } else if (n == "rewind") {
            tri(3, 6, 9, 12, false);
            tri(12, 6, 9, 12, false);
        } else if (n == "forward") {
            tri(3, 6, 9, 12, true);
            tri(12, 6, 9, 12, true);
        } else if (n == "next") {
            tri(4, 6, 8, 12, true);
            tri(11, 6, 8, 12, true);
            p.drawRect(QRectF(18.5, 6, 2.2, 12));
        } else if (n == "left") {
            QPen pn(c, 2.2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
            p.setPen(pn);
            p.setBrush(Qt::NoBrush);
            p.drawLine(QPointF(14.5, 6), QPointF(8.5, 12));
            p.drawLine(QPointF(8.5, 12), QPointF(14.5, 18));
        } else {
            QPen pn(c, 2.2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
            p.setPen(pn);
            p.setBrush(Qt::NoBrush);
            p.drawLine(QPointF(9.5, 6), QPointF(15.5, 12));
            p.drawLine(QPointF(15.5, 12), QPointF(9.5, 18));
        }
    } else if (n == "move") {
        // PTZ: крестовина со стрелками
        QPen pn(c, 1.8, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        p.setPen(pn);
        p.setBrush(Qt::NoBrush);
        p.drawLine(QPointF(12, 3.5), QPointF(12, 20.5));
        p.drawLine(QPointF(3.5, 12), QPointF(20.5, 12));
        for (const auto &d : {QPointF(0, -1), QPointF(0, 1), QPointF(-1, 0), QPointF(1, 0)}) {
            const QPointF tip(12 + d.x() * 8.5, 12 + d.y() * 8.5);
            const QPointF side(d.y() * 3, d.x() * 3);
            const QPointF back(-d.x() * 3, -d.y() * 3);
            p.drawLine(tip, tip + back + side);
            p.drawLine(tip, tip + back - side);
        }
        p.drawEllipse(QPointF(12, 12), 2.2, 2.2);
    } else if (n == "panel_hide" || n == "panel_show") {
        // Боковая панель со стрелкой: «скрыть» — стрелка влево, «показать» — вправо
        QPen pn(c, 1.8, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
        p.setPen(pn);
        p.setBrush(Qt::NoBrush);
        p.drawRoundedRect(QRectF(3, 5, 18, 14), 2, 2);
        p.drawLine(QPointF(9, 5), QPointF(9, 19));
        if (n == "panel_hide") {
            p.drawLine(QPointF(16.5, 9), QPointF(13.5, 12));
            p.drawLine(QPointF(13.5, 12), QPointF(16.5, 15));
        } else {
            p.drawLine(QPointF(13.5, 9), QPointF(16.5, 12));
            p.drawLine(QPointF(16.5, 12), QPointF(13.5, 15));
        }
    } else if (n == "cut") {
        p.drawEllipse(QPointF(7, 17), 3, 3);
        p.drawEllipse(QPointF(17, 17), 3, 3);
        p.drawLine(QPointF(9.2, 14.8), QPointF(17.5, 3.5));
        p.drawLine(QPointF(14.8, 14.8), QPointF(6.5, 3.5));
    } else if (n == "folderopen") {
        QPainterPath f;
        f.moveTo(3, 18);
        f.lineTo(3, 6);
        f.lineTo(9.5, 6);
        f.lineTo(11.5, 8.5);
        f.lineTo(18, 8.5);
        f.lineTo(18, 11);
        p.drawPath(f);
        QPainterPath g;
        g.moveTo(3, 18);
        g.lineTo(6, 11);
        g.lineTo(21.5, 11);
        g.lineTo(18.5, 18);
        g.closeSubpath();
        p.drawPath(g);
    }
}

void paintIcon(QPainter &p, const QString &name, const QColor &color, const QRectF &r)
{
    p.save();
    p.setRenderHint(QPainter::Antialiasing);
    p.translate(r.topLeft());
    p.scale(r.width() / 24.0, r.height() / 24.0);
    drawIcon(p, name, color);
    p.restore();
}

QIcon icon(const QString &name, const QColor &color, int size)
{
    QIcon ic;
    for (int scale : {1, 2}) {
        for (auto mode : {QIcon::Normal, QIcon::Disabled, QIcon::Active}) {
            QPixmap pm(size * scale, size * scale);
            pm.fill(Qt::transparent);
            QPainter p(&pm);
            p.setRenderHint(QPainter::Antialiasing);
            p.scale(size * scale / 24.0, size * scale / 24.0);
            const QColor c = mode == QIcon::Disabled ? QColor("#5c616a") : mode == QIcon::Active ? QColor(Qt::white) : color;
            drawIcon(p, name, c);
            p.end();
            ic.addPixmap(pm, mode);
        }
    }
    return ic;
}

QIcon layoutIcon(const LayoutTemplate &t, int size)
{
    QIcon ic;
    for (int scale : {1, 2}) {
        for (auto mode : {QIcon::Normal, QIcon::Active}) {
            const int s = size * scale;
            QPixmap pm(s, s);
            pm.fill(Qt::transparent);
            QPainter p(&pm);
            const QColor c = mode == QIcon::Active ? QColor(Qt::white) : kText;
            const double pad = 1.5 * scale, W = s - 2 * pad, H = s - 2 * pad;
            const double gap = t.cols > 6 ? 0.5 * scale : 1.0 * scale;
            for (const QRect &r : t.cells) {
                const QRectF cell(pad + r.x() * W / t.cols + gap / 2, pad + r.y() * H / t.rows + gap / 2,
                                  r.width() * W / t.cols - gap, r.height() * H / t.rows - gap);
                p.fillRect(cell, c);
            }
            p.end();
            ic.addPixmap(pm, mode);
        }
    }
    return ic;
}

} // namespace Theme
