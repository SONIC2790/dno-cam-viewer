#include "Timeline.h"
#include "Theme.h"

#include <QMouseEvent>
#include <QPainterPath>
#include <QPainter>
#include <QToolTip>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>

namespace {
constexpr int kLabelW = 150;
constexpr int kRulerH = 24;
constexpr int kRowH = 16;

QColor kindColor(RecordSegment::Kind k)
{
    switch (k) {
    case RecordSegment::Motion: return QColor("#f1c40f");
    case RecordSegment::Alarm: return QColor("#e74c3c");
    case RecordSegment::Manual: return QColor("#9b59b6");
    default: return QColor("#27ae60");
    }
}
} // namespace

Timeline::Timeline(QWidget *parent) : QWidget(parent)
{
    setMouseTracking(true);
    setMinimumHeight(kRulerH + kRowH + 8);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    day_ = QDate::currentDate();
}

QSize Timeline::sizeHint() const { return QSize(800, kRulerH + std::max(1, rows_.size()) * kRowH + 10); }

void Timeline::setSelectMode(bool on)
{
    selectMode_ = on;
    if (on)
        clearSelection();
    setCursor(on ? Qt::CrossCursor : Qt::ArrowCursor);
    update();
}

void Timeline::clearSelection()
{
    selA_ = selB_ = -1;
    selDragging_ = false;
    update();
}

QDateTime Timeline::selectionFrom() const
{
    return hasSelection() ? QDateTime(day_, QTime(0, 0)).addSecs(qint64(std::min(selA_, selB_))) : QDateTime();
}

QDateTime Timeline::selectionTo() const
{
    return hasSelection() ? QDateTime(day_, QTime(0, 0)).addSecs(qint64(std::ceil(std::max(selA_, selB_))))
                          : QDateTime();
}

void Timeline::setDay(const QDate &day)
{
    day_ = day;
    selA_ = selB_ = -1;
    for (auto &r : rows_) {
        r.segs.clear();
        r.marks.clear();
    }
    update();
}

void Timeline::setRows(const QStringList &labels)
{
    rows_.clear();
    for (const auto &l : labels)
        rows_.push_back({l, QString(), {}, {}});
    setFixedHeight(sizeHint().height());
    updateGeometry();
    update();
}

void Timeline::setMotionMarks(int row, const MotionMarks::List &marks)
{
    if (row<0 || row>=rows_.size()) return;
    rows_[row].marks = marks;
    update();
}

// Попадание только в бирюзовую полоску. На остальной шкале сохраняется точный переход.
QPair<int,int> Timeline::markAt(QPoint pos) const
{
    const int y = pos.y()-kRulerH-3;
    if (y<0 || y/kRowH>=rows_.size() || y%kRowH<9 || y%kRowH>13) return {};
    const auto &marks = rows_[y/kRowH].marks;
    auto it = std::upper_bound(marks.cbegin(),marks.cend(),secAt(pos.x()+0.5),
        [](double s,const auto &m){return s<m.first;});
    if (it==marks.cbegin()) return {};
    --it;
    if (it->second<=viewStart_ || pos.x()>=std::max(qRound(xOf(it->first))+3,qRound(xOf(it->second)))) return {};
    return *it;
}

void Timeline::setSegments(int row, const QVector<RecordSegment> &s)
{
    if (row < 0 || row >= rows_.size())
        return;
    rows_[row].segs = s;
    rows_[row].status.clear();
    update();
}

void Timeline::setRowStatus(int row, const QString &text)
{
    if (row < 0 || row >= rows_.size())
        return;
    rows_[row].status = text;
    update();
}

void Timeline::setCursorTime(const QDateTime &t)
{
    if (t == cursor_)
        return;
    cursor_ = t;
    // Курсор ушёл за край окна — сдвигаем окно (кроме момента, когда пользователь тянет шкалу)
    if (!dragging_ && cursor_.date() == day_) {
        const double s = QTime(0, 0).secsTo(cursor_.time());
        if (s < viewStart_ || s > viewStart_ + span_) {
            viewStart_ = s - span_ * 0.1;
            clampView();
        }
    }
    update();
}

void Timeline::zoomTo(int spanSecs)
{
    const double center = cursor_.isValid() && cursor_.date() == day_ ? QTime(0, 0).secsTo(cursor_.time())
                                                                       : viewStart_ + span_ / 2;
    span_ = std::clamp<double>(spanSecs, 300, 86400);
    viewStart_ = center - span_ / 2;
    clampView();
    update();
}

void Timeline::clampView()
{
    span_ = std::clamp<double>(span_, 300, 86400);
    viewStart_ = std::clamp<double>(viewStart_, 0, 86400 - span_);
}

QRect Timeline::trackRect() const { return QRect(kLabelW, 0, width() - kLabelW - 8, height()); }

double Timeline::xOf(double sec) const
{
    const QRect tr = trackRect();
    return tr.left() + (sec - viewStart_) / span_ * tr.width();
}

double Timeline::secAt(int x) const
{
    const QRect tr = trackRect();
    return viewStart_ + double(x - tr.left()) / std::max(1, tr.width()) * span_;
}

QDateTime Timeline::nextRecord(const QDateTime &t) const
{
    QDateTime best;
    for (const auto &r : rows_)
        for (const auto &s : r.segs) {
            if (s.end <= t)
                continue;
            const QDateTime c = s.start > t ? s.start : t;
            if (!best.isValid() || c < best)
                best = c;
        }
    return best;
}

bool Timeline::hasRecordAt(const QDateTime &t) const
{
    for (int row = 0; row < rows_.size(); ++row)
        if (hasRecordAt(row, t))
            return true;
    return false;
}

bool Timeline::hasRecordAt(int row, const QDateTime &t) const
{
    return recordEndAt(row, t).isValid();
}

QDateTime Timeline::recordEndAt(int row, const QDateTime &t) const
{
    QDateTime end;
    if (row >= 0 && row < rows_.size())
        for (const auto &s : rows_[row].segs)
            if (s.start <= t && t < s.end && (!end.isValid() || end < s.end))
                end = s.end;
    return end;
}

void Timeline::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.fillRect(rect(), Theme::kPanel);
    const QRect tr = trackRect();
    const QDateTime dayStart(day_, QTime(0, 0));

    // Линейка: шаг подписей зависит от масштаба
    static const int steps[] = {60, 120, 300, 600, 900, 1800, 3600, 7200, 10800};
    int step = 10800;
    for (int s : steps)
        if (tr.width() / (span_ / s) >= 64) {
            step = s;
            break;
        }
    QFont f = font();
    f.setPointSizeF(8);
    p.setFont(f);
    p.fillRect(QRect(tr.left(), 0, tr.width(), kRulerH), QColor("#1f2226"));
    const int first = int(std::ceil(viewStart_ / step)) * step;
    for (int s = first; s <= viewStart_ + span_ + 0.5; s += step) {
        const int x = int(std::round(xOf(s)));
        p.setPen(QColor("#4a4f57"));
        p.drawLine(x, kRulerH - 7, x, height());
        p.setPen(Theme::kTextDim);
        const QString lab = QTime(0, 0).addSecs(s % 86400).toString(step < 3600 ? "HH:mm" : "HH:00");
        p.drawText(QRect(x - 30, 2, 60, kRulerH - 8), Qt::AlignCenter, s >= 86400 ? "24:00" : lab);
    }
    // мелкие деления
    const int minor = std::max(60, step / 4);
    p.setPen(QColor("#3a3e45"));
    for (int s = int(std::ceil(viewStart_ / minor)) * minor; s <= viewStart_ + span_; s += minor) {
        const int x = int(std::round(xOf(s)));
        p.drawLine(x, kRulerH - 4, x, kRulerH - 1);
    }

    // Строки каналов
    for (int i = 0; i < rows_.size(); ++i) {
        const int y = kRulerH + 3 + i * kRowH;
        const QRect lr(6, y, kLabelW - 12, kRowH - 2);
        p.setPen(Theme::kText);
        p.drawText(lr, Qt::AlignVCenter | Qt::AlignLeft, p.fontMetrics().elidedText(rows_[i].label, Qt::ElideRight, lr.width()));
        const QRect row(tr.left(), y + 2, tr.width(), kRowH - 5);
        p.fillRect(row, QColor("#2f3338"));
        for (bool events : {false, true}) {
            for (const auto &s : rows_[i].segs) {
                if (events != (s.kind != RecordSegment::Continuous))
                    continue;
                const double a = dayStart.secsTo(s.start), b = dayStart.secsTo(s.end);
                if (b < viewStart_ || a > viewStart_ + span_)
                    continue;
                const double x0 = std::max<double>(tr.left(), xOf(a)), x1 = std::min<double>(tr.right(), xOf(b));
                p.fillRect(QRectF(x0, row.top(), std::max(1.0, x1 - x0), row.height()), kindColor(s.kind));
            }
        }
        // Локальные метки не участвуют в проверке наличия видео на регистраторе.
        for (const auto &m : rows_[i].marks) {
            if (m.second<=viewStart_) continue;
            if (m.first>=viewStart_+span_) break;
            const int x = qRound(xOf(m.first));
            p.fillRect(QRect(x,y+9,std::max(3,qRound(xOf(m.second))-x),5).intersected(tr), QColor("#38ddff"));
        }
        if (!rows_[i].status.isEmpty()) {
            p.setPen(rows_[i].segs.isEmpty() ? Theme::kTextDim : Theme::kText); // поверх отрезков — ярче
            p.drawText(row.adjusted(8, -2, 0, 2), Qt::AlignVCenter | Qt::AlignLeft, rows_[i].status);
        }
    }

    // Выделенный фрагмент («ножницы»)
    if (selA_ >= 0) {
        const double a = selA_;
        const double b = selB_ >= 0 ? selB_ : (selectMode_ && hoverX_ >= tr.left() ? secAt(hoverX_) : selA_);
        const double x0 = std::max<double>(tr.left(), xOf(std::min(a, b)));
        const double x1 = std::min<double>(tr.right(), xOf(std::max(a, b)));
        if (x1 > x0)
            p.fillRect(QRectF(x0, kRulerH, x1 - x0, height() - kRulerH), QColor(33, 150, 243, 70));
        p.setPen(QPen(QColor("#ffb300"), 2));
        for (double s : {a, selB_}) {
            if (s < 0)
                continue;
            const double x = xOf(s);
            if (x < tr.left() || x > tr.right())
                continue;
            p.drawLine(QPointF(x, kRulerH - 2), QPointF(x, height()));
            QPainterPath tri; // флажок на линейке
            tri.moveTo(x, kRulerH - 2);
            tri.lineTo(x - 5, kRulerH - 9);
            tri.lineTo(x + 5, kRulerH - 9);
            tri.closeSubpath();
            p.fillPath(tri, QColor("#ffb300"));
        }
        if (selB_ >= 0) {
            const QString len = QTime(0, 0).addSecs(int(std::abs(selB_ - selA_))).toString("HH:mm:ss");
            const int w = p.fontMetrics().horizontalAdvance(len) + 10;
            const QRectF box((x0 + x1) / 2 - w / 2.0, height() - 16, w, 14);
            if (x1 - x0 > w + 4) {
                p.setPen(Qt::NoPen);
                p.setBrush(QColor(0, 0, 0, 150));
                p.drawRoundedRect(box, 3, 3);
                p.setPen(QColor("#ffcf66"));
                p.drawText(box, Qt::AlignCenter, len);
            }
        }
    }

    // Наведение
    if (hoverX_ >= tr.left() && hoverX_ <= tr.right()) {
        p.setPen(QPen(QColor(255, 255, 255, 70), 1));
        p.drawLine(hoverX_, kRulerH, hoverX_, height());
    }
    // Курсор воспроизведения
    if (cursor_.isValid() && cursor_.date() == day_) {
        const double s = QTime(0, 0).secsTo(cursor_.time());
        if (s >= viewStart_ && s <= viewStart_ + span_) {
            const int x = int(std::round(xOf(s)));
            p.setPen(QPen(Theme::kAccent, 2));
            p.drawLine(x, 0, x, height());
            const QString t = cursor_.toString("HH:mm:ss");
            const int w = p.fontMetrics().horizontalAdvance(t) + 10;
            const QRect box(std::clamp(x - w / 2, tr.left(), tr.right() - w), 2, w, kRulerH - 8);
            p.setPen(Qt::NoPen);
            p.setBrush(Theme::kAccent);
            p.drawRoundedRect(box, 3, 3);
            p.setPen(Qt::white);
            p.drawText(box, Qt::AlignCenter, t);
        }
    }
}

void Timeline::mousePressEvent(QMouseEvent *e)
{
    if (e->button() != Qt::LeftButton)
        return;
    const QRect tr = trackRect();
    if (selectMode_ && e->pos().x() >= tr.left() && e->pos().x() <= tr.right()) {
        const double s = std::clamp(secAt(e->pos().x()), 0.0, 86399.0);
        if (selA_ < 0 || selB_ >= 0) { // первая точка (или начинаем заново)
            selA_ = s;
            selB_ = -1;
            selDragging_ = true;
        } else { // вторая точка
            selB_ = s;
            selDragging_ = false;
            if (std::abs(selB_ - selA_) < 1)
                selB_ = selA_ + 1;
            emit selectionFinished(selectionFrom(), selectionTo());
        }
        pressPos_ = e->pos();
        update();
        return;
    }
    pressPos_ = e->pos();
    pressViewStart_ = viewStart_;
    dragging_ = false;
}

void Timeline::mouseMoveEvent(QMouseEvent *e)
{
    hoverX_ = e->pos().x();
    const QRect tr = trackRect();
    if (selectMode_) {
        if (hoverX_ >= tr.left() && hoverX_ <= tr.right()) {
            const int s = int(std::clamp(secAt(hoverX_), 0.0, 86399.0));
            QToolTip::showText(e->globalPos(),
                               (selA_ < 0 || selB_ >= 0 ? Timeline::tr("Начало: %1") : Timeline::tr("Конец: %1"))
                                   .arg(QTime(0, 0).addSecs(s).toString("HH:mm:ss")),
                               this);
        }
        update();
        return;
    }
    if (e->buttons() & Qt::LeftButton) {
        if (std::abs(e->pos().x() - pressPos_.x()) > 4)
            dragging_ = true;
        if (dragging_) {
            viewStart_ = pressViewStart_ - double(e->pos().x() - pressPos_.x()) / std::max(1, tr.width()) * span_;
            clampView();
        }
    }
    if (hoverX_ >= tr.left() && hoverX_ <= tr.right()) {
        const int s = int(std::clamp(secAt(hoverX_), 0.0, 86399.0));
        const auto mark = markAt(e->pos());
        const auto time = [](int v){return v==86400 ? QStringLiteral("24:00:00") : QTime(0,0).addSecs(v).toString("HH:mm:ss");};
        QToolTip::showText(e->globalPos(), mark.second ? Timeline::tr("Локальная метка движения · %1 – %2").arg(time(mark.first),time(mark.second)) : time(s), this);
    }
    update();
}

void Timeline::mouseReleaseEvent(QMouseEvent *e)
{
    if (e->button() != Qt::LeftButton)
        return;
    if (selectMode_) {
        // Протянули мышью — фрагмент готов сразу
        if (selDragging_ && selA_ >= 0 && selB_ < 0 && std::abs(e->pos().x() - pressPos_.x()) > 6) {
            selB_ = std::clamp(secAt(e->pos().x()), 0.0, 86399.0);
            selDragging_ = false;
            emit selectionFinished(selectionFrom(), selectionTo());
            update();
        }
        selDragging_ = false;
        return;
    }
    const QRect tr = trackRect();
    if (!dragging_ && e->pos().x() >= tr.left() && e->pos().x() <= tr.right()) {
        const int s = int(std::clamp(secAt(e->pos().x()), 0.0, 86399.0));
        const auto mark = markAt(e->pos());
        emit seekRequested(QDateTime(day_, QTime(0, 0).addSecs(mark.second ? mark.first : s)));
    }
    dragging_ = false;
}

void Timeline::wheelEvent(QWheelEvent *e)
{
    const int x = int(e->position().x());
    const double anchor = secAt(std::max(trackRect().left(), x));
    const double factor = e->angleDelta().y() > 0 ? 0.7 : 1.0 / 0.7;
    const double newSpan = std::clamp(span_ * factor, 300.0, 86400.0);
    const double rel = (anchor - viewStart_) / span_;
    span_ = newSpan;
    viewStart_ = anchor - rel * span_;
    clampView();
    update();
}

void Timeline::leaveEvent(QEvent *)
{
    hoverX_ = -1;
    update();
}
