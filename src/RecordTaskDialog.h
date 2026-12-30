#pragma once
#include "Model.h"

#include <QDialog>

class DeviceStore;
class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QTimeEdit;
class QToolButton;
class QTreeWidget;

// Задание записи (служба записи): камеры, дни, часы, режим (постоянно / по движению), поток, сжатие,
// длина файла, срок хранения.
class RecordTaskDialog : public QDialog {
    Q_OBJECT
public:
    RecordTaskDialog(DeviceStore *store, const RecordTask &task, QWidget *parent = nullptr);
    RecordTask task() const { return task_; }
    void accept() override;

    // Для таблицы заданий
    static QString daysText(int days);
    static QString timeText(const RecordTask &t);
    static QString qualityText(int q);
    static QString keepText(int days);
    static QString modeText(const RecordTask &t);

private:
    void updateEstimate();

    DeviceStore *store_;
    RecordTask task_;
    QLineEdit *name_;
    QTreeWidget *cams_;
    QComboBox *stream_;
    QToolButton *days_[7];
    QCheckBox *allDay_;
    QTimeEdit *from_;
    QTimeEdit *to_;
    QComboBox *quality_;
    QLabel *estimate_;
    QComboBox *segment_;
    QComboBox *keep_;
    QComboBox *mode_ = nullptr;
    class QSpinBox *pre_ = nullptr;
    class QSpinBox *post_ = nullptr;
    class QSlider *sens_ = nullptr;
    QWidget *motionBox_ = nullptr;
    void updateMode();
};
