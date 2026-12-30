#include "SystemLoad.h"
#include "Theme.h"

#include <QFile>
#include <QGridLayout>
#include <QLabel>
#include <QLocale>
#include <QMenu>
#include <QProgressBar>
#include <QTimer>
#include <QToolButton>
#include <QWidgetAction>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace {

struct CpuTime {
    quint64 total = 0;
    quint64 idle = 0;
};

struct Memory {
    quint64 total = 0;
    quint64 available = 0;
};

#ifdef Q_OS_WIN
quint64 ticks(const FILETIME &time)
{
    return (quint64(time.dwHighDateTime) << 32) | time.dwLowDateTime;
}

CpuTime cpuTime()
{
    FILETIME idle{}, kernel{}, user{};
    if (!GetSystemTimes(&idle, &kernel, &user))
        return {};
    return {ticks(kernel) + ticks(user), ticks(idle)};
}

Memory memory()
{
    MEMORYSTATUSEX data{};
    data.dwLength = sizeof(data);
    if (!GlobalMemoryStatusEx(&data))
        return {};
    return {data.ullTotalPhys, data.ullAvailPhys};
}
#else
CpuTime cpuTime()
{
    QFile file("/proc/stat");
    if (!file.open(QIODevice::ReadOnly))
        return {};
    const auto fields = file.readLine().simplified().split(' ');
    if (fields.size() < 5 || fields.first() != "cpu")
        return {};
    CpuTime result;
    // guest и guest_nice уже входят в user и nice.
    for (int i = 1; i < fields.size() && i <= 8; ++i) {
        const auto value = fields[i].toULongLong();
        result.total += value;
        if (i == 4 || i == 5)
            result.idle += value;
    }
    return result;
}

Memory memory()
{
    QFile file("/proc/meminfo");
    if (!file.open(QIODevice::ReadOnly))
        return {};
    Memory result;
    bool hasAvailable = false;
    for (QByteArray line; !(line = file.readLine()).isEmpty();) {
        const auto fields = line.simplified().split(' ');
        if (fields.size() < 2)
            continue;
        if (fields[0] == "MemTotal:")
            result.total = fields[1].toULongLong() * 1024;
        else if (fields[0] == "MemAvailable:") {
            result.available = fields[1].toULongLong(&hasAvailable) * 1024;
        }
        if (result.total && hasAvailable)
            return result;
    }
    return {};
}
#endif

QColor loadColor(int value)
{
    if (value >= 90)
        return Theme::kDanger;
    if (value >= 75)
        return Theme::kWarning;
    return value >= 0 ? Theme::kAccent : Theme::kTextDim;
}

struct LoadRow {
    QLabel *value;
    QProgressBar *bar;

    void update(int percent) const
    {
        value->setText(percent >= 0 ? QObject::tr("%1 %").arg(percent) : QStringLiteral("—"));
        bar->setValue(qMax(0, percent));
        const QColor color = loadColor(percent);
        if (bar->property("loadColor").value<QColor>() != color) {
            bar->setProperty("loadColor", color);
            bar->setStyleSheet(QStringLiteral("QProgressBar { background: #373b44; border: 0; border-radius: 3px; }"
                                              "QProgressBar::chunk { background: %1; border-radius: 3px; }").arg(color.name()));
        }
    }
};

LoadRow addRow(QGridLayout *layout, int row, const QString &title)
{
    auto *name = new QLabel(title);
    auto *value = new QLabel;
    value->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    value->setStyleSheet(QStringLiteral("font-weight: bold; color: #e8eaee;"));
    auto *bar = new QProgressBar;
    bar->setTextVisible(false);
    bar->setFixedHeight(6);
    bar->setAccessibleName(title);
    layout->addWidget(name, row, 0);
    layout->addWidget(value, row, 1);
    layout->addWidget(bar, row + 1, 0, 1, 2);
    return {value, bar};
}

} // namespace

QToolButton *createSystemLoadButton(QWidget *parent)
{
    auto *button = new QToolButton(parent);
    button->setObjectName("HeaderBtn");
    button->setIconSize(QSize(20, 20));
    button->setAutoRaise(true);
    button->setPopupMode(QToolButton::InstantPopup);
    button->setToolTip(QObject::tr("Нагрузка системы"));
    button->setAccessibleName(QObject::tr("Нагрузка системы"));

    auto *menu = new QMenu(button);
    auto *action = new QWidgetAction(menu);
    auto *panel = new QWidget;
    panel->setMinimumWidth(222);
    auto *layout = new QGridLayout(panel);
    layout->setContentsMargins(12, 8, 12, 10);
    layout->setVerticalSpacing(6);
    auto *title = new QLabel(QObject::tr("Нагрузка системы"));
    title->setStyleSheet(QStringLiteral("font-weight: bold; font-size: 10pt;"));
    layout->addWidget(title, 0, 0, 1, 2);
    const LoadRow cpu = addRow(layout, 1, QObject::tr("Процессор"));
    const LoadRow ram = addRow(layout, 3, QObject::tr("Оперативная память"));
    auto *memoryAmount = new QLabel;
    memoryAmount->setObjectName("Hint");
    layout->addWidget(memoryAmount, 5, 0, 1, 2);
    action->setDefaultWidget(panel);
    menu->addAction(action);
    button->setMenu(menu);

    auto *timer = new QTimer(button);
    auto refresh = [button, cpu, ram, memoryAmount, previous = CpuTime{}, percentCpu = -1,
                    iconColor = QColor()]() mutable {
        const CpuTime now = cpuTime();
        if (previous.total && now.total > previous.total && now.idle >= previous.idle) {
            const auto dt = now.total - previous.total;
            const auto idle = qMin(dt, now.idle - previous.idle);
            percentCpu = qRound(100.0 * (dt - idle) / dt);
        } else if (!now.total || now.total < previous.total || now.idle < previous.idle) {
            percentCpu = -1;
        }
        previous = now;
        const Memory mem = memory();
        const auto used = mem.total - qMin(mem.available, mem.total);
        const int percentRam = mem.total ? qRound(100.0 * used / mem.total) : -1;
        cpu.update(percentCpu);
        ram.update(percentRam);
        const QColor color = loadColor(qMax(percentCpu, percentRam));
        if (color != iconColor) {
            iconColor = color;
            button->setIcon(Theme::icon("load", color));
        }
        constexpr double gib = 1024.0 * 1024 * 1024;
        const QLocale locale;
        memoryAmount->setText(mem.total ? QObject::tr("%1 из %2 ГиБ").arg(locale.toString(used / gib, 'f', 1),
                                                                          locale.toString(mem.total / gib, 'f', 1))
                                         : QObject::tr("Данные о памяти недоступны"));
    };
    refresh();
    QObject::connect(timer, &QTimer::timeout, button, refresh);
    timer->start(1500);
    return button;
}
