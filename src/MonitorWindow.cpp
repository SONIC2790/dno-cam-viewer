#include "MonitorWindow.h"
#include "DeviceStore.h"
#include "Theme.h"
#include "VideoGrid.h"

#include <QAction>
#include <QCloseEvent>
#include <QComboBox>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QScreen>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWindow>

namespace {

QToolButton *barBtn(const QString &icon, const QString &tip, QWidget *parent)
{
    auto *b = new QToolButton(parent);
    b->setIcon(Theme::icon(icon));
    b->setIconSize(QSize(18, 18));
    b->setToolTip(tip);
    b->setAutoRaise(true);
    return b;
}

} // namespace

MonitorWindow::MonitorWindow(DeviceStore *store, const QString &screenName, const QString &viewId,
                             std::function<bool(const QString &)> busy)
    : QWidget(nullptr), store_(store), screen_(screenName), viewId_(viewId), busy_(std::move(busy))
{
    setAttribute(Qt::WA_DeleteOnClose);
    setWindowTitle(tr("Доп. экран — DNO.CAM Viewer"));
    resize(1280, 760);

    // ---- Тонкая панель: вид, раскладка, во весь экран, закрыть ----
    bar_ = new QWidget;
    bar_->setObjectName("BottomBar");
    bar_->setFixedHeight(36);
    auto *bl = new QHBoxLayout(bar_);
    bl->setContentsMargins(10, 2, 6, 2);
    bl->setSpacing(4);
    title_ = new QLabel;
    title_->setObjectName("Hint");
    bl->addWidget(title_);
    bl->addSpacing(12);
    views_ = new QComboBox;
    views_->setMinimumWidth(160);
    views_->setToolTip(tr("Вид на этом мониторе (раскладка с камерами). Виды, открытые в других окнах, недоступны"));
    bl->addWidget(views_);
    auto *addView = barBtn("add", tr("Новый вид для этого монитора"), bar_);
    bl->addWidget(addView);
    layouts_ = new QComboBox;
    layouts_->setIconSize(QSize(18, 18));
    for (const auto &t : LayoutTemplate::presets())
        layouts_->addItem(Theme::layoutIcon(t, 18), QString("%1 (%2)").arg(t.name).arg(t.cells.size()), t.name);
    layouts_->setToolTip(tr("Раскладка"));
    bl->addWidget(layouts_);
    bl->addStretch();
    auto *hint = new QLabel(tr("Камеры — перетаскиванием из списка в главном окне"));
    hint->setObjectName("Hint");
    bl->addWidget(hint);
    bl->addSpacing(8);
    auto *fs = barBtn("fullscreen", tr("Во весь экран / в окне (F11, Esc)"), bar_);
    auto *close = barBtn("close", tr("Закрыть доп. экран"), bar_);
    bl->addWidget(fs);
    bl->addWidget(close);

    grid_ = new VideoGrid(store_);
    auto *lay = new QVBoxLayout(this);
    lay->setContentsMargins(0, 0, 0, 0);
    lay->setSpacing(0);
    lay->addWidget(bar_);
    lay->addWidget(grid_, 1);

    connect(views_, QOverload<int>::of(&QComboBox::activated), this, [this](int i) {
        const QString id = views_->itemData(i).toString();
        if (busy_ && busy_(id) && id != viewId_) {
            refreshViews(); // занят другим окном — вернуть выбор
            return;
        }
        switchView(id);
    });
    connect(addView, &QToolButton::clicked, this, [this] {
        bool ok = false;
        const QString name = QInputDialog::getText(this, tr("Новый вид"), tr("Название:"), QLineEdit::Normal,
                                                   tr("Монитор — вид %1").arg(store_->views().size() + 1), &ok);
        if (!ok || name.trimmed().isEmpty())
            return;
        const QString id = store_->addView(name.trimmed(), "2x2");
        switchView(id);
    });
    connect(layouts_, QOverload<int>::of(&QComboBox::activated), this,
            [this](int i) { grid_->setLayoutName(layouts_->itemData(i).toString()); });
    connect(grid_, &VideoGrid::cellsChanged, this, &MonitorWindow::save);
    connect(fs, &QToolButton::clicked, this, &MonitorWindow::fullscreenRequested);
    auto *fsAction = new QAction(this);
    fsAction->setShortcut(QKeySequence(Qt::Key_F11));
    connect(fsAction, &QAction::triggered, this, &MonitorWindow::fullscreenRequested);
    addAction(fsAction);
    connect(close, &QToolButton::clicked, this, &QWidget::close);
    connect(grid_, &VideoGrid::fullscreenRequested, this, [this] {
        if (!isFullScreen())
            emit fullscreenRequested();
    });

    switchView(viewId_);
}

void MonitorWindow::refreshViews()
{
    views_->clear();
    for (const auto &v : store_->views()) {
        const bool other = v.id != viewId_ && busy_ && busy_(v.id);
        views_->addItem(other ? tr("%1 (открыт в другом окне)").arg(v.name) : v.name, v.id);
        if (other) // недоступен
            views_->setItemData(views_->count() - 1, 0, Qt::UserRole - 1);
    }
    views_->setCurrentIndex(views_->findData(viewId_));
}

void MonitorWindow::switchView(const QString &id)
{
    ViewInfo *v = store_->view(id);
    if (!v)
        return;
    viewId_ = id;
    loading_ = true;
    grid_->loadView(*v);
    loading_ = false;
    layouts_->setCurrentIndex(std::max(0, layouts_->findData(grid_->layoutName())));
    refreshViews();
    emit viewChanged(screen_, viewId_);
}

void MonitorWindow::save()
{
    if (loading_)
        return;
    if (ViewInfo *v = store_->view(viewId_)) {
        v->layout = grid_->layoutName();
        v->cells = grid_->cells();
        v->streams = grid_->streamModes();
        store_->scheduleSave();
    }
    const int li = layouts_->findData(grid_->layoutName());
    if (li >= 0)
        layouts_->setCurrentIndex(li);
}

void MonitorWindow::showOnScreen(QScreen *screen)
{
    if (screen) {
        const QSize px = screen->size() * screen->devicePixelRatio();
        QString name = (screen->manufacturer() + " " + screen->model()).trimmed();
        title_->setText(tr("Монитор: %1 · %2×%3").arg(name.isEmpty() ? screen->name() : name).arg(px.width()).arg(px.height()));
        winId(); // создать окно, чтобы задать монитор до показа
        if (windowHandle())
            windowHandle()->setScreen(screen);
        setGeometry(screen->availableGeometry());
    }
    // По умолчанию — развёрнутое окно на весь монитор (с заголовком и панелью задач); во весь экран — F11
    if (!isFullScreen()) // уже во весь экран (F11) — так и оставить
        showMaximized();
    raise();
}

void MonitorWindow::setFullscreen(bool full)
{
    if (full == isFullScreen())
        return;
    if (full) {
        wasMaximized_ = isMaximized();
        Theme::fullScreenFriendly(this);
        showFullScreen();
    } else {
        grid_->muteAudio();
        wasMaximized_ ? showMaximized() : showNormal();
    }
}

void MonitorWindow::keyPressEvent(QKeyEvent *e)
{
    if (e->key() == Qt::Key_Escape && isFullScreen())
        emit fullscreenRequested();
    else
        QWidget::keyPressEvent(e);
}

void MonitorWindow::closeEvent(QCloseEvent *e)
{
    save();
    if (!closingByApp_)
        emit closedByUser(screen_);
    QWidget::closeEvent(e);
}
