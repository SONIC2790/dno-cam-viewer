#include <QUrl>
#include "ArchivePage.h"
#include "RecServer.h"
#include "DeviceStore.h"
#include "DeviceTree.h"
#include "ExportDialog.h"
#include "Theme.h"
#include "Timeline.h"
#include "VideoGrid.h"

#include <QButtonGroup>
#include <QCalendarWidget>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QPointer>
#include <QShortcut>
#include <QSettings>
#include <QSplitter>
#include <QTableView>
#include <QTextCharFormat>
#include <QTimer>
#include <QDialogButtonBox>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QListWidget>
#include <QLineEdit>
#include <QMessageBox>
#include <QMenu>
#include <QPushButton>
#include <QToolButton>
#include <QVBoxLayout>

namespace {

class ArchiveCalendar : public QCalendarWidget {
public:
    QSize minimumSizeHint() const override
    {
        QSize size = QCalendarWidget::minimumSizeHint();
        // Рамка таблицы занимает место сверх минимальной ширины столбцов.
        if (const auto *view = findChild<QTableView *>()) {
            const auto *header = view->horizontalHeader();
            const int tableWidth = header->count() * header->minimumSectionSize() + 2 * view->frameWidth();
            size.setWidth(qMax(size.width(), tableWidth));
        }
        return size;
    }

protected:
    void paintCell(QPainter *painter, const QRect &rect, const QDate &date) const override
    {
        QCalendarWidget::paintCell(painter, rect, date);
        if (dateTextFormat(date).background().style() == Qt::NoBrush)
            return;
        // Цвет строки таблицы и выделение даты могут перекрыть фон, поэтому рисуем отдельную отметку.
        painter->save();
        painter->setPen(Qt::NoPen);
        painter->setBrush(QColor("#62e6a3"));
        painter->drawRoundedRect(QRect(rect.center().x() - 6, rect.bottom() - 3, 13, 3), 1.5, 1.5);
        painter->restore();
    }
};

} // namespace

static QToolButton *tb(const QString &icon, const QString &tip, QWidget *parent)
{
    auto *b = new QToolButton(parent);
    if (!icon.isEmpty())
        b->setIcon(Theme::icon(icon));
    b->setIconSize(QSize(20, 20));
    b->setToolTip(tip);
    b->setAutoRaise(true);
    return b;
}

// Текстовые кнопки (масштаб шкалы)
static QToolButton *textBtn(const QString &text, const QString &tip, QWidget *parent)
{
    auto *b = new QToolButton(parent);
    b->setText(text);
    b->setToolTip(tip);
    b->setAutoRaise(true);
    b->setMinimumSize(34, 30);
    QFont f = b->font();
    f.setPointSizeF(11);
    b->setFont(f);
    return b;
}

ArchivePage::ArchivePage(DeviceStore *store, QWidget *parent) : QWidget(parent), store_(store)
{
    auto *root = new QHBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);
    auto *split = new QSplitter(Qt::Horizontal);
    root->addWidget(split);

    // ---- Слева: устройства и календарь ----
    auto *left = new QWidget;
    left->setObjectName("LeftPanel");
    auto *ll = new QVBoxLayout(left);
    ll->setContentsMargins(8, 8, 8, 8);
    ll->setSpacing(8);
    // Источник: архив устройства (карта памяти / регистратор) или служба записи этого компьютера
    {
        const auto remote = store_->remote();
        const bool serverAvailable = remote ? remote->recorder() : RecServer::available();
        const bool deviceAvailable = !remote || remote->deviceArchive();
        const auto key = store_->clientKey()+"archive/source";
        auto *srcRow = new QHBoxLayout;
        srcRow->setSpacing(0);
        auto *devBtn = deviceSourceBtn_ = new QToolButton;
        devBtn->setText(tr("Устройства"));
        devBtn->setToolTip(tr("Архив с карт памяти камер и дисков регистраторов"));
        auto *srvBtn = serverSourceBtn_ = new QToolButton;
        srvBtn->setText(tr("Сервер записи"));
        srvBtn->setToolTip(tr("Записи службы в разделе «Сервер записи»"));
        auto *grp = new QButtonGroup(this);
        for (QToolButton *b : {devBtn, srvBtn}) {
            b->setCheckable(true);
            b->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
            b->setMinimumHeight(28);
            grp->addButton(b);
            srcRow->addWidget(b);
        }
        const bool server = !deviceAvailable || (serverAvailable &&
            QSettings().value(key,remote ? "server" : "device").toString()=="server");
        Archive::setSource(server ? Archive::Source::Server : Archive::Source::Device);
        (server ? srvBtn : devBtn)->setChecked(true);
        connect(srvBtn, &QToolButton::toggled, this, [this,key](bool on) {
            Archive::setSource(on ? Archive::Source::Server : Archive::Source::Device);
            QSettings().setValue(key, on ? "server" : "device");
            const bool wasPlaying = playStart_.isValid() && !paused_;
            const QDateTime at = current();
            rebuildRows();
            if (playStart_.isValid()) {
                seek(at);
                if (!wasPlaying)
                    setPaused(true);
            }
        });
        devBtn->setVisible(deviceAvailable && (remote || serverAvailable));
        srvBtn->setVisible(serverAvailable || (remote && !deviceAvailable));
        ll->addLayout(srcRow);
    }
    auto *title = new QLabel(tr("Каналы (перетащите в окно или дважды щёлкните)"));
    title->setObjectName("Hint");
    title->setWordWrap(true);
    ll->addWidget(title);
    tree_ = new DeviceTree(store_);
    tree_->setEditable(false);
    ll->addWidget(tree_, 1);
    calendar_ = new ArchiveCalendar;
    calendar_->setGridVisible(false);
    calendar_->setVerticalHeaderFormat(QCalendarWidget::NoVerticalHeader);
    calendar_->setMaximumDate(QDate::currentDate());
    calendar_->setSelectedDate(QDate::currentDate());
    calendar_->setFirstDayOfWeek(Qt::Monday);
    calendar_->setMinimumHeight(220);
    calendar_->setToolTip(tr("Выделены дни, в которых найдены записи хотя бы одного канала в сетке архива."));
    // Стрелки месяцев в стиле программы (стандартные — зелёные)
    if (auto *prev = calendar_->findChild<QToolButton *>("qt_calendar_prevmonth"))
        prev->setIcon(Theme::icon("left", Theme::kText, 16));
    if (auto *nextM = calendar_->findChild<QToolButton *>("qt_calendar_nextmonth"))
        nextM->setIcon(Theme::icon("right", Theme::kText, 16));
    ll->addWidget(calendar_);
    auto *tools = new QHBoxLayout;
    auto *events = new QPushButton(tr("Поиск событий"));
    events->setToolTip(tr("Метки архива и поиск движения в выделенной области кадра"));
    tools->addWidget(events);
    connect(events, &QPushButton::clicked, this, [this] { inspectArchive(false); });
    if (!store_->remote()) {
        logButton_ = new QPushButton(tr("Журнал"));
        logButton_->setToolTip(tr("Журнал устройства за выбранный день"));
        logButton_->hide();
        tools->addWidget(logButton_);
        connect(logButton_, &QPushButton::clicked, this, [this] { inspectArchive(true); });
    }
    ll->addLayout(tools);
    split->addWidget(left);

    // ---- Справа: видео, управление, шкала ----
    auto *right = new QWidget;
    auto *rl = new QVBoxLayout(right);
    rl->setContentsMargins(0, 0, 0, 0);
    rl->setSpacing(0);
    grid_ = new VideoGrid(store_);
    if (store_->remote()) {
        grid_->setEditable(false);
        grid_->setStretch(store_->remote()->settings["stretch"].toBool(true));
    }
    grid_->setArchiveMode([this](const CameraInfo &cam, QString *fastUrl) { return urlFor(cam, fastUrl); });
    grid_->setLayoutName("2x2");
    grid_->setPaused(true);
    rl->addWidget(grid_, 1);

    auto *bar = new QWidget;
    bar->setObjectName("BottomBar");
    auto *bl = new QHBoxLayout(bar);
    bl->setContentsMargins(8, 4, 8, 4);
    bl->setSpacing(2);
    auto *back = tb("rewind", tr("Назад на 30 с"), bar);
    playBtn_ = tb("play", tr("Воспроизведение / пауза (пробел)"), bar);
    playBtn_->setIconSize(QSize(24, 24));
    auto *fwd = tb("forward", tr("Вперёд на 30 с"), bar);
    auto *next = tb("next", tr("К следующей записи"), bar);
    connect(back, &QToolButton::clicked, this, [this] { step(-30); });
    connect(fwd, &QToolButton::clicked, this, [this] { step(30); });
    connect(playBtn_, &QToolButton::clicked, this, [this] { setPaused(!paused_); });
    connect(next, &QToolButton::clicked, this, [this] {
        const QDateTime n = timeline_->nextRecord(current().addSecs(60));
        if (n.isValid())
            seek(n);
    });
    cutBtn_ = tb("cut", tr("Ножницы: отметьте на шкале начало и конец фрагмента для экспорта"), bar);
    cutBtn_->setCheckable(true);
    auto *exp = tb("export", tr("Экспорт фрагмента в MP4…"), bar);
    connect(cutBtn_, &QToolButton::toggled, this, [this](bool on) {
        timeline_->setSelectMode(on);
        hint_->setText(on ? tr("Ножницы: щёлкните на шкале начало фрагмента, затем конец (или протяните мышью)")
                          : QString());
    });
    connect(exp, &QToolButton::clicked, this, [this] {
        if (timeline_->hasSelection()) {
            openExport(timeline_->selectionFrom(), timeline_->selectionTo(), {});
        } else {
            const QDateTime c = current();
            openExport(c, c.addSecs(300), {});
        }
    });
    for (auto *b : {back, playBtn_, fwd, next})
        bl->addWidget(b);
    auto *speed = textBtn(tr("1×"), tr("Скорость воспроизведения. При ускорении звук отключается. "
                                        "Фактическая скорость зависит от устройства и сети."), bar);
    auto *menu = new QMenu(speed);
    speed->setMenu(menu);
    speed->setPopupMode(QToolButton::InstantPopup);
    for (int rate = 1; rate <= StreamDecoder::MaxPlaybackSpeed; rate *= 2) {
        auto *action = menu->addAction(tr("%1×").arg(rate));
        action->setCheckable(true);
        action->setChecked(rate == 1);
        connect(action, &QAction::triggered, this, [this, speed, menu, action, rate] {
            for (auto *item : menu->actions())
                item->setChecked(item == action);
            if (grid_->archiveSpeed() == rate)
                return;
            const QDateTime at = current();
            grid_->setArchiveSpeed(rate);
            speed->setText(action->text());
            if (rate > 1)
                grid_->muteAudio();
            if (!paused_ && playStart_.isValid())
                seek(at);
        });
    }
    bl->addWidget(speed);
    bl->addSpacing(10);
    bl->addWidget(cutBtn_);
    bl->addWidget(exp);
    auto *files = tb("folderopen", tr("Файлы на регистраторе за выбранный день"), bar);
    files->setText(tr("Файлы"));
    files->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    files->setMinimumHeight(30);
    bl->addWidget(files);
    connect(files, &QToolButton::clicked, this, &ArchivePage::openArchiveFiles);
    auto *addMark = textBtn(tr("+ Закладка"), tr("Сохранить текущий момент и камеры"), bar);
    auto *marks = textBtn(tr("Закладки"), tr("Открыть, выгрузить или удалить закладку"), bar);
    bl->addWidget(addMark);
    bl->addWidget(marks);
    if (store_->remote()) {
        marks->setToolTip(tr("Закладки пользователя на сервере"));
    }
    connect(addMark, &QToolButton::clicked, this, &ArchivePage::addBookmark);
    connect(marks, &QToolButton::clicked, this, &ArchivePage::showBookmarks);
    bl->addSpacing(12);
    timeLabel_ = new QLabel("—");
    timeLabel_->setObjectName("Clock");
    timeLabel_->setMinimumWidth(170);
    bl->addWidget(timeLabel_);
    bl->addSpacing(12);
    hint_ = new QLabel;
    hint_->setObjectName("Hint");
    bl->addWidget(hint_, 1);

    // масштаб шкалы
    const QVector<QPair<QString, int>> zooms = {{tr("24 ч"), 86400}, {tr("6 ч"), 21600}, {tr("1 ч"), 3600}, {tr("10 мин"), 600}};
    for (const auto &z : zooms) {
        auto *b = textBtn(z.first, tr("Масштаб шкалы: %1").arg(z.first), bar);
        QFont f = b->font();
        f.setPointSizeF(8.5);
        b->setFont(f);
        const int span = z.second;
        connect(b, &QToolButton::clicked, this, [this, span] { timeline_->zoomTo(span); });
        bl->addWidget(b);
    }
    bl->addSpacing(12);
    // раскладка
    layoutGroup_ = new QButtonGroup(this);
    layoutGroup_->setExclusive(true);
    for (const QString &n : {QString("1x1"), QString("2x2"), QString("3x3"), QString("4x4")}) {
        auto *b = new QToolButton(bar);
        b->setObjectName("LayoutBtn");
        b->setCheckable(true);
        b->setIcon(Theme::layoutIcon(LayoutTemplate::byName(n)));
        b->setIconSize(QSize(22, 22));
        b->setToolTip(tr("Окон: %1").arg(LayoutTemplate::byName(n).cells.size()));
        b->setProperty("layout", n);
        b->setChecked(n == "2x2");
        layoutGroup_->addButton(b);
        bl->addWidget(b);
    }
    connect(layoutGroup_, QOverload<QAbstractButton *>::of(&QButtonGroup::buttonClicked), this,
            [this](QAbstractButton *b) { setLayoutName(b->property("layout").toString()); });
    rl->addWidget(bar);

    timeline_ = new Timeline;
    rl->addWidget(timeline_);

    // легенда
    auto *legend = new QLabel(tr("<span style='color:#27ae60'>■</span> Постоянная запись &nbsp; "
                                 "<span style='color:#f1c40f'>■</span> Движение / событие &nbsp; "
                                 "<span style='color:#e74c3c'>■</span> Тревога &nbsp; "
                                 "<span style='color:#9b59b6'>■</span> Вручную &nbsp;&nbsp; "
                                 "<span style='color:#38ddff'>■</span> Локальное движение &nbsp; "
                                 "Колесо — масштаб, щелчок — переход"));
    legend->setObjectName("Hint");
    legend->setWordWrap(true);
    legend->setContentsMargins(10, 2, 10, 4);
    rl->addWidget(legend);
    split->addWidget(right);
    split->setStretchFactor(1, 1);
    split->setSizes({270, 1200});

    // ---- Связи ----
    connect(tree_, &DeviceTree::showChannels, this, [this](const QVector<QString> &ids) {
        int start = grid_->selectedCell() >= 0 && ids.size() == 1 ? grid_->selectedCell() : grid_->firstFreeCell();
        grid_->placeCameras(ids, start < 0 ? 0 : start);
    });
    connect(grid_, &VideoGrid::cellsChanged, this, [this] {
        rebuildRows();
        if (playStart_.isValid() && !paused_)
            seek(current()); // новые окна — синхронно с остальными
    });
    connect(grid_, &VideoGrid::message, hint_, &QLabel::setText);
    connect(grid_, &VideoGrid::folderBlocked, this, &ArchivePage::folderBlocked);
    connect(store_, &DeviceStore::accessChanged, this, &ArchivePage::reloadMotionMarks);
    connect(timeline_, &Timeline::seekRequested, this, [this](const QDateTime &t) { seek(t); });
    connect(timeline_, &Timeline::selectionFinished, this, [this](const QDateTime &a, const QDateTime &b) {
        cutBtn_->setChecked(false); // выделение остаётся на шкале
        openExport(a, b, {});
    });
    connect(grid_, &VideoGrid::exportRequested, this, [this](const QString &camId) {
        QDateTime a, b;
        if (timeline_->hasSelection()) {
            a = timeline_->selectionFrom();
            b = timeline_->selectionTo();
        } else {
            a = current();
            b = a.addSecs(300);
        }
        openExport(a, b, {camId});
    });
    connect(calendar_, &QCalendarWidget::selectionChanged, this, [this] { dayChanged(calendar_->selectedDate()); });
    connect(calendar_, &QCalendarWidget::currentPageChanged, this, &ArchivePage::refreshCalendarDays);
    connect(store_, &DeviceStore::deviceUpdated, grid_, &VideoGrid::reloadDevice);

    auto *space = new QShortcut(QKeySequence(Qt::Key_Space), this);
    space->setContext(Qt::WidgetWithChildrenShortcut);
    connect(space, &QShortcut::activated, this, [this] { setPaused(!paused_); });

    auto *timer = new QTimer(this);
    connect(timer, &QTimer::timeout, this, &ArchivePage::tick);
    timer->start(250);

    if (auto *server = store_->remote() ? nullptr : RecServer::instance())
        connect(server, &RecServer::changed, this, [this] {
            if (active_ && Archive::source() == Archive::Source::Server)
                refreshCalendarDays();
        });
    timeline_->setDay(QDate::currentDate());
    rebuildRows();
}

ArchivePage::~ArchivePage() = default;

void ArchivePage::setEditable(bool on) { admin_ = on; if (logButton_) logButton_->setVisible(on); }

void ArchivePage::setActive(bool on)
{
    if (active_ && !on)
        grid_->muteAudio();
    active_ = on;
    if (on) {
        refreshCalendarDays();
    } else if (calendarSearch_) {
        calendarSearch_->cancel();
        calendarSearch_->deleteLater();
        calendarSearch_ = nullptr;
    }
    if (!on && !paused_)
        setPaused(true);
}

void ArchivePage::markCalendarDay(const QDate &day)
{
    if (!day.isValid() || markedDays_.contains(day))
        return;
    markedDays_.insert(day);
    QTextCharFormat format;
    format.setBackground(QColor("#1c583e"));
    format.setForeground(QColor("#e0fff0"));
    calendar_->setDateTextFormat(day, format);
}

void ArchivePage::refreshCalendarDays()
{
    const QDate today = QDate::currentDate();
    if (calendar_->maximumDate() != today) {
        serverCalendarRequested_.clear();
        ++calendarGeneration_;
        calendar_->setMaximumDate(today);
    }
    const QDate month(calendar_->yearShown(), calendar_->monthShown(), 1);
    const QDate last = qMin(month.addMonths(1).addDays(-1), today);
    const auto source = Archive::source();
    const bool scopeChanged = source != calendarSource_ || rowCams_ != calendarCams_;
    if (scopeChanged || last != calendarLast_ || month != calendarMonth_) {
        if (calendarSearch_) {
            calendarSearch_->cancel();
            calendarSearch_->deleteLater();
            calendarSearch_ = nullptr;
        }
        if (scopeChanged) {
            ++calendarGeneration_;
            serverCalendarRequested_.clear();
            calendarProgress_.clear();
            calendarDailyFallback_.clear();
            for (const auto &day : markedDays_)
                calendar_->setDateTextFormat(day, QTextCharFormat());
            markedDays_.clear();
        } else if (month != calendarMonth_ && calendarMonth_.isValid() && source == Archive::Source::Device) {
            // Сохраняем прогресс по концу проверенного периода: новые сутки требуют нового поиска.
            calendarProgress_.insert(calendarLast_, qMakePair(calendarProbeDay_, calendarProbeRow_));
        }
        calendarMonth_ = month;
        calendarLast_ = last;
        calendarSource_ = source;
        calendarCams_ = rowCams_;
        const auto progress = calendarProgress_.value(last, qMakePair(last, 0));
        calendarProgress_.remove(last);
        calendarProbeDay_ = progress.first;
        calendarProbeRow_ = progress.second;
    }
    if (source == Archive::Source::Server) {
        auto *server = RecServer::instance();
        if (!active_ || calendarCams_.isEmpty() ||
            (store_->remote() ? !store_->remote()->recorder() : !server || server->state() != RecServer::State::Online))
            return;
        const int generation = calendarGeneration_;
        const QPointer<ArchivePage> page(this);
        for (const auto &camId : calendarCams_) {
            if (serverCalendarRequested_.contains(camId))
                continue;
            serverCalendarRequested_.insert(camId);
            auto completed = [page, generation, camId](bool ok, const QVector<QDate> &days) {
                if (!page || generation != page->calendarGeneration_)
                    return;
                if (!ok) {
                    page->serverCalendarRequested_.remove(camId);
                    return;
                }
                for (const auto &day : days)
                    page->markCalendarDay(day);
            };
            if (auto remote = store_->remote()) {
                remote->fetch(this, "/api/archive/days?src=server&cam=" + QUrl::toPercentEncoding(camId),
                              [completed](RemoteSession::Reply reply) {
                    QVector<QDate> days;
                    for (auto value : reply.data["days"].toArray()) {
                        auto date = QDate::fromString(value.toString(), Qt::ISODate);
                        if (date.isValid()) days.append(date);
                    }
                    completed(reply.error.isEmpty(), days);
                });
            } else server->days(camId, calendar_->minimumDate(), QDate::currentDate(), completed);
        }
    } else {
        QTimer::singleShot(0, this, &ArchivePage::probeCalendarDay);
    }
}

void ArchivePage::probeCalendarDay()
{
    if (!active_ || remoteCalendarPending_ || calendarSource_ != Archive::Source::Device || calendarSearch_ || pendingSearches_ > 0)
        return;
    const QDate last = qMin(calendarMonth_.addMonths(1).addDays(-1), QDate::currentDate());
    while (calendarProbeRow_ < calendarCams_.size()) {
        CameraInfo cam;
        const bool ok = store_->channel(calendarCams_[calendarProbeRow_], &cam);
        const DeviceInfo *device = ok ? store_->device(cam.deviceId) : nullptr;
        while (calendarProbeDay_ >= calendarMonth_ && markedDays_.contains(calendarProbeDay_))
            calendarProbeDay_ = calendarProbeDay_.addDays(-1);
        if (auto remote = store_->remote()) {
            const auto camId = calendarCams_[calendarProbeRow_];
            const auto info = remote->channels.value(camId);
            if (info["deviceArchive"].toBool() && calendarProbeDay_>=calendarMonth_) {
                const auto day = calendarProbeDay_;
                const auto key = qMakePair(calendarMonth_,calendarProbeRow_);
                const bool range = last>calendarMonth_ && info["deviceCalendarRange"].toBool() &&
                                   !calendarDailyFallback_.contains(key);
                const QByteArray path = "/api/archive/day?src=device&calendar=1&cam=" + QUrl::toPercentEncoding(camId) +
                    "&date=" + (range ? calendarMonth_ : day).toString(Qt::ISODate).toLatin1() +
                    "&end=" + (range ? last : day).toString(Qt::ISODate).toLatin1();
                remoteCalendarPending_ = true;
                remote->fetch(this,path,[this,day,last,key,range,generation=calendarGeneration_](RemoteSession::Reply reply) {
                    remoteCalendarPending_ = false;
                    if (generation==calendarGeneration_ && key.first==calendarMonth_) {
                        for (auto value : reply.data["days"].toArray()) {
                            const auto date = QDate::fromString(value.toString(),Qt::ISODate);
                            if (date.isValid()) markCalendarDay(date);
                        }
                        calendarProbeDay_ = day.addDays(-1);
                        if (range && !reply.error.isEmpty()) {
                            calendarDailyFallback_.insert(key);
                            calendarProbeDay_ = last;
                        } else if (range || !reply.error.isEmpty()) {
                            ++calendarProbeRow_;
                            calendarProbeDay_ = last;
                        }
                    }
                    QTimer::singleShot(350,this,&ArchivePage::probeCalendarDay);
                });
                return;
            }
        } else if (device && Archive::supported(*device) && calendarProbeDay_ >= calendarMonth_) {
            const QDate day = calendarProbeDay_;
            const auto key = qMakePair(calendarMonth_, calendarProbeRow_);
            const bool range = last > calendarMonth_ && Archive::supportsCalendarRange(*device) &&
                               !calendarDailyFallback_.contains(key);
            auto *search = calendarSearch_ = new RecordSearch(this);
            connect(search, &RecordSearch::finished, this, [this, search, day, last, key, range](const QVector<RecordSegment> &segments, const QString &error) {
                calendarSearch_ = nullptr;
                search->deleteLater();
                for (const auto &seg : segments) {
                    for (QDate d = seg.start.date(); d <= last && QDateTime(d, QTime(0, 0)) < seg.end; d = d.addDays(1))
                        markCalendarDay(d);
                }
                calendarProbeDay_ = day.addDays(-1);
                if (range && !error.isEmpty() && !search->property("xiaomiCalendar").toBool()) {
                    calendarDailyFallback_.insert(key);
                    calendarProbeDay_ = last;
                } else if (range || !error.isEmpty()) {
                    ++calendarProbeRow_;
                    calendarProbeDay_ = last;
                }
                QTimer::singleShot(350, this, &ArchivePage::probeCalendarDay);
            });
            search->setProperty("xiaomiCalendar", device->vendor == "xiaomi");
            search->start(*device, cam.channel, range ? calendarMonth_ : day, Archive::Source::Device, true,
                          range ? last : day);
            return;
        }
        ++calendarProbeRow_;
        calendarProbeDay_ = last;
    }
}

QString ArchivePage::urlFor(const CameraInfo &cam, QString *fastUrl) const
{
    const DeviceInfo *d = store_->device(cam.deviceId);
    if (!d || (!store_->remote() && !Archive::supported(*d)) || !playStart_.isValid())
        return QString();
    const QDateTime from = paused_ && pausedAt_.isValid() ? pausedAt_ : current();
    const QString id = channelId(d->id, cam.channel);
    const QDateTime end = timeline_->recordEndAt(rowCams_.indexOf(id), from);
    if (pendingSearches_ > 0 || !end.isValid())
        return QString();
    const QDateTime to = end;
    if (!store_->remote() && fastUrl && grid_->archiveSpeed() > 1 && Archive::source() == Archive::Source::Device)
        *fastUrl = Archive::downloadUrl(*d, cam.channel, from, to, nullptr);
    return previewUrl(cam, from, to);
}

QString ArchivePage::previewUrl(const CameraInfo &cam, const QDateTime &from, const QDateTime &end) const
{
    const auto *d = store_->device(cam.deviceId);
    if (!d || !store_->visible(cam.id, DeviceStore::Right::Archive)) return {};
    const QString id = cam.id;
    if (store_->remote())
        return "/api/archive/play?cam=" + QString::fromLatin1(QUrl::toPercentEncoding(id)) +
               (Archive::source()==Archive::Source::Server ? "&src=server" : "&src=device") +
               "&from=" + from.toString(Qt::ISODate) + "&to=" + end.toString(Qt::ISODate);
    return Archive::playbackUrl(*d, cam.channel, from, end);
}

QDateTime ArchivePage::current() const
{
    if (!playStart_.isValid())
        return QDateTime(timeline_->day(), QTime(0, 0));
    if (paused_)
        return pausedAt_.isValid() ? pausedAt_ : playStart_;
    if (grid_->archiveSpeed() > 1 && playbackClock_.isValid()) {
        const auto media = grid_->archiveTime();
        if (media.isValid())
            return media;
    }
    return playbackClock_.isValid() ? playStart_.addMSecs(playbackClock_.elapsed() * grid_->archiveSpeed()) : playStart_;
}

void ArchivePage::syncArchiveDay(const QDate &day)
{
    if (day == timeline_->day())
        return;
    if (calendar_->maximumDate() != QDate::currentDate())
        refreshCalendarDays();
    {
        const QSignalBlocker block(calendar_);
        calendar_->setSelectedDate(day);
    }
    timeline_->setDay(day);
    rebuildRows();
}

void ArchivePage::seek(const QDateTime &t)
{
    const QDateTime target = t;
    if (!target.isValid() || target.date() > QDate::currentDate() || target.date() < calendar_->minimumDate())
        return;
    // Перешли на другой день по шкале/кнопкам — меняем дату
    syncArchiveDay(target.date());

    if (grid_->recordingCount() > 0)
        grid_->stopAllRecordings(); // сохранение фрагмента привязано к прежнему месту
    playStart_ = target;
    pausedAt_ = target;
    paused_ = false;
    playbackClock_.invalidate();
    playbackWaiting_.invalidate();
    grid_->setPaused(true);
    grid_->restartAll();
    updatePlayback(target);
    grid_->setPaused(false);
    playBtn_->setIcon(Theme::icon("pause"));
    timeline_->setCursorTime(target);
    tick();
}

void ArchivePage::setPaused(bool on)
{
    if (!playStart_.isValid()) {
        // Ещё не начинали — начинаем с курсора или первой записи
        QDateTime t = timeline_->cursorTime();
        if (!t.isValid() || t.date() != timeline_->day())
            t = timeline_->nextRecord(QDateTime(timeline_->day(), QTime(0, 0)));
        if (t.isValid())
            seek(t);
        return;
    }
    if (on == paused_)
        return;
    if (on) {
        pausedAt_ = current();
        paused_ = true;
        grid_->setPaused(true, true);
        playBtn_->setIcon(Theme::icon("play"));
    } else {
        seek(pausedAt_);
    }
}

void ArchivePage::step(int secs)
{
    const QDateTime t = current().addSecs(secs);
    if (!t.isValid() || t.date() > QDate::currentDate() || t.date() < calendar_->minimumDate())
        return;
    if (paused_ && playStart_.isValid()) {
        pausedAt_ = t;
        playStart_ = t;
        syncArchiveDay(t.date());
        timeline_->setCursorTime(t);
        tick();
        return;
    }
    seek(t);
}

void ArchivePage::dayChanged(const QDate &d)
{
    if (playStart_.isValid() && !paused_)
        setPaused(true);
    playStart_ = QDateTime();
    pausedAt_ = QDateTime();
    paused_ = true;
    grid_->setPaused(true);
    grid_->restartAll();
    playBtn_->setIcon(Theme::icon("play"));
    timeline_->setDay(d);
    timeline_->setCursorTime(QDateTime());
    autoStartPending_ = true;
    rebuildRows();
}

void ArchivePage::reloadMotionMarks()
{
    for (int i=0; i<rowCams_.size(); ++i) {
        MotionMarks::List marks;
        MotionMarks::read(MotionMarks::path(*store_,rowCams_[i],timeline_->day(),Archive::source()==Archive::Source::Server),marks);
        timeline_->setMotionMarks(i,marks);
    }
}

void ArchivePage::rebuildRows()
{
    ++remoteGeneration_;
    for (auto *s : searches_) {
        s->cancel();
        s->deleteLater();
    }
    searches_.clear();
    rowCams_.clear();
    QStringList labels;
    for (int i = 0; i < grid_->tileCount(); ++i) {
        const QString id = grid_->tileCamera(i);
        if (id.isEmpty() || rowCams_.contains(id) || !store_->visible(id, DeviceStore::Right::Archive))
            continue;
        CameraInfo cam;
        if (!store_->channel(id, &cam))
            continue;
        rowCams_.push_back(id);
        labels << cam.name;
    }
    timeline_->setRows(labels);
    reloadMotionMarks();
    pendingSearches_ = 0;
    searchErrors_.clear();
    refreshCalendarDays();
    if (rowCams_.isEmpty()) {
        hint_->setText(tr("Перетащите каналы из списка слева, выберите дату в календаре"));
        return;
    }
    const QDate day = timeline_->day();
    if (store_->remote()) {
        if (Archive::source()==Archive::Source::Server && !store_->remote()->recorder()) {
            hint_->setText(tr("На сервере не установлена служба записи"));
            return;
        }
        hint_->setText(tr("Поиск записей…"));
        if (!playStart_.isValid()) autoStartPending_ = true;
        pendingSearches_ = rowCams_.size();
        for (int r = 0; r < rowCams_.size(); ++r) searchRemoteDay(r, day);
        return;
    }
    QVector<QPair<DeviceInfo, int>> requests;
    for (int r = 0; r < rowCams_.size(); ++r) {
        CameraInfo cam;
        store_->channel(rowCams_[r], &cam);
        const DeviceInfo *d = store_->device(cam.deviceId);
        if (!d || !Archive::supported(*d)) {
            const QString text = tr("Архив для этого устройства пока не поддерживается");
            searchErrors_.insert(rowCams_[r], text);
            timeline_->setRowStatus(r, text);
            continue;
        }
        auto *s = new RecordSearch(this);
        searches_.push_back(s);
        requests.append(qMakePair(*d, cam.channel));
        timeline_->setRowStatus(r, tr("поиск записей…"));
        connect(s, &RecordSearch::finished, this,
                [this, r, s, day](const QVector<RecordSegment> &segs, const QString &err) {
                    timeline_->setSegments(r, segs);
                    if (!segs.isEmpty())
                        markCalendarDay(day);
                    if (!err.isEmpty()) {
                        searchErrors_.insert(rowCams_[r], err);
                        timeline_->setRowStatus(r, err);
                    } else if (!s->warning().isEmpty())
                        timeline_->setRowStatus(r, "⚠ " + s->warning());
                    else if (segs.isEmpty())
                        timeline_->setRowStatus(r, tr("нет записей за этот день"));
                    if (--pendingSearches_ == 0)
                        searchesDone();
                });
    }
    hint_->setText(tr("Поиск записей…"));
    if (!playStart_.isValid())
        autoStartPending_ = true;
    pendingSearches_ = requests.size();
    if (pendingSearches_ == 0)
        searchesDone();
    for (int i = 0; i < requests.size(); ++i)
        searches_[i]->start(requests[i].first, requests[i].second, day);
}

void ArchivePage::searchesDone()
{
    hint_->setText(QString());
    QTimer::singleShot(0, this, &ArchivePage::probeCalendarDay);
    if (store_->remote() && !searchErrors_.isEmpty() && searchErrors_.size() == rowCams_.size()) {
        hint_->setText(searchErrors_.constBegin().value());
        autoStartPending_ = false;
        return;
    }
    if (active_ && playStart_.isValid())
        updatePlayback(current());
    if (!autoStartPending_ || playStart_.isValid())
        return;
    autoStartPending_ = false;
    // Сегодня — последние 10 минут, другой день — с первой записи
    const QDate day = timeline_->day();
    QDateTime t;
    if (day == QDate::currentDate()) {
        const QDateTime recent = QDateTime::currentDateTime().addSecs(-600);
        t = timeline_->hasRecordAt(recent) ? recent : timeline_->nextRecord(QDateTime(day, QTime(0, 0)));
    } else {
        t = timeline_->nextRecord(QDateTime(day, QTime(0, 0)));
    }
    if (!t.isValid()) {
        hint_->setText(tr("За выбранный день записей не найдено"));
        return;
    }
    if (active_)
        seek(t);
    else
        timeline_->setCursorTime(t);
}

void ArchivePage::tick()
{
    if (active_ && calendar_->maximumDate() != QDate::currentDate())
        refreshCalendarDays();
    const QDateTime cur = current();
    if (playStart_.isValid()) {
        timeline_->setCursorTime(cur);
        timeLabel_->setText(cur.toString("dd.MM.yyyy  HH:mm:ss"));
    } else {
        timeLabel_->setText(timeline_->cursorTime().isValid() ? timeline_->cursorTime().toString("dd.MM.yyyy  HH:mm:ss")
                                                              : QStringLiteral("—"));
    }
    if (!active_ || !playStart_.isValid())
        return;
    if (!paused_ && pendingSearches_ == 0 && !playbackClock_.isValid()) {
        if (!playbackWaiting_.isValid())
            playbackWaiting_.start();
        int waitMs = 12000;
        for (const auto &id : rowCams_) {
            CameraInfo camera;
            if (store_->channel(id, &camera)) {
                const auto *device = store_->device(camera.deviceId);
                if (device && device->vendor == "xiaomi" && Archive::source() == Archive::Source::Device
                    && Archive::playbackEnd(*device, cur).isValid()) {
                    waitMs = 60000;
                    break;
                }
            }
        }
        if (!timeline_->hasRecordAt(cur) || playbackWaiting_.hasExpired(waitMs)) {
            playbackClock_.start();
        } else {
            for (int i = 0; i < grid_->tileCount(); ++i)
                if (grid_->tilePosition(i) >= 0) {
                    playbackClock_.start();
                    break;
                }
        }
    }
    // В промежутках без видео продолжаем отсчёт от последней позиции потока.
    if (!paused_ && grid_->archiveSpeed() > 1 && playbackClock_.isValid()) {
        playStart_ = cur;
        playbackClock_.restart();
    }
    if (!paused_ && cur.date() != timeline_->day()) {
        if (cur.date() <= QDate::currentDate())
            seek(cur);
        else
            setPaused(true);
        return;
    }
    updatePlayback(cur);
}

void ArchivePage::updatePlayback(const QDateTime &time)
{
    for (int i = 0; i < grid_->tileCount(); ++i) {
        const QString id = grid_->tileCamera(i);
        if (id.isEmpty())
            continue;
        QDateTime end = timeline_->recordEndAt(rowCams_.indexOf(id), time);
        CameraInfo camera;
        if (end.isValid() && store_->channel(id, &camera)) {
            if (const auto *device = store_->device(camera.deviceId)) {
                const auto clipEnd = Archive::playbackEnd(*device, time);
                if (clipEnd.isValid())
                    end = std::min(end, clipEnd);
            }
        }
        QString status = searchErrors_.value(id);
        if (status.isEmpty() && pendingSearches_ > 0)
            status = tr("Поиск записей…");
        if (status.isEmpty() && !end.isValid())
            status = tr("Нет записи на это время");
        grid_->syncArchiveTile(i, time, end, status);
    }
    grid_->update();
}

void ArchivePage::setLayoutName(const QString &name)
{
    grid_->setLayoutName(name);
    for (QAbstractButton *b : layoutGroup_->buttons())
        if (b->property("layout").toString() == name)
            b->setChecked(true);
}

void ArchivePage::openCamera(const QString &camId)
{
    int cell = -1;
    bool others = false;
    for (int i = 0; i < grid_->tileCount(); ++i) {
        const QString id = grid_->tileCamera(i);
        if (id == camId)
            cell = i;
        else if (!id.isEmpty())
            others = true;
    }
    if (cell < 0 && !others) {
        // В архиве пусто — показываем канал на всё окно
        setLayoutName("1x1");
        cell = 0;
    }
    if (cell < 0) {
        cell = grid_->firstFreeCell();
        if (cell < 0)
            cell = grid_->selectedCell() >= 0 ? grid_->selectedCell() : 0;
    }
    // Воспроизведение ещё не начато — смотрим сегодняшний день (последние минуты, см. searchesDone)
    if (!playStart_.isValid() && calendar_->selectedDate() != QDate::currentDate())
        calendar_->setSelectedDate(QDate::currentDate());
    if (grid_->tileCamera(cell) != camId)
        grid_->assignCamera(cell, camId);
    tree_->setFocus();
}

namespace {

QString bookmarkKey(const DeviceStore *store)
{
    return "archive/bookmarks/" + QString::fromLatin1(store->viewer().toUtf8().toBase64(QByteArray::Base64UrlEncoding)) + "_items";
}

QJsonArray loadBookmarks(const QString &key)
{
    return QJsonDocument::fromJson(QSettings().value(key).toByteArray()).array();
}

bool saveBookmarks(const QString &key, const QJsonArray &marks)
{
    QSettings settings;
    settings.setValue(key, QJsonDocument(marks).toJson(QJsonDocument::Compact));
    settings.sync();
    return settings.status() == QSettings::NoError;
}

} // namespace

void ArchivePage::updateBookmark(const QJsonObject &mark,bool remove)
{
    const auto body = QJsonDocument(QJsonObject{{"mark",mark},{"remove",remove}}).toJson(QJsonDocument::Compact);
    QByteArray path = "/api/archive/bookmark?src=";
    path += mark["server"].toBool() ? "server" : "device";
    if (store_->remote()->deviceArchive()) path += "&deviceArchive=1";
    store_->remote()->fetch(this,path,[this,remove](RemoteSession::Reply r) {
        if (!r.error.isEmpty()) return hint_->setText(r.error);
        store_->remote()->settings["bookmarks"] = r.data["bookmarks"];
        hint_->setText(remove ? tr("Закладка удалена") : tr("Закладка сохранена на сервере"));
    },body);
}

void ArchivePage::addBookmark()
{
    if (rowCams_.isEmpty()) {
        hint_->setText(tr("Добавьте камеры в архив, чтобы создать закладку"));
        return;
    }
    const QDateTime at = playStart_.isValid() ? current() : timeline_->cursorTime();
    if (!at.isValid()) {
        hint_->setText(tr("Выберите время на шкале"));
        return;
    }
    const QString key = bookmarkKey(store_);
    bool ok = false;
    const QString comment = QInputDialog::getText(this, tr("Новая закладка"), tr("Комментарий"),
                                                 QLineEdit::Normal, QString(), &ok).trimmed();
    if (!ok || key != bookmarkKey(store_))
        return;
    QJsonArray cells;
    for (const auto &id : grid_->cells())
        cells.append(rowCams_.contains(id) ? id : QString());
    const bool interval = timeline_->hasSelection() && timeline_->selectionFrom() <= at && at < timeline_->selectionTo();
    auto marks = loadBookmarks(key);
    marks.prepend(QJsonObject{{"time", at.toUTC().toString(Qt::ISODateWithMs)}, {"comment", comment},
                              {"layout", grid_->layoutName()}, {"cells", cells}, {"server", Archive::source() == Archive::Source::Server},
                              {"from", (interval ? timeline_->selectionFrom() : at).toUTC().toString(Qt::ISODateWithMs)},
                              {"to", (interval ? timeline_->selectionTo() : at.addSecs(300)).toUTC().toString(Qt::ISODateWithMs)}});
    if (store_->remote()) return updateBookmark(marks.first().toObject(),false);
    if (saveBookmarks(key, marks))
        hint_->setText(tr("Закладка сохранена"));
    else
        QMessageBox::warning(this, tr("Закладки"), tr("Не удалось сохранить закладку"));
}

void ArchivePage::showBookmarks()
{
    const QString key = bookmarkKey(store_);
    auto marks = store_->remote() ? store_->remote()->settings["bookmarks"].toArray() : loadBookmarks(key);
    QDialog dialog(this);
    dialog.setWindowTitle(tr("Закладки архива"));
    dialog.resize(640, 380);
    auto *layout = new QVBoxLayout(&dialog);
    auto *list = new QListWidget(&dialog);
    layout->addWidget(list);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    auto *open = buttons->addButton(tr("Открыть"), QDialogButtonBox::ActionRole);
    auto *exp = buttons->addButton(tr("Выгрузить…"), QDialogButtonBox::ActionRole);
    auto *remove = buttons->addButton(tr("Удалить"), QDialogButtonBox::ActionRole);
    layout->addWidget(buttons);

    const auto setActions = [=](int row) {
        open->setEnabled(row >= 0);
        exp->setEnabled(row >= 0);
        remove->setEnabled(row >= 0);
    };
    connect(list, &QListWidget::currentRowChanged, &dialog, setActions);
    for (const auto &value : marks) {
        const auto mark = value.toObject();
        const auto time = QDateTime::fromString(mark.value("time").toString(), Qt::ISODateWithMs).toLocalTime();
        const QString comment = mark.value("comment").toString();
        QString text = time.toString("dd.MM.yyyy  HH:mm:ss");
        if (!comment.isEmpty())
            text += "   " + comment;
        list->addItem(text);
    }
    list->setCurrentRow(0);
    setActions(list->currentRow());
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(open, &QPushButton::clicked, &dialog, [&] { dialog.done(1); });
    connect(exp, &QPushButton::clicked, &dialog, [&] { dialog.done(2); });
    connect(list, &QListWidget::itemDoubleClicked, &dialog, [&] { dialog.done(1); });
    connect(remove, &QPushButton::clicked, &dialog, [&] {
        const int row = list->currentRow();
        if (row < 0 || key != bookmarkKey(store_))
            return;
        if (store_->remote()) {
            updateBookmark(marks.at(row).toObject(),true);
            dialog.reject();
            return;
        }
        auto remaining = marks;
        remaining.removeAt(row);
        if (!saveBookmarks(key, remaining)) {
            QMessageBox::warning(&dialog, tr("Закладки"), tr("Не удалось удалить закладку"));
            return;
        }
        marks = remaining;
        delete list->takeItem(row);
    });
    const int action = dialog.exec();
    const int row = list->currentRow();
    if (!action || row < 0 || key != bookmarkKey(store_))
        return;
    const auto mark = marks.at(row).toObject();
    const auto time = QDateTime::fromString(mark.value("time").toString(), Qt::ISODateWithMs).toLocalTime();
    if (!time.isValid() || time.date() > QDate::currentDate() || time.date() < calendar_->minimumDate())
        return;
    const bool server = mark.value("server").toBool();
    if (server && !(store_->remote() ? store_->remote()->recorder() : RecServer::available())) {
        QMessageBox::warning(this, tr("Закладки"), tr("Для этой закладки нужна служба записи"));
        return;
    }
    ViewInfo view;
    view.layout = mark.value("layout").toString();
    QVector<QString> channels;
    for (const auto &value : mark.value("cells").toArray()) {
        const QString id = value.toString();
        if (store_->channel(id, nullptr) && store_->visible(id, DeviceStore::Right::Archive)) {
            view.cells << id;
            if (!channels.contains(id))
                channels << id;
        } else {
            view.cells << QString();
        }
    }
    if (channels.isEmpty()) {
        QMessageBox::information(this, tr("Закладки"), tr("Камеры из этой закладки недоступны"));
        return;
    }
    const auto source = server ? Archive::Source::Server : Archive::Source::Device;
    const auto exportBookmark = [&] {
        const auto from = QDateTime::fromString(mark.value("from").toString(), Qt::ISODateWithMs).toLocalTime();
        const auto to = QDateTime::fromString(mark.value("to").toString(), Qt::ISODateWithMs).toLocalTime();
        openExport(from, to, channels, channels);
    };
    if (action == 2 && Archive::source() == source) {
        exportBookmark();
        return;
    }
    if (playStart_.isValid() && !paused_)
        setPaused(true);
    {
        const QSignalBlocker block(serverSourceBtn_);
        (server ? serverSourceBtn_ : deviceSourceBtn_)->setChecked(true);
        Archive::setSource(source);
        QSettings().setValue(store_->clientKey()+"archive/source", server ? "server" : "device");
    }
    grid_->loadView(view);
    for (auto *button : layoutGroup_->buttons())
        if (button->property("layout").toString() == view.layout)
            button->setChecked(true);
    const bool sameDay = time.date() == timeline_->day();
    playStart_ = pausedAt_ = time;
    paused_ = true;
    if (sameDay)
        rebuildRows();
    seek(time);
    if (action == 2)
        exportBookmark();
}

// ---------------- Экспорт ----------------

void ArchivePage::openArchiveFiles()
{
    QVector<QString> channels;
    const auto candidates = rowCams_.isEmpty() ? tree_->selectedChannels() : rowCams_;
    for (const auto &id : candidates) {
        CameraInfo cam;
        if (!store_->visible(id, DeviceStore::Right::Archive) || !store_->channel(id, &cam))
            continue;
        const auto *device = store_->device(cam.deviceId);
        if (device && (store_->remote() || Archive::supportsFileList(*device)))
            channels.push_back(id);
    }
    if (channels.isEmpty()) {
        hint_->setText(tr("Выберите канал с доступным архивом"));
        return;
    }
    const QDate day = calendar_->selectedDate();
    openExport(QDateTime(day, QTime(0, 0)), QDateTime(day.addDays(1), QTime(0, 0)), channels, channels, true);
}

void ArchivePage::openExport(const QDateTime &from, const QDateTime &to, const QVector<QString> &checked,
                             const QVector<QString> &channels, bool files)
{
    const auto &available = channels.isEmpty() ? rowCams_ : channels;
    if (available.isEmpty()) {
        hint_->setText(tr("Сначала добавьте каналы в окна архива"));
        return;
    }
    ExportDialog d(store_, available, checked, from, to, this, files ? ExportDialog::Mode::Files : ExportDialog::Mode::Period);
    if (d.exec() != QDialog::Accepted)
        return;
    const auto reqs = d.requests();
    if (reqs.isEmpty())
        return;
    if (!exportWin_) {
        exportWin_ = new ExportWindow(this);
        connect(exportWin_, &ExportWindow::changed, this,
                [this] { emit exportsChanged(exportWin_->activeCount(), exportWin_->totalCount()); });
    }
    exportWin_->add(reqs);
}

void ArchivePage::showExports()
{
    if (!exportWin_)
        return;
    exportWin_->show();
    exportWin_->raise();
    exportWin_->activateWindow();
}

int ArchivePage::exportsActive() const { return exportWin_ ? exportWin_->activeCount() : 0; }

void ArchivePage::searchRemoteDay(int row, const QDate &day)
{
    const auto id = rowCams_[row];
    const QByteArray path = "/api/archive/day?cam=" + QUrl::toPercentEncoding(id) +
        (Archive::source()==Archive::Source::Server ? "&src=server&date=" : "&src=device&date=") +
        day.toString(Qt::ISODate).toLatin1();
    timeline_->setRowStatus(row, tr("поиск записей…"));
    store_->remote()->fetch(this, path, [this, row, id, day, generation = remoteGeneration_](RemoteSession::Reply reply) {
        if (generation != remoteGeneration_) return;
        QVector<RecordSegment> segments;
        const QDateTime midnight(day, QTime(0, 0));
        for (auto value : reply.data["segments"].toArray()) {
            auto o = value.toObject();
            auto k = o["k"].toString();
            segments.append(RecordSegment{midnight.addSecs(o["s"].toInt()), midnight.addSecs(o["e"].toInt()),
                k == "motion" ? RecordSegment::Motion : k == "alarm" ? RecordSegment::Alarm :
                k == "manual" ? RecordSegment::Manual : RecordSegment::Continuous});
        }
        timeline_->setSegments(row, segments);
        if (!segments.isEmpty()) markCalendarDay(day);
        QString status = reply.error;
        if (!status.isEmpty()) searchErrors_.insert(id, status);
        else if (segments.isEmpty()) status = tr("нет записей за этот день");
        else status = reply.data["warning"].toString();
        if (!status.isEmpty()) timeline_->setRowStatus(row, status);
        if (--pendingSearches_ == 0) searchesDone();
    });
}
