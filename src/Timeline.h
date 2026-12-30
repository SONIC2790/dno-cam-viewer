#pragma once
#include "Archive.h"
#include "MotionMarks.h"

#include <QWidget>

// Шкала времени суток: строки каналов с отрезками записей, курсор воспроизведения.
// Колесо — масштаб, перетаскивание — сдвиг, щелчок — перейти к моменту.
class Timeline : public QWidget {
    Q_OBJECT
public:
    explicit Timeline(QWidget *parent = nullptr);

    void setDay(const QDate &day);
    QDate day() const { return day_; }
    void setRows(const QStringList &labels);                     // названия каналов
    QVector<RecordSegment> segments(int row) const { return rows_.value(row).segs; }
    void setMotionMarks(int row, const MotionMarks::List &marks);
    void setSegments(int row, const QVector<RecordSegment> &s);  // записи канала
    void setRowStatus(int row, const QString &text);             // «поиск…», ошибка
    void setCursorTime(const QDateTime &t);
    QDateTime cursorTime() const { return cursor_; }
    void zoomTo(int spanSecs);                                   // 86400, 3600 …, вокруг курсора
    int span() const { return int(span_); }
    // Ближайшая запись в любой строке начиная с t (для перехода к следующей записи)
    QDateTime nextRecord(const QDateTime &t) const;
    bool hasRecordAt(const QDateTime &t) const;
    QDateTime recordEndAt(int row, const QDateTime &t) const;
    bool hasRecordAt(int row, const QDateTime &t) const;

    QSize sizeHint() const override;

    // «Ножницы»: два щелчка (или протяжка) отмечают начало и конец фрагмента
    void setSelectMode(bool on);
    bool selectMode() const { return selectMode_; }
    bool hasSelection() const { return selA_ >= 0 && selB_ >= 0; }
    QDateTime selectionFrom() const;
    QDateTime selectionTo() const;
    void clearSelection();

signals:
    void seekRequested(const QDateTime &t);
    void selectionFinished(const QDateTime &from, const QDateTime &to);

protected:
    void paintEvent(QPaintEvent *e) override;
    void mousePressEvent(QMouseEvent *e) override;
    void mouseMoveEvent(QMouseEvent *e) override;
    void mouseReleaseEvent(QMouseEvent *e) override;
    void wheelEvent(QWheelEvent *e) override;
    void leaveEvent(QEvent *e) override;

private:
    struct Row {
        QString label;
        QString status;
        QVector<RecordSegment> segs;
        MotionMarks::List marks;
    };
    QPair<int,int> markAt(QPoint pos) const;
    QRect trackRect() const;
    double xOf(double secOfDay) const;
    double secAt(int x) const;
    void clampView();

    QDate day_;
    QVector<Row> rows_;
    QDateTime cursor_;
    double viewStart_ = 0;  // секунд от начала суток
    double span_ = 86400;   // ширина окна, секунд
    QPoint pressPos_;
    double pressViewStart_ = 0;
    bool dragging_ = false;
    int hoverX_ = -1;
    bool selectMode_ = false;
    double selA_ = -1, selB_ = -1; // секунды от начала суток
    bool selDragging_ = false;
};
