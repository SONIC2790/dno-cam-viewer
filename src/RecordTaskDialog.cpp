#include "RecordTaskDialog.h"

#include <QFormLayout>
#include <QSlider>
#include <QSpinBox>
#include <QTimer>
#include "DeviceStore.h"
#include "Export.h"
#include "Theme.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QSet>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QTime>
#include <QTimeEdit>
#include <QToolButton>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <algorithm>

namespace {

const char *const kDayShort[7] = {QT_TRANSLATE_NOOP("RecordTaskDialog", "Пн"), QT_TRANSLATE_NOOP("RecordTaskDialog", "Вт"),
                                  QT_TRANSLATE_NOOP("RecordTaskDialog", "Ср"), QT_TRANSLATE_NOOP("RecordTaskDialog", "Чт"),
                                  QT_TRANSLATE_NOOP("RecordTaskDialog", "Пт"), QT_TRANSLATE_NOOP("RecordTaskDialog", "Сб"),
                                  QT_TRANSLATE_NOOP("RecordTaskDialog", "Вс")};

bool fullDay(const RecordTask &t) { return t.fromMin == t.toMin || (t.fromMin == 0 && t.toMin >= 24 * 60); }

// Примерный объём записи одной камеры за час, ГБ (для подсказки, у разных камер сильно отличается)
double gbPerHour(int quality, bool mainStream)
{
    switch (quality) {
    case 1: return mainStream ? 1.4 : 0.35;  // H.264 исходного разрешения, 1,5–6 Мбит/с
    case 2: return mainStream ? 0.38 : 0.27; // до 720p, ~0,8 Мбит/с
    case 3: return 0.17;                     // до 480p, ~0,35 Мбит/с
    default: return mainStream ? 1.8 : 0.2;  // как с камеры: 2–8 Мбит/с основной, 0,2–1 доп.
    }
}

QString gbText(double gb)
{
    return gb >= 1000 ? QObject::tr("%1 ТБ").arg(gb / 1000.0, 0, 'f', 1)
                      : gb >= 10 ? QObject::tr("%1 ГБ").arg(qRound(gb)) : QObject::tr("%1 ГБ").arg(gb, 0, 'f', 1);
}

} // namespace

QString RecordTaskDialog::daysText(int days)
{
    if ((days & 0x7f) == 0x7f)
        return tr("ежедневно");
    if ((days & 0x7f) == 0x1f)
        return tr("будни");
    if ((days & 0x7f) == 0x60)
        return tr("выходные");
    QStringList out;
    for (int i = 0; i < 7; ++i)
        if (days & (1 << i))
            out << tr(kDayShort[i]);
    return out.isEmpty() ? tr("нет дней") : out.join(", ");
}

QString RecordTaskDialog::timeText(const RecordTask &t)
{
    if (fullDay(t))
        return tr("круглосуточно");
    auto hm = [](int m) { return QTime(0, 0).addSecs(m * 60).toString("HH:mm"); };
    return QString("%1 – %2").arg(hm(t.fromMin), t.toMin >= 24 * 60 ? QString("24:00") : hm(t.toMin));
}

QString RecordTaskDialog::qualityText(int q)
{
    switch (q) {
    case 1: return tr("Хорошее сжатие");
    case 2: return tr("Сильное сжатие");
    case 3: return tr("Максимальное сжатие");
    default: return tr("Как с камеры");
    }
}

QString RecordTaskDialog::modeText(const RecordTask &t)
{
    switch (t.mode) {
    case RecordTask::CameraMotion: return tr("По движению (камера)");
    case RecordTask::Analysis: return tr("По движению (детектор)");
    case RecordTask::AnyMotion: return tr("По движению (камера + детектор)");
    default: return tr("Постоянно");
    }
}

QString RecordTaskDialog::keepText(int days)
{
    return days <= 0 ? tr("не удалять") : tr("%1 дн.").arg(days);
}

RecordTaskDialog::RecordTaskDialog(DeviceStore *store, const RecordTask &task, QWidget *parent)
    : QDialog(parent), store_(store), task_(task)
{
    setWindowTitle(task.name.isEmpty() ? tr("Новое задание записи") : tr("Задание записи — %1").arg(task.name));
    setWindowFlags(windowFlags() & ~Qt::WindowContextHelpButtonHint);
    resize(820, 640);

    auto *root = new QHBoxLayout(this);

    // ---- Слева: камеры ----
    auto *left = new QVBoxLayout;
    auto *camsTitle = new QLabel(tr("Камеры"));
    camsTitle->setObjectName("SectionTitle");
    left->addWidget(camsTitle);
    cams_ = new QTreeWidget;
    cams_->setHeaderHidden(true);
    cams_->setMinimumWidth(300);
    QSet<QString> checked;
    for (const auto &c : task.cameras)
        checked.insert(c);
    for (const auto &d : store_->devices()) {
        auto *dev = new QTreeWidgetItem(cams_, {d.name.isEmpty() ? d.host : d.name});
        dev->setIcon(0, Theme::icon(d.channels > 1 ? "dvr" : "camera"));
        dev->setFlags(dev->flags() | Qt::ItemIsUserCheckable | Qt::ItemIsAutoTristate);
        for (int i = 0; i < d.channels; ++i) {
            const int ch = d.firstChannel + i;
            const QString id = channelId(d.id, ch);
            auto *it = new QTreeWidgetItem(dev, {channelName(d, ch)});
            it->setData(0, Qt::UserRole, id);
            it->setFlags(it->flags() | Qt::ItemIsUserCheckable);
            it->setCheckState(0, checked.contains(id) ? Qt::Checked : Qt::Unchecked);
        }
        if (d.channels == 0)
            dev->setCheckState(0, Qt::Unchecked);
        dev->setExpanded(d.channels <= 16 && dev->checkState(0) != Qt::Unchecked);
    }
    connect(cams_, &QTreeWidget::itemChanged, this, [this] { updateEstimate(); });
    left->addWidget(cams_, 1);
    auto *selRow = new QHBoxLayout;
    auto *all = new QPushButton(tr("Все"));
    auto *none = new QPushButton(tr("Снять все"));
    selRow->addWidget(all);
    selRow->addWidget(none);
    selRow->addStretch();
    left->addLayout(selRow);
    auto setAll = [this](Qt::CheckState s) {
        for (int i = 0; i < cams_->topLevelItemCount(); ++i)
            cams_->topLevelItem(i)->setCheckState(0, s);
    };
    connect(all, &QPushButton::clicked, this, [setAll] { setAll(Qt::Checked); });
    connect(none, &QPushButton::clicked, this, [setAll] { setAll(Qt::Unchecked); });
    root->addLayout(left, 1);

    // ---- Справа: расписание и параметры ----
    auto *right = new QVBoxLayout;
    auto *f = new QFormLayout;
    f->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
    f->setVerticalSpacing(10);

    name_ = new QLineEdit(task.name);
    name_->setPlaceholderText(tr("Например: «Ночная запись»"));
    f->addRow(tr("Название:"), name_);

    // Дни недели
    auto *daysRow = new QHBoxLayout;
    daysRow->setSpacing(4);
    for (int i = 0; i < 7; ++i) {
        days_[i] = new QToolButton;
        days_[i]->setText(tr(kDayShort[i]));
        days_[i]->setCheckable(true);
        days_[i]->setChecked(task.days & (1 << i));
        days_[i]->setFixedSize(38, 28);
        connect(days_[i], &QToolButton::toggled, this, [this] { updateEstimate(); });
        daysRow->addWidget(days_[i]);
    }
    daysRow->addSpacing(8);
    auto quick = [this, daysRow](const QString &text, int mask) {
        auto *b = new QToolButton;
        b->setText(text);
        b->setAutoRaise(true);
        connect(b, &QToolButton::clicked, this, [this, mask] {
            for (int i = 0; i < 7; ++i)
                days_[i]->setChecked(mask & (1 << i));
        });
        daysRow->addWidget(b);
    };
    quick(tr("все"), 0x7f);
    quick(tr("будни"), 0x1f);
    quick(tr("выходные"), 0x60);
    daysRow->addStretch();
    f->addRow(tr("Дни:"), daysRow);

    // Время
    allDay_ = new QCheckBox(tr("Круглосуточно"));
    allDay_->setChecked(fullDay(task));
    from_ = new QTimeEdit(QTime(0, 0).addSecs(task.fromMin * 60));
    to_ = new QTimeEdit(task.toMin >= 24 * 60 ? QTime(23, 59) : QTime(0, 0).addSecs(task.toMin * 60));
    from_->setDisplayFormat("HH:mm");
    to_->setDisplayFormat("HH:mm");
    if (fullDay(task)) {
        from_->setTime(QTime(8, 0));
        to_->setTime(QTime(20, 0));
    }
    auto *timeRow = new QHBoxLayout;
    timeRow->addWidget(allDay_);
    timeRow->addSpacing(12);
    timeRow->addWidget(new QLabel(tr("с")));
    timeRow->addWidget(from_);
    timeRow->addWidget(new QLabel(tr("до")));
    timeRow->addWidget(to_);
    timeRow->addStretch();
    f->addRow(tr("Время:"), timeRow);
    auto syncTime = [this] {
        from_->setEnabled(!allDay_->isChecked());
        to_->setEnabled(!allDay_->isChecked());
        updateEstimate();
    };
    connect(allDay_, &QCheckBox::toggled, this, syncTime);
    connect(from_, &QTimeEdit::timeChanged, this, [this] { updateEstimate(); });
    connect(to_, &QTimeEdit::timeChanged, this, [this] { updateEstimate(); });
    auto *timeHint = new QLabel(tr("Если «до» меньше «с» — запись идёт через полночь (например, 20:00 – 08:00)."));
    timeHint->setObjectName("Hint");
    timeHint->setWordWrap(true);
    f->addRow(QString(), timeHint);

    mode_ = new QComboBox;
    mode_->addItem(tr("Постоянно (всё время в окне расписания)"), int(RecordTask::Continuous));
    mode_->addItem(tr("По движению — события камеры / регистратора"), int(RecordTask::CameraMotion));
    mode_->addItem(tr("По движению — детектор программы"), int(RecordTask::Analysis));
    mode_->addItem(tr("По движению — камера или детектор"), int(RecordTask::AnyMotion));
    mode_->setCurrentIndex(std::max(0, mode_->findData(task.mode)));
    f->addRow(tr("Режим:"), mode_);

    motionBox_ = new QWidget;
    auto *mf = new QFormLayout(motionBox_);
    mf->setContentsMargins(0, 0, 0, 0);
    pre_ = new QSpinBox;
    pre_->setRange(0, 30);
    pre_->setSuffix(tr(" с"));
    pre_->setValue(task.preSec);
    pre_->setToolTip(tr("Сколько секунд до события сохранить (служба держит их в памяти)"));
    post_ = new QSpinBox;
    post_->setRange(1, 600);
    post_->setSuffix(tr(" с"));
    post_->setValue(task.postSec);
    post_->setToolTip(tr("Сколько писать после окончания движения"));
    auto *pp = new QHBoxLayout;
    pp->setContentsMargins(0, 0, 0, 0);
    pp->addWidget(new QLabel(tr("до события")));
    pp->addWidget(pre_);
    pp->addSpacing(12);
    pp->addWidget(new QLabel(tr("после")));
    pp->addWidget(post_);
    pp->addStretch();
    mf->addRow(tr("Запись:"), pp);
    sens_ = new QSlider(Qt::Horizontal);
    sens_->setRange(1, 10);
    sens_->setValue(task.sensitivity);
    sens_->setToolTip(tr("Детектор программы: 1 — только крупное движение, 10 — самое мелкое"));
    mf->addRow(tr("Чувствительность:"), sens_);
    auto *mh = new QLabel(tr("События камеры: Dahua/RVi, Hikvision — свой поток событий; остальные — ONVIF. "
                             "Детектор программы сравнивает кадры дополнительного потока (нагрузка на процессор — "
                             "небольшая, но на каждую камеру)."));
    mh->setObjectName("Hint");
    mh->setWordWrap(true);
    mf->addRow(QString(), mh);
    f->addRow(QString(), motionBox_);
    connect(mode_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this] { updateMode(); });

    stream_ = new QComboBox;
    stream_->addItem(tr("Основной (лучшее качество)"), true);
    stream_->addItem(tr("Дополнительный (меньше места, низкое разрешение)"), false);
    stream_->setCurrentIndex(task.mainStream ? 0 : 1);
    connect(stream_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this] { updateEstimate(); });
    f->addRow(tr("Поток:"), stream_);

    quality_ = new QComboBox;
    quality_->addItem(tr("Как с камеры — без перекодирования (почти не нагружает ПК)"), 0);
    quality_->addItem(tr("Хорошее сжатие — H.264, исходное разрешение"), 1);
    quality_->addItem(tr("Сильное сжатие — H.264, до 720p"), 2);
    quality_->addItem(tr("Максимальное сжатие — H.264, до 480p"), 3);
    quality_->setCurrentIndex(std::clamp(task.quality, 0, 3));
    connect(quality_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this] { updateEstimate(); });
    f->addRow(tr("Сжатие:"), quality_);

    segment_ = new QComboBox;
    for (int m : {10, 15, 30, 60})
        segment_->addItem(tr("%1 мин").arg(m), m);
    segment_->setCurrentIndex(std::max(0, segment_->findData(task.segmentMin)));
    if (segment_->findData(task.segmentMin) < 0)
        segment_->setCurrentIndex(segment_->findData(30));
    f->addRow(tr("Длина файла:"), segment_);

    keep_ = new QComboBox;
    keep_->addItem(tr("Не удалять"), 0);
    for (int d : {1, 3, 7, 14, 30, 60, 90})
        keep_->addItem(tr("%1 дн.").arg(d), d);
    const int ki = keep_->findData(task.keepDays);
    if (ki >= 0) {
        keep_->setCurrentIndex(ki);
    } else {
        keep_->addItem(tr("%1 дн.").arg(task.keepDays), task.keepDays);
        keep_->setCurrentIndex(keep_->count() - 1);
    }
    connect(keep_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this] { updateEstimate(); });
    f->addRow(tr("Хранить:"), keep_);
    right->addLayout(f);

    estimate_ = new QLabel;
    estimate_->setObjectName("Hint");
    estimate_->setWordWrap(true);
    estimate_->setTextFormat(Qt::PlainText);
    right->addWidget(estimate_);
    auto *where = new QLabel(tr("Пишет служба записи — и когда программа закрыта. Файлы — на дисках пула (Настройки → "
                                "«Сервер записи»). Место заканчивается — удаляются самые старые записи; срок хранения "
                                "удаляет записи старше него раньше."));
    where->setObjectName("Hint");
    where->setWordWrap(true);
    right->addWidget(where);
    right->addStretch();
    QTimer::singleShot(0, this, [this] { updateMode(); });

    auto *bb = new QDialogButtonBox;
    bb->addButton(tr("Сохранить"), QDialogButtonBox::AcceptRole);
    bb->addButton(tr("Отмена"), QDialogButtonBox::RejectRole);
    connect(bb, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(bb, &QDialogButtonBox::rejected, this, &QDialog::reject);
    right->addWidget(bb);
    root->addLayout(right, 1);

    syncTime();
}

void RecordTaskDialog::updateEstimate()
{
    int cams = 0;
    for (int i = 0; i < cams_->topLevelItemCount(); ++i) {
        auto *dev = cams_->topLevelItem(i);
        for (int j = 0; j < dev->childCount(); ++j)
            cams += dev->child(j)->checkState(0) == Qt::Checked ? 1 : 0;
    }
    int days = 0;
    for (auto *b : days_)
        days += b->isChecked() ? 1 : 0;
    double hours = 24;
    if (!allDay_->isChecked()) {
        int a = from_->time().hour() * 60 + from_->time().minute();
        int b = to_->time().hour() * 60 + to_->time().minute();
        int len = b > a ? b - a : b < a ? 24 * 60 - a + b : 24 * 60;
        hours = len / 60.0;
    }
    const int q = quality_->currentData().toInt();
    const bool main = stream_->currentData().toBool();
    const double perDay = gbPerHour(q, main) * hours * cams;
    QString text = tr("Выбрано камер: %1. Примерно %2 в сутки записи").arg(cams).arg(gbText(perDay));
    const int keep = keep_->currentData().toInt();
    if (keep > 0)
        text += tr(", за %1 дн. хранения — до %2").arg(keep).arg(gbText(perDay * keep * days / 7.0));
    text += tr(" (оценка: зависит от камер и сцены).");
    if (mode_ && mode_->currentData().toInt() != RecordTask::Continuous)
        text += QChar('\n') + tr("Это при постоянной записи; по движению — меньше, в зависимости от того, как часто в кадре движение.");
    if (q > 0)
        text += "\n" + tr("Сжатие перекодирует видео и нагружает ПК: без видеокарты — примерно одно ядро процессора "
                          "на камеру 1080p. Кодеры: %1.")
                           .arg(ExportJob::encoderSummary().isEmpty() ? tr("не найдены") : ExportJob::encoderSummary());
    estimate_->setText(text);
}

void RecordTaskDialog::updateMode()
{
    const int m = mode_->currentData().toInt();
    motionBox_->setVisible(m != RecordTask::Continuous);
    sens_->setEnabled(m == RecordTask::Analysis || m == RecordTask::AnyMotion);
    // по движению пишется без перекодирования (буфер предзаписи хранит пакеты камеры как есть)
    if (m != RecordTask::Continuous)
        quality_->setCurrentIndex(0);
    quality_->setEnabled(m == RecordTask::Continuous);
    updateEstimate();
}

void RecordTaskDialog::accept()
{
    QVector<QString> cams;
    for (int i = 0; i < cams_->topLevelItemCount(); ++i) {
        auto *dev = cams_->topLevelItem(i);
        for (int j = 0; j < dev->childCount(); ++j)
            if (dev->child(j)->checkState(0) == Qt::Checked)
                cams.push_back(dev->child(j)->data(0, Qt::UserRole).toString());
    }
    int days = 0;
    for (int i = 0; i < 7; ++i)
        if (days_[i]->isChecked())
            days |= 1 << i;
    if (cams.isEmpty()) {
        QMessageBox::warning(this, windowTitle(), tr("Отметьте хотя бы одну камеру."));
        return;
    }
    if (!days) {
        QMessageBox::warning(this, windowTitle(), tr("Выберите хотя бы один день недели."));
        return;
    }
    task_.name = name_->text().trimmed();
    if (task_.name.isEmpty())
        task_.name = tr("Запись %1").arg(timeText(task_));
    task_.cameras = cams;
    task_.days = days;
    if (allDay_->isChecked()) {
        task_.fromMin = 0;
        task_.toMin = 24 * 60;
    } else {
        task_.fromMin = from_->time().hour() * 60 + from_->time().minute();
        task_.toMin = to_->time().hour() * 60 + to_->time().minute();
        if (task_.fromMin == task_.toMin) {
            QMessageBox::warning(this, windowTitle(), tr("Время начала и конца совпадает. Для записи весь день отметьте «Круглосуточно»."));
            return;
        }
    }
    if (name_->text().trimmed().isEmpty())
        task_.name = tr("Запись %1").arg(timeText(task_));
    task_.mainStream = stream_->currentData().toBool();
    task_.quality = quality_->currentData().toInt();
    task_.segmentMin = segment_->currentData().toInt();
    task_.keepDays = keep_->currentData().toInt();
    task_.mode = mode_->currentData().toInt();
    task_.preSec = pre_->value();
    task_.postSec = post_->value();
    task_.sensitivity = sens_->value();
    QDialog::accept();
}
