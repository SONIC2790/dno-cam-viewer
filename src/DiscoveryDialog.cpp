#include "DiscoveryDialog.h"
#include "DeviceProbe.h"
#include "DeviceStore.h"
#include "LanDiscovery.h"
#include "NetTools.h"
#include "Theme.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDesktopServices>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QHostAddress>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QNetworkInterface>
#include <QProgressBar>
#include <QPushButton>
#include <QSettings>
#include <QTableWidget>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>

namespace {
enum Col { ColHost, ColVendor, ColModel, ColId, ColPorts, ColState, ColCount };
constexpr int VendorRole = Qt::UserRole + 1;
constexpr int HttpRole = Qt::UserRole + 2;
constexpr int PortsRole = Qt::UserRole + 3;
constexpr int WeakRole = Qt::UserRole + 4;   // производитель угадан «onvif» — можно уточнить
constexpr int SortRole = Qt::UserRole + 5;
constexpr int ManualRole = Qt::UserRole + 6; // производитель выбран вручную (меню строки)

const QList<int> kPorts = {37777, 8000, 34567, 6036, 554, 80, 8899};

// Свои подсети /24 (большие сети сужаем до /24 вокруг своего адреса — иначе слишком долго)
QString defaultRanges()
{
    QStringList out;
    for (const QNetworkInterface &iface : QNetworkInterface::allInterfaces()) {
        if (!(iface.flags() & QNetworkInterface::IsUp) || (iface.flags() & QNetworkInterface::IsLoopBack))
            continue;
        // Виртуальные адаптеры (VirtualBox, Hyper-V, VMware) пропускаем
        const QString hn = iface.humanReadableName().toLower() + " " + iface.name().toLower();
        if (hn.contains("virtualbox") || hn.contains("vmware") || hn.contains("vethernet") || hn.contains("hyper-v"))
            continue;
        for (const auto &e : iface.addressEntries())
            if (e.ip().protocol() == QAbstractSocket::IPv4Protocol && !e.ip().toString().startsWith("169.254"))
                out << e.ip().toString().section('.', 0, 2) + ".1-254";
    }
    out.removeDuplicates();
    return out.join(", ");
}
} // namespace

DiscoveryDialog::DiscoveryDialog(DeviceStore *store, ProbeQueue *probes, QWidget *parent)
    : QDialog(parent), store_(store), probes_(probes), scanner_(new PortScanner(this)),
      fingerprint_(new HttpFingerprint(this))
{
    setWindowTitle(tr("Сканер сети"));
    resize(1040, 640);
    QSettings s;

    ranges_ = new QLineEdit(s.value("discovery/ranges", defaultRanges()).toString());
    ranges_->setPlaceholderText(tr("например 192.168.1.1-254, 10.0.5.0/24"));
    ranges_->setToolTip(tr("Какие адреса перебирать по портам. Несколько диапазонов — через запятую.\n"
                           "Поиск по протоколам Dahua / Hikvision / ONVIF идёт во всех своих сетях независимо от этого поля."));
    auto *resetRanges = new QPushButton(tr("Свои подсети"));
    resetRanges->setToolTip(tr("Подставить подсети сетевых адаптеров этого компьютера"));
    scanBtn_ = new QPushButton(Theme::icon("scan"), tr("Найти все камеры"));
    scanBtn_->setObjectName("Primary");

    auto *top = new QHBoxLayout;
    top->addWidget(new QLabel(tr("Диапазоны IP:")));
    top->addWidget(ranges_, 1);
    top->addWidget(resetRanges);
    top->addWidget(scanBtn_);

    auto *hint = new QLabel(tr("Поиск идёт одновременно: протоколы Dahua и Hikvision (SADP) — находят устройства даже "
                               "с IP из чужой подсети и неактивированные; ONVIF; перебор адресов по портам 37777, 8000, "
                               "34567, 6036, 554, 80, 8899. Открытый порт проверяется перед добавлением в список. "
                               "Двойной щелчок по строке — открыть веб-интерфейс."));
    hint->setObjectName("Hint");
    hint->setWordWrap(true);

    table_ = new QTableWidget(0, ColCount);
    table_->setHorizontalHeaderLabels(
        {tr("IP"), tr("Производитель"), tr("Модель / сведения"), tr("MAC / серийный №"), tr("Порты"), tr("Состояние")});
    table_->verticalHeader()->setVisible(false);
    table_->verticalHeader()->setDefaultSectionSize(28);
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table_->setAlternatingRowColors(true);
    table_->setShowGrid(false);
    table_->setColumnWidth(ColHost, 140);
    table_->setColumnWidth(ColVendor, 150);
    table_->horizontalHeader()->setSectionResizeMode(ColModel, QHeaderView::Stretch);
    table_->setColumnWidth(ColId, 200);
    table_->setColumnWidth(ColPorts, 150);
    table_->setColumnWidth(ColState, 130);

    progress_ = new QProgressBar;
    progress_->setVisible(false);
    progress_->setTextVisible(false);
    progress_->setFixedHeight(6);
    status_ = new QLabel;
    status_->setObjectName("Hint");
    status_->setWordWrap(true);

    user_ = new QLineEdit(s.value("discovery/user", "admin").toString());
    pass_ = new QLineEdit;
    pass_->setEchoMode(QLineEdit::Password);
    group_ = new QComboBox;
    group_->addItem(tr("По умолчанию"), QString());
    for (const auto &g : store_->groups())
        group_->addItem(store_->groupPath(g.id), g.id);
    vendor_ = new QComboBox;
    vendor_->addItem(tr("Как определил поиск"), QString());
    for (const auto &vp : VendorProfile::all())
        if (vp.key != "custom") // «Другая» требует адрес потока — только вручную
            vendor_->addItem(vp.name, vp.key);
    vendor_->setToolTip(tr("Производитель для всех отмеченных при добавлении.\n"
                           "Отдельные строки — правый щелчок по выделенным → «Производитель»."));
    detect_ = new QCheckBox(tr("Определить модель и каналы после добавления"));
    detect_->setChecked(true);

    auto *selAll = new QPushButton(tr("Отметить все новые"));
    auto *selNone = new QPushButton(tr("Снять отметки"));
    auto *add = new QPushButton(Theme::icon("add"), tr("Добавить отмеченные"));
    add->setObjectName("Primary");
    auto *close = new QPushButton(tr("Закрыть"));

    auto *creds = new QHBoxLayout;
    creds->addWidget(new QLabel(tr("Логин:")));
    creds->addWidget(user_);
    creds->addWidget(new QLabel(tr("Пароль:")));
    creds->addWidget(pass_);
    creds->addWidget(new QLabel(tr("Группа:")));
    creds->addWidget(group_, 1);
    creds->addWidget(new QLabel(tr("Производитель:")));
    creds->addWidget(vendor_, 1);

    auto *bottom = new QHBoxLayout;
    bottom->addWidget(detect_);
    bottom->addStretch();
    bottom->addWidget(selAll);
    bottom->addWidget(selNone);
    bottom->addWidget(add);
    bottom->addWidget(close);

    auto *lay = new QVBoxLayout(this);
    lay->setContentsMargins(16, 14, 16, 14);
    lay->addLayout(top);
    lay->addWidget(hint);
    lay->addWidget(table_, 1);
    lay->addWidget(progress_);
    lay->addWidget(status_);
    lay->addLayout(creds);
    lay->addLayout(bottom);

    connect(scanBtn_, &QPushButton::clicked, this, [this] {
        if (lanRunning_ || scanRunning_ || !pendingHttp_.isEmpty())
            stopAll();
        else
            startAll();
    });
    connect(ranges_, &QLineEdit::returnPressed, this, [this] {
        if (!lanRunning_ && !scanRunning_)
            startAll();
    });
    connect(resetRanges, &QPushButton::clicked, this, [this] { ranges_->setText(defaultRanges()); });
    connect(close, &QPushButton::clicked, this, &QDialog::accept);
    connect(add, &QPushButton::clicked, this, &DiscoveryDialog::addSelected);
    auto setAll = [this](Qt::CheckState st) {
        for (int r = 0; r < table_->rowCount(); ++r)
            if (table_->item(r, ColHost)->flags() & Qt::ItemIsUserCheckable)
                table_->item(r, ColHost)->setCheckState(st);
    };
    connect(selAll, &QPushButton::clicked, this, [setAll] { setAll(Qt::Checked); });
    connect(selNone, &QPushButton::clicked, this, [setAll] { setAll(Qt::Unchecked); });
    // Правый щелчок: производитель для выделенных строк (если поиск определил неверно)
    table_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(table_, &QWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
        QList<int> rows;
        for (const auto &ix : table_->selectionModel()->selectedRows())
            rows << ix.row();
        const int at = table_->rowAt(pos.y());
        if (at >= 0 && !rows.contains(at)) {
            table_->selectRow(at);
            rows = {at};
        }
        if (rows.isEmpty())
            return;
        QMenu menu(this);
        QMenu *sub = menu.addMenu(rows.size() > 1 ? tr("Производитель для выделенных (%1)").arg(rows.size())
                                                  : tr("Производитель"));
        for (const auto &vp : VendorProfile::all())
            if (vp.key != "custom")
                sub->addAction(vp.name, this, [this, rows, key = vp.key] { setVendorManual(rows, key); });
        menu.addAction(rows.size() > 1 ? tr("Отметить выделенные") : tr("Отметить"), this, [this, rows] {
            for (int r : rows)
                if (table_->item(r, ColHost)->flags() & Qt::ItemIsUserCheckable)
                    table_->item(r, ColHost)->setCheckState(Qt::Checked);
        });
        menu.exec(table_->viewport()->mapToGlobal(pos));
    });
    connect(table_, &QTableWidget::cellDoubleClicked, this, [this](int row, int) {
        const QTableWidgetItem *h = table_->item(row, ColHost);
        const int port = h->data(HttpRole).toInt();
        QDesktopServices::openUrl(QUrl(QString("http://%1%2/").arg(h->text(), port > 0 && port != 80 ? ":" + QString::number(port) : QString())));
    });

    connect(scanner_, &PortScanner::progress, this, [this](int done, int total) {
        progress_->setMaximum(total);
        progress_->setValue(done);
    });
    connect(scanner_, &PortScanner::hostDone, this, [this](const QString &host, const QList<int> &ports) {
        if (isOwnAddress(host))
            return;
        const int existing = rowOf(host);
        if (existing >= 0) { // уже найден протоколом поиска — только дополняем порты
            addPorts(existing, ports);
            return;
        }
        if (!ports.contains(80) && !ports.contains(554) && !ports.contains(8899))
            return;
        pendingHttp_.insert(host, {ports});
        probeHost(host);
    });
    connect(fingerprint_, &HttpFingerprint::identified, this,
            [this](const QString &host, const QString &vendor, const QString &model) {
                if (!pendingHttp_.contains(host))
                    return;
                const int existing = rowOf(host);
                if (vendor.isEmpty() && existing < 0)
                    return probeHost(host);
                const auto probe = pendingHttp_.take(host);
                if (!vendor.isEmpty() || existing >= 0) {
                    const int r = ensureRow(host);
                    addPorts(r, probe.ports);
                    if (vendor == "rtsp" && existing < 0) {
                        setVendor(r, "onvif", true);
                        table_->item(r, ColVendor)->setText(tr("RTSP (требуется определение)"));
                    } else if (!vendor.isEmpty() && vendor != "rtsp") {
                        setVendor(r, vendor, vendor == "onvif");
                        if (vendor == "onvif" && probe.next == 2 && existing < 0)
                            table_->item(r, ColHost)->setData(HttpRole, 8899);
                    }
                    if (!model.isEmpty() && table_->item(r, ColModel)->text().isEmpty())
                        table_->item(r, ColModel)->setText(model);
                }
                checkDone();
            });
    connect(scanner_, &PortScanner::finished, this, [this] {
        scanRunning_ = false;
        checkDone();
    });

    // Поиск — сразу при открытии
    QTimer::singleShot(0, this, &DiscoveryDialog::startAll);
}

void DiscoveryDialog::probeHost(const QString &host)
{
    auto it = pendingHttp_.find(host);
    if (it == pendingHttp_.end())
        return;
    while (it->next < 3) {
        switch (it->next++) {
        case 0:
            if (it->ports.contains(80))
                return fingerprint_->check(host, 80);
            break;
        case 1:
            if (it->ports.contains(8899))
                return fingerprint_->checkOnvif(host, 8899);
            break;
        case 2:
            if (it->ports.contains(554))
                return fingerprint_->checkRtsp(host, 554);
            break;
        }
    }
    pendingHttp_.erase(it);
    checkDone();
}

void DiscoveryDialog::startAll()
{
    QString err;
    const QStringList hosts = ranges_->text().trimmed().isEmpty()
                                  ? QStringList()
                                  : expandIpRanges(ranges_->text(), &err, 70000);
    if (!err.isEmpty()) {
        status_->setText(QString("<span style='color:#e74c3c'>%1</span>").arg(err));
        return;
    }
    QSettings().setValue("discovery/ranges", ranges_->text());
    table_->setRowCount(0);
    pendingHttp_.clear();
    progress_->setVisible(true);
    progress_->setMaximum(0); // «бегущая» полоса, пока не пошёл перебор
    scanBtn_->setText(tr("Остановить"));
    scanBtn_->setIcon(Theme::icon("close"));

    lan_ = new LanDiscovery(this);
    lanRunning_ = true;
    connect(lan_, &LanDiscovery::found, this, &DiscoveryDialog::mergeFound);
    connect(lan_, &LanDiscovery::finished, this, [this, lan = lan_] {
        lan->deleteLater();
        if (lan_ == lan) {
            lan_ = nullptr;
            lanRunning_ = false;
        }
        checkDone();
    });
    lan_->start(4000);

    if (!hosts.isEmpty()) {
        scanRunning_ = true;
        scanner_->start(hosts, kPorts, 900, 384);
    }
    updateStatus();
}

void DiscoveryDialog::stopAll()
{
    if (scanner_->running())
        scanner_->stop();
    scanRunning_ = false;
    if (lan_) {
        lan_->disconnect(this);
        lan_->deleteLater();
        lan_ = nullptr;
    }
    lanRunning_ = false;
    fingerprint_->cancel();
    pendingHttp_.clear();
    checkDone();
}

void DiscoveryDialog::checkDone()
{
    if (lanRunning_ || scanRunning_ || !pendingHttp_.isEmpty()) {
        updateStatus();
        return;
    }
    progress_->setVisible(false);
    scanBtn_->setText(tr("Найти все камеры"));
    scanBtn_->setIcon(Theme::icon("scan"));
    table_->sortItems(ColHost);
    updateStatus();
}

void DiscoveryDialog::updateStatus()
{
    int fresh = 0;
    for (int r = 0; r < table_->rowCount(); ++r)
        if (table_->item(r, ColHost)->flags() & Qt::ItemIsUserCheckable)
            ++fresh;
    QString t = tr("Найдено: %1, из них новых: %2").arg(table_->rowCount()).arg(fresh);
    if (lanRunning_ || scanRunning_ || !pendingHttp_.isEmpty()) {
        QStringList what;
        if (lanRunning_)
            what << tr("опрос Dahua / Hikvision / ONVIF");
        if (scanRunning_)
            what << tr("перебор адресов");
        if (!pendingHttp_.isEmpty())
            what << tr("определение производителя (%1)").arg(pendingHttp_.size());
        t += " — " + what.join(", ") + "…";
    }
    status_->setText(t);
}

int DiscoveryDialog::rowOf(const QString &host) const
{
    for (int r = 0; r < table_->rowCount(); ++r)
        if (table_->item(r, ColHost)->text() == host)
            return r;
    return -1;
}

int DiscoveryDialog::ensureRow(const QString &host)
{
    const int found = rowOf(host);
    if (found >= 0)
        return found;
    const bool sorting = table_->isSortingEnabled();
    table_->setSortingEnabled(false);
    const int r = table_->rowCount();
    table_->insertRow(r);
    auto *h = new QTableWidgetItem(host);
    const bool exists = store_->deviceByHost(host) != nullptr;
    h->setData(HttpRole, 80);
    h->setData(WeakRole, true);
    if (!exists) {
        h->setFlags(h->flags() | Qt::ItemIsUserCheckable);
        h->setCheckState(Qt::Checked);
    }
    table_->setItem(r, ColHost, h);
    for (int c = ColVendor; c < ColCount; ++c)
        table_->setItem(r, c, new QTableWidgetItem);
    auto *st = table_->item(r, ColState);
    st->setText(exists ? tr("уже добавлено") : tr("новое"));
    st->setForeground(exists ? Theme::kTextDim : Theme::kOnline);
    table_->setSortingEnabled(sorting);
    updateStatus();
    return r;
}

void DiscoveryDialog::setVendor(int row, const QString &vendor, bool weak)
{
    QTableWidgetItem *h = table_->item(row, ColHost);
    if (h->data(ManualRole).toBool())
        return; // выбран вручную
    // Точное определение (по порту/протоколу) не перетираем догадкой «ONVIF»
    if (!h->data(VendorRole).toString().isEmpty() && weak && !h->data(WeakRole).toBool())
        return;
    if (!h->data(VendorRole).toString().isEmpty() && !h->data(WeakRole).toBool() && !weak)
        return;
    h->setData(VendorRole, vendor);
    h->setData(WeakRole, weak);
    table_->item(row, ColVendor)->setText(VendorProfile::byKey(vendor).name);
}

void DiscoveryDialog::setVendorManual(const QList<int> &rows, const QString &vendor)
{
    for (int r : rows) {
        QTableWidgetItem *h = table_->item(r, ColHost);
        h->setData(VendorRole, vendor);
        h->setData(WeakRole, false);
        h->setData(ManualRole, true);
        QTableWidgetItem *v = table_->item(r, ColVendor);
        v->setText(VendorProfile::byKey(vendor).name + tr(" (вручную)"));
        v->setForeground(Theme::kAccent);
    }
}

void DiscoveryDialog::addPorts(int row, const QList<int> &ports)
{
    QTableWidgetItem *h = table_->item(row, ColHost);
    QList<int> all = h->data(PortsRole).value<QList<int>>();
    for (int p : ports)
        if (!all.contains(p))
            all << p;
    std::sort(all.begin(), all.end());
    h->setData(PortsRole, QVariant::fromValue(all));
    QStringList ps;
    for (int p : all)
        ps << QString::number(p);
    // Источник поиска (Dahua / SADP / ONVIF) уже может быть записан — сохраняем его
    const QString cur = table_->item(row, ColPorts)->text();
    const QString src = cur.section("  ·  ", 1);
    table_->item(row, ColPorts)->setText(ps.join(", ") + (src.isEmpty() ? QString() : "  ·  " + src));
}

void DiscoveryDialog::mergeFound(const FoundDevice &d)
{
    const int r = ensureRow(d.host);
    setVendor(r, d.vendor, d.vendor == "onvif");
    if (d.httpPort > 0)
        table_->item(r, ColHost)->setData(HttpRole, d.httpPort);
    if (!d.model.isEmpty())
        table_->item(r, ColModel)->setText(d.model);
    QStringList id;
    if (!d.mac.isEmpty())
        id << d.mac;
    if (!d.serial.isEmpty())
        id << d.serial;
    if (!id.isEmpty())
        table_->item(r, ColId)->setText(id.join("  "));
    // Источник — в колонку портов
    QTableWidgetItem *pi = table_->item(r, ColPorts);
    const QString ports = pi->text().section("  ·  ", 0, 0);
    QStringList src = pi->text().section("  ·  ", 1).split(", ", Qt::SkipEmptyParts);
    if (!src.contains(d.source))
        src << d.source;
    pi->setText((ports.isEmpty() ? QString() : ports + "  ·  ") + src.join(", "));
    if (ports.isEmpty())
        pi->setText(src.join(", "));
    if (!d.note.isEmpty()) {
        QTableWidgetItem *st = table_->item(r, ColState);
        st->setText(d.note);
        st->setToolTip(d.note);
        st->setForeground(Theme::kWarning);
    }
}

void DiscoveryDialog::addSelected()
{
    QSettings().setValue("discovery/user", user_->text());
    QVector<QString> added;
    for (int r = 0; r < table_->rowCount(); ++r) {
        QTableWidgetItem *h = table_->item(r, ColHost);
        if (!(h->flags() & Qt::ItemIsUserCheckable) || h->checkState() != Qt::Checked)
            continue;
        if (store_->deviceByHost(h->text()))
            continue;
        DeviceInfo d;
        d.host = h->text();
        const QString model = table_->item(r, ColModel)->text();
        d.name = model.isEmpty() ? h->text() : QString("%1 (%2)").arg(model.left(40), h->text());
        // Общий производитель внизу окна важнее найденного поиском; выбранный в строке вручную — важнее общего
        d.vendor = h->data(VendorRole).toString();
        if (!vendor_->currentData().toString().isEmpty() && !h->data(ManualRole).toBool())
            d.vendor = vendor_->currentData().toString();
        if (d.vendor.isEmpty())
            d.vendor = "onvif";
        const VendorProfile &p = VendorProfile::byKey(d.vendor);
        d.port = p.servicePort;
        d.rtspPort = p.rtspPort;
        d.httpPort = h->data(HttpRole).toInt() > 0 ? h->data(HttpRole).toInt() : 80;
        d.user = user_->text().trimmed();
        d.password = pass_->text();
        d.groupId = group_->currentData().toString();
        added.push_back(store_->addDevice(d));
        h->setFlags(h->flags() & ~Qt::ItemIsUserCheckable);
        h->setData(Qt::CheckStateRole, QVariant());
        table_->item(r, ColState)->setText(tr("добавлено"));
        table_->item(r, ColState)->setForeground(Theme::kAccent);
    }
    if (detect_->isChecked() && !added.isEmpty())
        probes_->enqueue(added);
    status_->setText(tr("Добавлено устройств: %1%2")
                         .arg(added.size())
                         .arg(detect_->isChecked() && !added.isEmpty() ? tr(" — идёт определение моделей и каналов") : QString()));
}
