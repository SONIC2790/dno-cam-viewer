#include "PtzPanel.h"
#include "DeviceStore.h"
#include "Ptz.h"
#include "Theme.h"

#include <QComboBox>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QSlider>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>

PtzPanel::PtzPanel(DeviceStore *store, QWidget *parent) : QWidget(parent, Qt::Tool), store_(store)
{
    setWindowTitle(tr("PTZ-управление"));
    setFocusPolicy(Qt::StrongFocus);
    auto *l = new QVBoxLayout(this);
    l->setContentsMargins(12, 10, 12, 12);
    l->setSpacing(8);
    title_ = new QLabel;
    title_->setObjectName("SectionTitle");
    l->addWidget(title_);
    status_ = new QLabel;
    status_->setObjectName("Hint");
    status_->setWordWrap(true);
    status_->setTextFormat(Qt::PlainText);
    l->addWidget(status_);

    controls_ = new QWidget;
    auto *cl = new QVBoxLayout(controls_);
    cl->setContentsMargins(0, 0, 0, 0);
    cl->setSpacing(8);

    // Стрелки 3×3
    auto *pad = new QGridLayout;
    pad->setSpacing(4);
    auto addContinuous = [this](QGridLayout *layout, QWidget *widget, int row, int column) {
        continuousControls_.push_back(widget);
        layout->addWidget(widget, row, column);
    };
    addContinuous(pad, holdButton("↖", tr("Влево-вверх"), -1, 1, 0), 0, 0);
    pad->addWidget(holdButton("▲", tr("Вверх (↑)"), 0, 1, 0), 0, 1);
    addContinuous(pad, holdButton("↗", tr("Вправо-вверх"), 1, 1, 0), 0, 2);
    pad->addWidget(holdButton("◀", tr("Влево (←)"), -1, 0, 0), 1, 0);
    auto *stop = new QToolButton;
    stop->setText("■");
    stop->setToolTip(tr("Стоп"));
    stop->setFixedSize(48, 48);
    connect(stop, &QToolButton::clicked, this, [this] {
        if (client_)
            client_->stop();
    });
    addContinuous(pad, stop, 1, 1);
    pad->addWidget(holdButton("▶", tr("Вправо (→)"), 1, 0, 0), 1, 2);
    addContinuous(pad, holdButton("↙", tr("Влево-вниз"), -1, -1, 0), 2, 0);
    pad->addWidget(holdButton("▼", tr("Вниз (↓)"), 0, -1, 0), 2, 1);
    addContinuous(pad, holdButton("↘", tr("Вправо-вниз"), 1, -1, 0), 2, 2);
    auto *padRow = new QHBoxLayout;
    padRow->addStretch();
    padRow->addLayout(pad);
    padRow->addStretch();
    cl->addLayout(padRow);

    // Зум и фокус
    auto *zf = new QGridLayout;
    zf->setHorizontalSpacing(6);
    addContinuous(zf, new QLabel(tr("Зум")), 0, 0);
    addContinuous(zf, holdButton("−", tr("Отдалить (−)"), 0, 0, -1), 0, 1);
    addContinuous(zf, holdButton("+", tr("Приблизить (+)"), 0, 0, 1), 0, 2);
    focusLabel_ = new QLabel(tr("Фокус"));
    zf->addWidget(focusLabel_, 1, 0);
    focusNear_ = holdButton("−", tr("Фокус ближе (PgDn)"), 0, 0, 0, -1);
    focusFar_ = holdButton("+", tr("Фокус дальше (PgUp)"), 0, 0, 0, 1);
    zf->addWidget(focusNear_, 1, 1);
    zf->addWidget(focusFar_, 1, 2);
    zf->setColumnStretch(3, 1);
    cl->addLayout(zf);

    auto *sp = new QHBoxLayout;
    auto *speedLabel = new QLabel(tr("Скорость"));
    sp->addWidget(speedLabel);
    speed_ = new QSlider(Qt::Horizontal);
    speed_->setRange(1, 8);
    speed_->setValue(5);
    speed_->setPageStep(1);
    sp->addWidget(speed_, 1);
    continuousControls_.append({speedLabel, speed_});
    cl->addLayout(sp);

    // Предустановки
    auto *pr = new QHBoxLayout;
    presets_ = new QComboBox;
    presets_->setMinimumWidth(150);
    presets_->setToolTip(tr("Предустановки (сохранённые положения камеры)"));
    auto *go = new QPushButton(tr("Перейти"));
    auto *save = new QToolButton;
    save->setIcon(Theme::icon("save"));
    save->setToolTip(tr("Запомнить текущее положение как предустановку…"));
    pr->addWidget(presets_, 1);
    pr->addWidget(go);
    pr->addWidget(save);
    continuousControls_.append({presets_, go, save});
    cl->addLayout(pr);
    connect(go, &QPushButton::clicked, this, [this] {
        if (client_ && presets_->currentIndex() >= 0)
            client_->gotoPreset(presets_->currentData().toString());
    });
    connect(presets_, QOverload<int>::of(&QComboBox::activated), this, [this](int i) {
        if (client_ && i >= 0)
            client_->gotoPreset(presets_->itemData(i).toString());
    });
    connect(save, &QToolButton::clicked, this, &PtzPanel::savePreset);

    motionHint_ = new QLabel;
    motionHint_->setObjectName("Hint");
    motionHint_->setWordWrap(true);
    cl->addWidget(motionHint_);
    l->addWidget(controls_);
    setControlsEnabled(false);
    setFixedWidth(300);
}

QToolButton *PtzPanel::holdButton(const QString &text, const QString &tip, int pan, int tilt, int zoom, int focus)
{
    auto *b = new QToolButton;
    b->setText(text);
    b->setToolTip(tip);
    b->setFixedSize(48, pan || tilt ? 48 : 36);
    QFont f = b->font();
    f.setPointSizeF(f.pointSizeF() * 1.3);
    b->setFont(f);
    connect(b, &QToolButton::pressed, this, [this, pan, tilt, zoom, focus] {
        if (!client_)
            return;
        if (focus)
            client_->focus(focus, speed_->value());
        else
            client_->move(pan, tilt, zoom, speed_->value());
    });
    connect(b, &QToolButton::released, this, [this, focus] {
        if (!client_)
            return;
        if (focus)
            client_->focus(0, speed_->value());
        else
            client_->stop();
    });
    return b;
}

void PtzPanel::setControlsEnabled(bool on)
{
    controls_->setEnabled(on);
    const bool step = on && client_ && client_->kind() == PtzClient::Kind::Xiaomi;
    for (auto *widget : continuousControls_)
        widget->setVisible(!step);
    motionHint_->setText(step ? tr("Нажмите стрелку, чтобы повернуть камеру на один шаг.")
                              : tr("Удерживайте кнопку для движения. Отпустите для остановки. Клавиши: стрелки, + и −."));
    const bool f = on && client_ && client_->hasFocus();
    focusNear_->setVisible(f);
    focusFar_->setVisible(f);
    focusLabel_->setVisible(f);
}

void PtzPanel::setCamera(const QString &camId)
{
    if (client_) {
        PtzClient *old = client_;
        old->disconnect(this);
        old->stop();
        QTimer::singleShot(4000, old, &QObject::deleteLater); // дать уйти команде «стоп»
        client_ = nullptr;
    }
    camId_ = camId;
    CameraInfo cam;
    QString devId;
    int ch = 0;
    const DeviceInfo *dev = nullptr;
    if (store_->visible(camId, DeviceStore::Right::Live) && store_->channel(camId, &cam) && parseChannelId(camId, &devId, &ch))
        dev = store_->device(devId);
    title_->setText(cam.name.isEmpty() ? tr("Камера") : cam.name);
    presets_->clear();
    if (!dev) {
        status_->setText(tr("Камера не найдена"));
        setControlsEnabled(false);
        return;
    }
    status_->setText(tr("Проверка поддержки PTZ…"));
    setControlsEnabled(false);
    client_ = new PtzClient(*dev, ch, this);
    if (store_->remote()) client_->useServer(store_->remote(),camId);
    connect(client_, &PtzClient::ready, this, [this](bool ok, const QString &msg) {
        status_->setText(ok ? msg : msg + tr(". Управление недоступно."));
        setControlsEnabled(ok);
        if (ok)
            setFocus();
    });
    connect(client_, &PtzClient::presetsChanged, this, &PtzPanel::fillPresets);
    connect(client_, &PtzClient::failed, this, [this](const QString &msg) { status_->setText(msg); });
    client_->probe();
}

void PtzPanel::fillPresets()
{
    const QString cur = presets_->currentData().toString();
    presets_->clear();
    if (!client_)
        return;
    for (const auto &p : client_->presets())
        presets_->addItem(p.name.isEmpty() ? tr("Предустановка %1").arg(p.token) : QString("%1. %2").arg(p.token, p.name), p.token);
    if (presets_->count() == 0)
        presets_->setPlaceholderText(tr("Нет предустановок"));
    const int i = presets_->findData(cur);
    if (i >= 0)
        presets_->setCurrentIndex(i);
}

void PtzPanel::savePreset()
{
    if (!client_ || client_->kind() == PtzClient::Kind::None)
        return;
    QString token;
    if (client_->kind() != PtzClient::Kind::Onvif) {
        // Номер: следующий свободный, можно ввести свой (перезапишет)
        int next = 1;
        for (const auto &p : client_->presets())
            next = std::max(next, p.token.toInt() + 1);
        bool ok = false;
        const int n = QInputDialog::getInt(this, tr("Предустановка"),
                                           tr("Номер предустановки (занятый — будет перезаписан):"), next, 1, 255, 1, &ok);
        if (!ok)
            return;
        token = QString::number(n);
    }
    bool ok = false;
    const QString name = QInputDialog::getText(this, tr("Предустановка"), tr("Название (необязательно):"), QLineEdit::Normal,
                                               QString(), &ok);
    if (!ok)
        return;
    for (const auto &p : client_->presets())
        if (!token.isEmpty() && p.token == token &&
            QMessageBox::question(this, tr("Предустановка"),
                                  tr("Предустановка %1 уже есть на камере. Перезаписать текущим положением?").arg(token)) !=
                QMessageBox::Yes)
            return;
    client_->savePreset(token, name.trimmed());
    status_->setText(tr("Предустановка отправлена на камеру"));
}

void PtzPanel::keyPressEvent(QKeyEvent *e)
{
    if (e->isAutoRepeat() || !client_ || !controls_->isEnabled()) {
        QWidget::keyPressEvent(e);
        return;
    }
    switch (e->key()) {
    case Qt::Key_Left: keyPan_ = -1; break;
    case Qt::Key_Right: keyPan_ = 1; break;
    case Qt::Key_Up: keyTilt_ = 1; break;
    case Qt::Key_Down: keyTilt_ = -1; break;
    case Qt::Key_Plus:
    case Qt::Key_Equal: keyZoom_ = 1; break;
    case Qt::Key_Minus: keyZoom_ = -1; break;
    case Qt::Key_PageUp: client_->focus(1, speed_->value()); return;
    case Qt::Key_PageDown: client_->focus(-1, speed_->value()); return;
    default: QWidget::keyPressEvent(e); return;
    }
    client_->move(keyPan_, keyTilt_, keyZoom_, speed_->value());
}

void PtzPanel::keyReleaseEvent(QKeyEvent *e)
{
    if (e->isAutoRepeat() || !client_) {
        QWidget::keyReleaseEvent(e);
        return;
    }
    switch (e->key()) {
    case Qt::Key_Left:
    case Qt::Key_Right: keyPan_ = 0; break;
    case Qt::Key_Up:
    case Qt::Key_Down: keyTilt_ = 0; break;
    case Qt::Key_Plus:
    case Qt::Key_Equal:
    case Qt::Key_Minus: keyZoom_ = 0; break;
    case Qt::Key_PageUp:
    case Qt::Key_PageDown: client_->focus(0, speed_->value()); return;
    default: QWidget::keyReleaseEvent(e); return;
    }
    client_->move(keyPan_, keyTilt_, keyZoom_, speed_->value());
}

void PtzPanel::hideEvent(QHideEvent *e)
{
    if (client_)
        client_->stop(); // закрыли окно во время движения — остановить камеру
    keyPan_ = keyTilt_ = keyZoom_ = 0;
    QWidget::hideEvent(e);
}
