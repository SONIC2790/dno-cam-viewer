#include "DevicePropertiesDialog.h"
#include "DeviceStore.h"
#include "StreamDecoder.h"
#include "Theme.h"

#include <QApplication>
#include <QClipboard>
#include <QDateTime>
#include <QHBoxLayout>
#include <QHash>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QRegularExpression>
#include <QPushButton>
#include <QTabWidget>
#include <QTableWidget>
#include <QThreadPool>
#include <QVBoxLayout>

#include <memory>

namespace {

constexpr int ChannelRole = Qt::UserRole + 1;
constexpr int ApiRole = Qt::UserRole + 2; // формат потока по данным устройства
enum ChCol { CNum, CLocal, CDevice, CSource, CState, CMain, CSub, CCount };
enum DiskCol { DNum, DName, DType, DTotal, DFree, DState, DExtra, DCount };

QHash<QString, QPointer<DevicePropertiesDialog>> &openDialogs()
{
    static QHash<QString, QPointer<DevicePropertiesDialog>> h;
    return h;
}

// Пул для проверки потоков по RTSP: не больше 4 подключений сразу; не удаляется (не ждём потоки при выходе)
QThreadPool *rtspPool()
{
    static QThreadPool *p = [] {
        auto *x = new QThreadPool;
        x->setMaxThreadCount(4);
        return x;
    }();
    return p;
}

QTableWidget *makeTable(const QStringList &headers)
{
    auto *t = new QTableWidget(0, headers.size());
    t->setHorizontalHeaderLabels(headers);
    t->verticalHeader()->setVisible(false);
    t->verticalHeader()->setDefaultSectionSize(26);
    t->setSelectionBehavior(QAbstractItemView::SelectRows);
    t->setEditTriggers(QAbstractItemView::NoEditTriggers);
    t->setAlternatingRowColors(true);
    t->setShowGrid(false);
    t->setWordWrap(false);
    t->horizontalHeader()->setHighlightSections(false);
    t->horizontalHeader()->setStretchLastSection(true);
    return t;
}

QTableWidgetItem *cell(const QString &text)
{
    auto *it = new QTableWidgetItem(text);
    it->setToolTip(text);
    it->setFlags(it->flags() & ~Qt::ItemIsEditable);
    return it;
}

// Таблица «Параметр — Значение» с заголовками разделов
void addSection(QTableWidget *t, const QString &title)
{
    const int r = t->rowCount();
    t->insertRow(r);
    auto *it = cell(title);
    QFont f = it->font();
    f.setBold(true);
    it->setFont(f);
    it->setForeground(Theme::kAccent);
    t->setItem(r, 0, it);
    t->setSpan(r, 0, 1, 2);
}

void addRow(QTableWidget *t, const QString &key, const QString &value, const QColor &color = QColor())
{
    const int r = t->rowCount();
    t->insertRow(r);
    auto *k = cell(key);
    k->setForeground(Theme::kTextDim);
    t->setItem(r, 0, k);
    auto *v = cell(value);
    if (color.isValid())
        v->setForeground(color);
    t->setItem(r, 1, v);
}

void addRows(QTableWidget *t, const QString &title, const KeyValues &kv)
{
    if (kv.isEmpty())
        return;
    addSection(t, title);
    for (const auto &p : kv)
        addRow(t, p.first, p.second);
}

} // namespace

// =================== Статические помощники ===================

void DevicePropertiesDialog::showFor(DeviceStore *store, const QString &deviceId, bool canEdit, QWidget *parent)
{
    auto &h = openDialogs();
    if (DevicePropertiesDialog *d = h.value(deviceId)) {
        d->showNormal();
        d->raise();
        d->activateWindow();
        return;
    }
    auto *d = new DevicePropertiesDialog(store, deviceId, canEdit, parent);
    h.insert(deviceId, d);
    d->show();
}

void DevicePropertiesDialog::renameChannel(DeviceStore *store, const QString &camId, QWidget *parent)
{
    QString devId;
    int ch = 0;
    if (!parseChannelId(camId, &devId, &ch))
        return;
    const DeviceInfo *d = store->device(devId);
    if (!d)
        return;
    const QString onDevice = d->channelNames.value(ch);
    bool ok = false;
    const QString name = QInputDialog::getText(
        parent, tr("Имя канала %1").arg(ch),
        tr("Своё имя канала «%1», канал %2.\n"
           "Хранится только на этом компьютере — на регистраторе имя не меняется.\n"
           "Имя на регистраторе: %3\n"
           "Пустое поле — снова показывать имя с регистратора.")
            .arg(d->name)
            .arg(ch)
            .arg(onDevice.isEmpty() ? tr("(не задано)") : onDevice),
        QLineEdit::Normal, d->channelAliases.value(ch, onDevice), &ok);
    if (!ok)
        return;
    // Совпадает с именем на регистраторе — своё имя не нужно
    store->setChannelAlias(devId, ch, name.trimmed() == onDevice.trimmed() ? QString() : name);
}

// =================== Окно ===================

DevicePropertiesDialog::DevicePropertiesDialog(DeviceStore *store, const QString &deviceId, bool canEdit, QWidget *parent)
    : QDialog(parent), store_(store), id_(deviceId), canEdit_(canEdit)
{
    setAttribute(Qt::WA_DeleteOnClose);
    setWindowFlag(Qt::WindowMaximizeButtonHint);
    setWindowFlag(Qt::WindowContextHelpButtonHint, false);
    resize(1000, 640);

    title_ = new QLabel;
    QFont tf = title_->font();
    tf.setPointSizeF(tf.pointSizeF() * 1.35);
    tf.setBold(true);
    title_->setFont(tf);
    subtitle_ = new QLabel;
    subtitle_->setObjectName("Hint");
    subtitle_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    status_ = new QLabel;
    status_->setObjectName("Hint");
    banner_ = new QLabel;
    banner_->setWordWrap(true);
    banner_->setTextFormat(Qt::RichText);
    banner_->hide();

    general_ = makeTable({tr("Параметр"), tr("Значение")});
    general_->setColumnWidth(0, 240);
    network_ = makeTable({tr("Параметр"), tr("Значение")});
    network_->setColumnWidth(0, 240);
    channels_ = makeTable({tr("№"), tr("Имя (на этом ПК)"), tr("Имя на устройстве"), tr("Источник"), tr("Состояние"),
                           tr("Основной поток"), tr("Доп. поток")});
    const int cw[CCount] = {44, 170, 170, 170, 130, 290, 260};
    for (int i = 0; i < CCount; ++i)
        channels_->setColumnWidth(i, cw[i]);
    channels_->horizontalHeaderItem(CLocal)->setToolTip(
        canEdit_ ? tr("Двойной щелчок — своё имя канала. Хранится только на этом компьютере, на регистраторе не меняется.")
                 : tr("Своё имя канала (только на этом компьютере)"));
    if (canEdit_)
        channels_->setEditTriggers(QAbstractItemView::DoubleClicked | QAbstractItemView::EditKeyPressed);
    disks_ = makeTable({tr("№"), tr("Диск"), tr("Тип"), tr("Объём"), tr("Свободно"), tr("Состояние"), tr("Подробно")});
    const int dw[DCount] = {44, 170, 140, 100, 100, 220, 260};
    for (int i = 0; i < DCount; ++i)
        disks_->setColumnWidth(i, dw[i]);

    tabs_ = new QTabWidget;
    tabs_->addTab(general_, Theme::icon("info"), tr("Общие"));
    tabs_->addTab(channels_, Theme::icon("camera"), tr("Каналы"));
    tabs_->addTab(disks_, Theme::icon("nvr"), tr("Диски"));
    tabs_->addTab(network_, Theme::icon("web"), tr("Сеть и время"));

    refreshBtn_ = new QPushButton(Theme::icon("refresh"), tr("Обновить"));
    rtspBtn_ = new QPushButton(Theme::icon("stream"), tr("Проверить потоки (RTSP)"));
    rtspBtn_->setToolTip(tr("Подключиться к каждому каналу и узнать фактический кодек, разрешение и частоту кадров"));
    copyBtn_ = new QPushButton(tr("Копировать отчёт"));
    copyBtn_->setToolTip(tr("Все сведения текстом в буфер обмена (без паролей)"));
    auto *closeBtn = new QPushButton(tr("Закрыть"));

    auto *head = new QVBoxLayout;
    head->setSpacing(2);
    head->addWidget(title_);
    head->addWidget(subtitle_);
    auto *buttons = new QHBoxLayout;
    buttons->addWidget(refreshBtn_);
    buttons->addWidget(rtspBtn_);
    buttons->addWidget(copyBtn_);
    buttons->addWidget(status_, 1);
    buttons->addWidget(closeBtn);

    auto *lay = new QVBoxLayout(this);
    lay->addLayout(head);
    lay->addWidget(banner_);
    lay->addWidget(tabs_, 1);
    lay->addLayout(buttons);

    connect(closeBtn, &QPushButton::clicked, this, &QDialog::close);
    connect(refreshBtn_, &QPushButton::clicked, this, &DevicePropertiesDialog::refresh);
    connect(rtspBtn_, &QPushButton::clicked, this, &DevicePropertiesDialog::probeStreams);
    connect(copyBtn_, &QPushButton::clicked, this, [this] {
        QApplication::clipboard()->setText(reportText());
        status_->setText(tr("Отчёт скопирован в буфер обмена"));
    });
    connect(channels_, &QTableWidget::itemChanged, this, [this](QTableWidgetItem *it) {
        if (it->column() != CLocal || !canEdit_)
            return;
        const int ch = it->data(ChannelRole).toInt();
        const DeviceInfo *d = store_->device(id_);
        if (!d || ch <= 0)
            return;
        const QString onDevice = d->channelNames.value(ch).trimmed();
        const QString name = it->text().trimmed();
        store_->setChannelAlias(id_, ch, name == onDevice ? QString() : name);
    });
    connect(store_, &DeviceStore::devicesChanged, this, [this] {
        if (!store_->device(id_)) {
            close(); // устройство удалено
            return;
        }
        updateHeader();
    });
    // Имя канала изменили в дереве — обновить столбец (отложенно: правка могла прийти из самой таблицы)
    connect(store_, &DeviceStore::namesChanged, this, [this](const QString &id) {
            if (id == id_ && loaded_)
                fillChannels();
        }, Qt::QueuedConnection);
    connect(store_, &DeviceStore::onlineChanged, this, [this](const QString &id) {
        if (id == id_)
            updateHeader();
    });

    updateHeader();
    refresh();
}

DevicePropertiesDialog::~DevicePropertiesDialog()
{
    ++generation_;
    openDialogs().remove(id_);
}

void DevicePropertiesDialog::updateHeader()
{
    const DeviceInfo *d = store_->device(id_);
    if (!d)
        return;
    setWindowTitle(tr("Свойства: %1").arg(d->name));
    title_->setText(d->name);
    const auto st = store_->online(id_);
    const QString online = st == DeviceStore::Online::Online    ? tr("<span style='color:#2ecc40'>● онлайн</span>")
                           : st == DeviceStore::Online::Offline ? tr("<span style='color:#e74c3c'>● нет связи</span>")
                                                                : tr("● проверка связи");
    QStringList parts;
    parts << (d->type == "IPC" ? tr("Камера") : d->type == "NVR" ? tr("Сетевой регистратор") : tr("Гибридный регистратор"));
    if (!d->model.isEmpty())
        parts << d->model.toHtmlEscaped();
    parts << QString("%1:%2").arg(d->host.toHtmlEscaped()).arg(d->httpPort);
    parts << tr("каналов: %1").arg(d->channels);
    parts << online;
    subtitle_->setTextFormat(Qt::RichText);
    subtitle_->setText(parts.join(" · "));
}

void DevicePropertiesDialog::refresh()
{
    const DeviceInfo *d = store_->device(id_);
    if (!d)
        return;
    ++generation_;
    refreshBtn_->setEnabled(false);
    rtspBtn_->setEnabled(false);
    status_->setText(tr("Сбор сведений…"));
    auto *c = new DetailsCollector(this);
    connect(c, &DetailsCollector::progress, status_, &QLabel::setText);
    connect(c, &DetailsCollector::finished, this, [this, c](const DeviceDetails &r) {
        c->deleteLater();
        refreshBtn_->setEnabled(true);
        rtspBtn_->setEnabled(true);
        fill(r);
    });
    c->start(*d);
}

void DevicePropertiesDialog::fill(const DeviceDetails &r)
{
    det_ = r;
    loaded_ = true;
    const DeviceInfo *dp = store_->device(id_);
    if (!dp)
        return;
    const DeviceInfo &d = *dp;
    status_->setText(r.ok ? tr("Получено: %1, %2").arg(r.method, QDateTime::currentDateTime().toString("HH:mm:ss"))
                          : tr("Не удалось получить сведения с устройства"));

    // ---- Тревоги ----
    QStringList html;
    for (const auto &a : r.alarms)
        html << QString("<b style='color:#ff6b5b'>⚠ %1</b>").arg(a.toHtmlEscaped());
    for (const auto &w : r.warnings)
        html << QString("<span style='color:#f5b041'>● %1</span>").arg(w.toHtmlEscaped());
    if (!r.ok) {
        html << QString("<span style='color:#ff6b5b'>%1</span>").arg(r.error.toHtmlEscaped().replace("\n", "<br>"));
        banner_->setStyleSheet("QLabel{background:#3a2326;border:1px solid #e74c3c;border-radius:4px;padding:8px;}");
    } else if (!r.alarms.isEmpty()) {
        banner_->setStyleSheet("QLabel{background:#3a2326;border:1px solid #e74c3c;border-radius:4px;padding:8px;}");
    } else if (!r.warnings.isEmpty()) {
        banner_->setStyleSheet("QLabel{background:#3a3323;border:1px solid #f39c12;border-radius:4px;padding:8px;}");
    } else {
        html << QString("<span style='color:#2ecc40'>✔ %1</span>")
                    .arg(r.disksKnown ? tr("Неисправностей не обнаружено") : tr("Неисправностей не обнаружено (состояние дисков неизвестно)"));
        banner_->setStyleSheet("QLabel{background:#22322a;border:1px solid #2ecc40;border-radius:4px;padding:8px;}");
    }
    banner_->setText(html.join("<br>"));
    banner_->show();

    // ---- Общие ----
    general_->setRowCount(0);
    addRows(general_, tr("Устройство"), r.general);
    addRows(general_, tr("Состояние"), r.state);
    addSection(general_, tr("Подключение в программе"));
    addRow(general_, tr("Имя в программе"), d.name);
    addRow(general_, tr("Адрес"), d.host);
    addRow(general_, tr("Порты"), tr("служебный %1 · RTSP %2 · HTTP %3").arg(d.port).arg(d.rtspPort).arg(d.httpPort));
    addRow(general_, tr("Профиль"), VendorProfile::byKey(d.vendor).name);
    addRow(general_, tr("Пользователь"), d.user);
    addRow(general_, tr("Транспорт видео"), d.tcp ? "TCP" : "UDP");
    addRow(general_, tr("Каналов"), QString::number(d.channels));
    addRow(general_, tr("Группа"), store_->groupPath(d.groupId));
    if (!r.method.isEmpty())
        addRow(general_, tr("Сведения получены"), r.method);
    if (!r.notes.isEmpty()) {
        addSection(general_, tr("Не удалось получить"));
        for (const auto &n : r.notes)
            addRow(general_, QString(), n, Theme::kTextDim);
    }

    // ---- Сеть и время ----
    network_->setRowCount(0);
    addRows(network_, tr("Сеть"), r.network);
    addRows(network_, tr("Время и NTP"), r.time);
    if (r.network.isEmpty() && r.time.isEmpty())
        addRow(network_, QString(), tr("Устройство не сообщило сетевые настройки"), Theme::kTextDim);

    // ---- Диски ----
    disks_->setRowCount(0);
    for (int i = 0; i < r.disks.size(); ++i) {
        const DiskDetail &k = r.disks[i];
        disks_->insertRow(i);
        QStringList v = {QString::number(i + 1), k.name, k.type, formatSizeMB(k.totalMB), formatSizeMB(k.freeMB), k.status, k.extra};
        if (k.totalMB > 0 && k.freeMB >= 0)
            v[DFree] += QString(" (%1 %)").arg(k.freeMB * 100 / k.totalMB);
        for (int c = 0; c < DCount; ++c) {
            auto *it = cell(v[c]);
            if (k.alarm)
                it->setForeground(Theme::kDanger);
            disks_->setItem(i, c, it);
        }
        if (k.alarm)
            disks_->item(i, DState)->setIcon(Theme::icon("dot", Theme::kDanger));
        else
            disks_->item(i, DState)->setIcon(Theme::icon("dot", Theme::kOnline));
    }
    if (r.disks.isEmpty()) {
        disks_->insertRow(0);
        disks_->setItem(0, DName, cell(r.disksKnown ? (d.type == "IPC" ? tr("Карта памяти не установлена") : tr("Диски не обнаружены"))
                                                    : tr("Устройство не сообщает сведения о дисках")));
        disks_->setSpan(0, DName, 1, DCount - 1);
        if (r.disksKnown && d.type != "IPC")
            disks_->item(0, DName)->setForeground(Theme::kDanger);
    }
    int alarmDisks = 0;
    for (const auto &k : r.disks)
        alarmDisks += k.alarm ? 1 : 0;
    tabs_->setTabText(2, r.disks.isEmpty() ? tr("Диски") : tr("Диски (%1)").arg(r.disks.size()));
    tabs_->setTabIcon(2, Theme::icon("nvr", alarmDisks ? Theme::kDanger : Theme::kText));

    fillChannels();
}

void DevicePropertiesDialog::fillChannels()
{
    const DeviceInfo *dp = store_->device(id_);
    if (!dp)
        return;
    const DeviceInfo &d = *dp;
    const QSignalBlocker block(channels_);
    channels_->setRowCount(0);
    int offline = 0;
    for (const ChannelDetail &c : det_.channels) {
        const int r = channels_->rowCount();
        channels_->insertRow(r);
        const QString onDevice = c.deviceName.isEmpty() ? d.channelNames.value(c.channel) : c.deviceName;
        auto *num = cell(QString::number(c.channel));
        num->setTextAlignment(Qt::AlignCenter);
        channels_->setItem(r, CNum, num);
        auto *local = new QTableWidgetItem(d.channelAliases.value(c.channel));
        local->setData(ChannelRole, c.channel);
        local->setToolTip(channels_->horizontalHeaderItem(CLocal)->toolTip());
        if (!canEdit_)
            local->setFlags(local->flags() & ~Qt::ItemIsEditable);
        local->setForeground(Theme::kAccent);
        channels_->setItem(r, CLocal, local);
        channels_->setItem(r, CDevice, cell(onDevice));
        QString src = c.source;
        if (!c.protocol.isEmpty())
            src += QString(" (%1)").arg(c.protocol);
        auto *srcItem = cell(src);
        if (!c.model.isEmpty())
            srcItem->setToolTip(tr("%1\nМодель: %2").arg(src, c.model));
        channels_->setItem(r, CSource, srcItem);
        auto *st = cell(c.stateText);
        if (c.state == 0) {
            st->setForeground(Theme::kDanger);
            st->setIcon(Theme::icon("dot", Theme::kDanger));
            ++offline;
        } else if (c.state == 1) {
            st->setIcon(Theme::icon("dot", Theme::kOnline));
        }
        channels_->setItem(r, CState, st);
        for (int col : {int(CMain), int(CSub)}) {
            const QString t = (col == CMain ? c.main : c.sub).text();
            auto *it = cell(t);
            it->setData(ApiRole, t);
            channels_->setItem(r, col, it);
        }
    }
    tabs_->setTabText(1, offline ? tr("Каналы (%1, без связи %2)").arg(det_.channels.size()).arg(offline)
                                 : tr("Каналы (%1)").arg(det_.channels.size()));
    tabs_->setTabIcon(1, Theme::icon("camera", offline ? Theme::kWarning : Theme::kText));
}

void DevicePropertiesDialog::probeStreams()
{
    const DeviceInfo *dp = store_->device(id_);
    if (!dp || channels_->rowCount() == 0)
        return;
    const DeviceInfo d = *dp;
    const int gen = ++generation_;
    auto left = std::make_shared<int>(0);
    QPointer<DevicePropertiesDialog> self(this);
    for (int r = 0; r < channels_->rowCount(); ++r) {
        QTableWidgetItem *numItem = channels_->item(r, CNum);
        if (!numItem)
            continue;
        const int ch = numItem->text().toInt();
        for (int col : {CMain, CSub}) {
            const QString url = buildStreamUrl(d, ch, col == CMain);
            if (url.isEmpty() || (col == CSub && url == buildStreamUrl(d, ch, true)))
                continue;
            QTableWidgetItem *it = channels_->item(r, col);
            const QString api = it ? it->data(ApiRole).toString() : QString(); // что сообщило устройство
            if (it)
                it->setText(api.isEmpty() ? tr("проверка…") : api + tr("  · проверка…"));
            ++*left;
            const bool tcp = d.tcp;
            rtspPool()->start([self, gen, r, col, url, tcp, api, left] {
                const QString res = StreamDecoder::probe(url, tcp, 6000);
                QMetaObject::invokeMethod(qApp, [self, gen, r, col, res, api, left] {
                    if (!self || self->generation_ != gen)
                        return;
                    QTableWidgetItem *it = self->channels_->item(r, col);
                    if (it) {
                        const bool okRes = res.startsWith("OK");
                        const QString rtsp = okRes ? res.mid(3).trimmed() : res;
                        // Если устройство сообщило настройки — оставляем их, фактическое — в подсказке
                        it->setText(api.isEmpty() ? tr("RTSP: %1").arg(rtsp) : api);
                        it->setToolTip(tr("Настройки устройства: %1\nФактически по RTSP: %2")
                                           .arg(api.isEmpty() ? tr("нет данных") : api, rtsp));
                        it->setForeground(okRes ? Theme::kText : Theme::kDanger);
                    }
                    if (--*left == 0)
                        self->status_->setText(tr("Проверка потоков завершена"));
                    else
                        self->status_->setText(tr("Проверка потоков: осталось %1").arg(*left));
                });
            });
        }
    }
    status_->setText(tr("Проверка потоков: осталось %1").arg(*left));
}

QString DevicePropertiesDialog::reportText() const
{
    const DeviceInfo *dp = store_->device(id_);
    if (!dp)
        return QString();
    const DeviceInfo &d = *dp;
    QStringList out;
    out << tr("Устройство: %1 (%2)").arg(d.name, d.host);
    out << tr("Отчёт от %1, источник: %2").arg(QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm"), det_.method);
    for (const auto &a : det_.alarms)
        out << tr("НЕИСПРАВНОСТЬ: %1").arg(a);
    for (const auto &w : det_.warnings)
        out << tr("Внимание: %1").arg(w);
    auto kv = [&out](const QString &title, const KeyValues &list) {
        if (list.isEmpty())
            return;
        out << QString() << "== " + title + " ==";
        for (const auto &p : list)
            out << QString("%1: %2").arg(p.first, p.second);
    };
    kv(tr("Устройство"), det_.general);
    kv(tr("Состояние"), det_.state);
    kv(tr("Сеть"), det_.network);
    kv(tr("Время и NTP"), det_.time);
    if (!det_.channels.isEmpty()) {
        out << QString() << "== " + tr("Каналы") + " ==";
        for (const auto &c : det_.channels) {
            const QString alias = d.channelAliases.value(c.channel);
            QStringList p;
            p << QString::number(c.channel);
            p << (alias.isEmpty() ? c.deviceName : QString("%1 [%2]").arg(alias, c.deviceName));
            if (!c.source.isEmpty())
                p << c.source + (c.protocol.isEmpty() ? QString() : " " + c.protocol);
            if (!c.stateText.isEmpty())
                p << c.stateText;
            if (c.main.known())
                p << tr("осн.: %1").arg(c.main.text());
            if (c.sub.known())
                p << tr("доп.: %1").arg(c.sub.text());
            out << p.join(" | ");
        }
    }
    if (!det_.disks.isEmpty()) {
        out << QString() << "== " + tr("Диски") + " ==";
        for (const auto &k : det_.disks)
            out << QStringList({k.name, k.type, formatSizeMB(k.totalMB), tr("свободно %1").arg(formatSizeMB(k.freeMB)), k.status, k.extra})
                       .filter(QRegularExpression("\\S"))
                       .join(" | ");
    }
    return out.join("\n");
}
