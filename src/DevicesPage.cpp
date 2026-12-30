#include "DevicesPage.h"
#include "Crypto.h"
#include "DeviceDialog.h"
#include "DevicePropertiesDialog.h"
#include "DeviceProbe.h"
#include "DeviceStore.h"
#include "DiscoveryDialog.h"
#include "EchdImport.h"
#include "Theme.h"

#include <QAction>
#include <QApplication>
#include <algorithm>
#include <QCheckBox>
#include <QComboBox>
#include <QScrollBar>
#include <QTimer>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QFile>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QHash>
#include <QHeaderView>
#include <QHostAddress>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QSaveFile>
#include <QPushButton>
#include <QTableWidget>
#include <QTextStream>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>

namespace {

enum Col { ColNum, ColName, ColHost, ColType, ColVendor, ColModel, ColPort, ColChannels, ColStatus, ColSerial, ColOps, ColCount };
constexpr int SortRole = Qt::UserRole + 10;
constexpr int IdRole = Qt::UserRole + 11;

// Ячейка с отдельным ключом сортировки (IP-адрес как число, номер как число)
class Item : public QTableWidgetItem {
public:
    using QTableWidgetItem::QTableWidgetItem;
    bool operator<(const QTableWidgetItem &o) const override
    {
        const QVariant a = data(SortRole), b = o.data(SortRole);
        if (a.isValid() && b.isValid())
            return a.toLongLong() < b.toLongLong();
        return text().localeAwareCompare(o.text()) < 0;
    }
};

QToolButton *toolBtn(const QString &icon, const QString &text, QWidget *parent)
{
    auto *b = new QToolButton(parent);
    b->setIcon(Theme::icon(icon));
    b->setText(text);
    b->setToolButtonStyle(text.isEmpty() ? Qt::ToolButtonIconOnly : Qt::ToolButtonTextBesideIcon);
    b->setIconSize(QSize(18, 18));
    b->setAutoRaise(true);
    return b;
}

QString csvEscape(QString s)
{
    if (s.contains(';') || s.contains('"') || s.contains('\n'))
        s = '"' + s.replace("\"", "\"\"") + '"';
    return s;
}

QStringList csvSplit(const QString &line, QChar sep)
{
    QStringList out;
    QString cur;
    bool q = false;
    for (int i = 0; i < line.size(); ++i) {
        const QChar c = line[i];
        if (q) {
            if (c == '"' && i + 1 < line.size() && line[i + 1] == '"') {
                cur += '"';
                ++i;
            } else if (c == '"') {
                q = false;
            } else {
                cur += c;
            }
        } else if (c == '"') {
            q = true;
        } else if (c == sep) {
            out << cur;
            cur.clear();
        } else {
            cur += c;
        }
    }
    out << cur;
    return out;
}

// Пароль файла для экспорта/импорта. confirm — ввести дважды (при экспорте).
bool askPassphrase(QWidget *parent, const QString &title, const QString &text, bool confirm, QString *out)
{
    QDialog dlg(parent);
    dlg.setWindowTitle(title);
    auto *lay = new QVBoxLayout(&dlg);
    auto *info = new QLabel(text);
    info->setWordWrap(true);
    lay->addWidget(info);
    auto *form = new QFormLayout;
    auto *p1 = new QLineEdit;
    p1->setEchoMode(QLineEdit::Password);
    auto *p2 = new QLineEdit;
    p2->setEchoMode(QLineEdit::Password);
    form->addRow(QObject::tr("Пароль файла:"), p1);
    if (confirm)
        form->addRow(QObject::tr("Ещё раз:"), p2);
    else
        p2->hide();
    lay->addLayout(form);
    auto *err = new QLabel;
    err->setStyleSheet("color:#e74c3c");
    lay->addWidget(err);
    auto *bb = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    lay->addWidget(bb);
    QObject::connect(bb, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    QObject::connect(bb, &QDialogButtonBox::accepted, &dlg, [&] {
        if (confirm && p1->text().size() < 6) {
            err->setText(QObject::tr("Не короче 6 символов"));
            return;
        }
        if (confirm && p1->text() != p2->text()) {
            err->setText(QObject::tr("Пароли не совпадают"));
            return;
        }
        if (p1->text().isEmpty())
            return;
        dlg.accept();
    });
    dlg.setMinimumWidth(420);
    if (dlg.exec() != QDialog::Accepted)
        return false;
    *out = p1->text();
    return true;
}

} // namespace

DevicesPage::DevicesPage(DeviceStore *store, ProbeQueue *probes, QWidget *parent)
    : QWidget(parent), store_(store), probes_(probes)
{
    // ---- Строка инструментов ----
    auto *row = new QWidget;
    row->setObjectName("ToolRow");
    auto *rl = new QHBoxLayout(row);
    rl->setContentsMargins(8, 6, 12, 6);
    rl->setSpacing(4);
    auto *bSearch = toolBtn("scan", tr("Сканер сети"), row);
    bSearch->setToolTip(tr("Найти все камеры и регистраторы в сети"));
    auto *bAdd = toolBtn("add", tr("Добавить"), row);
    auto *bDel = toolBtn("trash", tr("Удалить"), row);
    auto *bImport = toolBtn("import", tr("Импорт"), row);
    auto *bExport = toolBtn("export", tr("Экспорт"), row);
    auto *exportMenu = new QMenu(bExport);
    exportMenu->addAction(tr("Полное дерево (перенос на другой ПК)…"), this, &DevicesPage::exportTree);
    exportMenu->addAction(tr("Таблица CSV…"), this, &DevicesPage::exportCsv);
    bExport->setMenu(exportMenu);
    bExport->setPopupMode(QToolButton::InstantPopup);
    bExport->setToolTip(tr("Полное дерево — группы, устройства и свои имена каналов для переноса на другой компьютер"));
    auto *bProbe = toolBtn("refresh", tr("Опросить"), row);
    bProbe->setToolTip(tr("Заново определить модель, каналы и названия у отмеченных (или всех) устройств"));
    for (auto *b : {bSearch, bAdd, bDel, bImport, bExport, bProbe})
        rl->addWidget(b);
    rl->addSpacing(16);
    groupFilter_ = new QComboBox;
    groupFilter_->setMinimumWidth(170);
    rl->addWidget(groupFilter_);
    search_ = new QLineEdit;
    search_->setPlaceholderText(tr("Поиск: имя, IP, модель, S/N"));
    search_->setClearButtonEnabled(true);
    search_->setMaximumWidth(260);
    rl->addWidget(search_);
    rl->addStretch();
    probeInfo_ = new QLabel;
    probeInfo_->setObjectName("Hint");
    rl->addWidget(probeInfo_);
    rl->addSpacing(16);
    total_ = new QLabel;
    online_ = new QLabel;
    rl->addWidget(total_);
    rl->addSpacing(18);
    rl->addWidget(online_);

    // ---- Таблица ----
    table_ = new QTableWidget(0, ColCount);
    table_->setHorizontalHeaderLabels({QString("      ") + tr("№"), tr("Имя"), tr("IP / домен"), tr("Тип"), tr("Производитель"),
                                       tr("Модель"), tr("Порт"), tr("Каналы"), tr("Статус"), tr("Серийный №"),
                                       tr("Операции")});
    table_->verticalHeader()->setVisible(false);
    table_->verticalHeader()->setDefaultSectionSize(34);
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    table_->setSelectionMode(QAbstractItemView::ExtendedSelection);
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table_->setAlternatingRowColors(true);
    table_->setShowGrid(false);
    table_->setSortingEnabled(true);
    table_->setWordWrap(false);
    auto *h = table_->horizontalHeader();
    h->setHighlightSections(false);
    h->setSectionResizeMode(QHeaderView::Interactive);
    h->setStretchLastSection(false);
    const int widths[ColCount] = {72, 200, 130, 60, 110, 170, 60, 64, 96, 170, 184};
    for (int i = 0; i < ColCount; ++i)
        table_->setColumnWidth(i, widths[i]);
    h->setSectionResizeMode(ColName, QHeaderView::Stretch);

    // Общая галочка в заголовке столбца «№»: отметить / снять все показанные устройства
    headerCheck_ = new QCheckBox(h);
    headerCheck_->setTristate(true);
    headerCheck_->setToolTip(tr("Отметить все / снять все (с учётом фильтра и поиска)"));
    headerCheck_->setCursor(Qt::PointingHandCursor);
    headerCheck_->setStyleSheet("QCheckBox { background: transparent; spacing: 0; }");
    connect(headerCheck_, &QCheckBox::clicked, this, [this] {
        // Частично или ничего не отмечено — отмечаем все; все отмечены — снимаем
        int marked = markedIds().size();
        setAllChecked(marked < table_->rowCount());
    });
    connect(h, &QHeaderView::sectionResized, this, &DevicesPage::placeHeaderCheck);
    connect(h, &QHeaderView::geometriesChanged, this, &DevicesPage::placeHeaderCheck);
    connect(table_->horizontalScrollBar(), &QScrollBar::valueChanged, this, &DevicesPage::placeHeaderCheck);
    connect(table_, &QTableWidget::itemChanged, this, [this](QTableWidgetItem *it) {
        if (it->column() == ColNum)
            updateHeaderCheck();
    });

    auto *lay = new QVBoxLayout(this);
    lay->setContentsMargins(0, 0, 0, 0);
    lay->setSpacing(0);
    lay->addWidget(row);
    auto *wrap = new QWidget;
    auto *wl = new QVBoxLayout(wrap);
    wl->setContentsMargins(10, 10, 10, 10);
    wl->addWidget(table_);
    lay->addWidget(wrap, 1);

    connect(bSearch, &QToolButton::clicked, this, &DevicesPage::openDiscovery);
    connect(bAdd, &QToolButton::clicked, this, [this] { addDevice(groupFilter_->currentData().toString()); });
    connect(bDel, &QToolButton::clicked, this, &DevicesPage::removeChecked);
    connect(bImport, &QToolButton::clicked, this, &DevicesPage::importCsv);
    // bExport — меню (экспорт дерева / CSV), подключено выше
    connect(bProbe, &QToolButton::clicked, this, [this] {
        QVector<QString> ids = checkedIds();
        if (ids.isEmpty())
            for (const auto &d : store_->devices())
                ids.push_back(d.id);
        probes_->enqueue(ids);
    });
    connect(probes_, &ProbeQueue::progress, this, [this](int left) {
        probeInfo_->setText(left > 0 ? tr("Опрос устройств: осталось %1").arg(left) : QString());
    });
    connect(search_, &QLineEdit::textChanged, this, &DevicesPage::rebuild);
    connect(groupFilter_, QOverload<int>::of(&QComboBox::activated), this, &DevicesPage::rebuild);
    connect(table_, &QTableWidget::cellDoubleClicked, this, [this](int r, int) {
        editDevice(table_->item(r, ColNum)->data(IdRole).toString());
    });
    table_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(table_, &QWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
        const int row = table_->rowAt(pos.y());
        auto *ops = row >= 0 ? table_->cellWidget(row, ColOps) : nullptr;
        if (!ops)
            return;
        QMenu menu(table_);
        menu.addActions(ops->actions());
        menu.exec(table_->viewport()->mapToGlobal(pos));
    });
    connect(store_, &DeviceStore::devicesChanged, this, &DevicesPage::rebuild);
    connect(store_, &DeviceStore::onlineChanged, this, [this](const QString &id) {
        updateStatusCell(id);
        updateCounters();
    });
    rebuild();
    QTimer::singleShot(0, this, &DevicesPage::placeHeaderCheck);
}

void DevicesPage::rebuild()
{
    // Фильтр групп
    const QString selGroup = groupFilter_->currentData().toString();
    groupFilter_->blockSignals(true);
    groupFilter_->clear();
    groupFilter_->addItem(tr("Все группы"), QString());
    for (const auto &g : store_->groups())
        groupFilter_->addItem(Theme::icon("folder", QColor("#e0b050")), store_->groupPath(g.id), g.id);
    groupFilter_->setCurrentIndex(std::max(0, groupFilter_->findData(selGroup)));
    groupFilter_->blockSignals(false);

    const QString f = search_->text().trimmed();
    const QString g = groupFilter_->currentData().toString();
    const QVector<QString> inGroup = g.isEmpty() ? QVector<QString>() : store_->devicesInGroup(g, true);

    const auto checked = markedIds();
    table_->setSortingEnabled(false);
    const QSignalBlocker blockItems(table_);
    table_->setRowCount(0);
    int n = 0;
    for (const auto &d : store_->devices()) {
        if (!g.isEmpty() && !inGroup.contains(d.id))
            continue;
        if (!f.isEmpty() && !d.name.contains(f, Qt::CaseInsensitive) && !d.host.contains(f, Qt::CaseInsensitive) &&
            !d.model.contains(f, Qt::CaseInsensitive) && !d.serial.contains(f, Qt::CaseInsensitive))
            continue;
        const int r = table_->rowCount();
        table_->insertRow(r);
        auto *num = new Item(QString::number(++n));
        num->setData(SortRole, n);
        num->setData(IdRole, d.id);
        num->setFlags(num->flags() | Qt::ItemIsUserCheckable);
        num->setCheckState(checked.contains(d.id) ? Qt::Checked : Qt::Unchecked);
        table_->setItem(r, ColNum, num);
        auto *name = new Item(d.name);
        name->setToolTip(store_->groupPath(d.groupId));
        table_->setItem(r, ColName, name);
        auto *host = new Item(d.host);
        QHostAddress a(d.host);
        if (a.protocol() == QAbstractSocket::IPv4Protocol)
            host->setData(SortRole, qlonglong(a.toIPv4Address()));
        table_->setItem(r, ColHost, host);
        table_->setItem(r, ColType, new Item(d.type));
        table_->setItem(r, ColVendor, new Item(VendorProfile::byKey(d.vendor).name.section(' ', 0, 0)));
        table_->setItem(r, ColModel, new Item(d.model.isEmpty() ? "N/A" : d.model));
        table_->setItem(r, ColPort, new Item(QString::number(d.port)));
        auto *ch = new Item(QString::number(d.channels));
        ch->setData(SortRole, d.channels);
        table_->setItem(r, ColChannels, ch);
        table_->setItem(r, ColStatus, new Item);
        table_->setItem(r, ColSerial, new Item(d.serial.isEmpty() ? "N/A" : d.serial));
        for (int c : {ColNum, ColType, ColPort, ColChannels, ColHost, ColModel, ColSerial, ColVendor})
            table_->item(r, c)->setTextAlignment(Qt::AlignCenter);

        // Операции
        auto *ops = new QWidget;
        ops->setContextMenuPolicy(Qt::ActionsContextMenu);
        auto *ol = new QHBoxLayout(ops);
        ol->setContentsMargins(4, 0, 4, 0);
        ol->setSpacing(3);
        const QString id = d.id;
        auto addOperation = [this, ops, ol](const QString &icon, const QString &name, auto handler) {
            auto *action = new QAction(Theme::icon(icon), name, ops);
            connect(action, &QAction::triggered, this, handler);
            ops->addAction(action);
            auto *b = new QToolButton(ops);
            b->setDefaultAction(action);
            b->setToolButtonStyle(Qt::ToolButtonIconOnly);
            b->setIconSize(QSize(22, 22));
            b->setFixedSize(32, 30);
            b->setStyleSheet(QStringLiteral("padding: 2px;"));
            b->setAutoRaise(true);
            ol->addWidget(b);
        };
        addOperation("edit", tr("Изменить…"), [this, id] { editDevice(id); });
        addOperation("info", tr("Свойства…"), [this, id] { DevicePropertiesDialog::showFor(store_, id, true, this); });
        addOperation("web", tr("Веб-интерфейс устройства"), [this, id] {
            if (const DeviceInfo *x = store_->device(id))
                QDesktopServices::openUrl(QUrl(QString("http://%1:%2/").arg(x->host).arg(x->httpPort)));
        });
        addOperation("refresh", tr("Определить модель и каналы"), [this, id] { probes_->enqueue({id}); });
        addOperation("trash", tr("Удалить…"), [this, id] {
            const DeviceInfo *x = store_->device(id);
            if (x && QMessageBox::question(this, tr("Удаление"), tr("Удалить устройство «%1»?").arg(x->name)) ==
                         QMessageBox::Yes)
                store_->removeDevices({id});
        });
        ol->addStretch();
        table_->setCellWidget(r, ColOps, ops);
        updateStatusCell(d.id);
    }
    table_->setSortingEnabled(true);
    updateHeaderCheck();
}

void DevicesPage::updateStatusCell(const QString &deviceId)
{
    for (int r = 0; r < table_->rowCount(); ++r) {
        if (table_->item(r, ColNum)->data(IdRole).toString() != deviceId)
            continue;
        QTableWidgetItem *it = table_->item(r, ColStatus);
        const auto st = store_->online(deviceId);
        if (st == DeviceStore::Online::Online) {
            it->setText(tr("Онлайн"));
            it->setIcon(Theme::icon("dot", Theme::kOnline));
            it->setForeground(Theme::kText);
        } else if (st == DeviceStore::Online::Offline) {
            it->setText(tr("Оффлайн"));
            it->setIcon(Theme::icon("dot", Theme::kOffline));
            it->setForeground(Theme::kTextDim);
        } else {
            it->setText(tr("Проверка…"));
            it->setIcon(QIcon());
            it->setForeground(Theme::kTextDim);
        }
        it->setData(SortRole, int(st));
        return;
    }
}

QVector<QString> DevicesPage::markedIds() const
{
    QVector<QString> ids;
    for (int r = 0; r < table_->rowCount(); ++r) {
        QTableWidgetItem *it = table_->item(r, ColNum);
        if (it && it->checkState() == Qt::Checked)
            ids.push_back(it->data(IdRole).toString());
    }
    return ids;
}

void DevicesPage::setAllChecked(bool on)
{
    {
        const QSignalBlocker block(table_);
        for (int r = 0; r < table_->rowCount(); ++r)
            if (QTableWidgetItem *it = table_->item(r, ColNum))
                it->setCheckState(on ? Qt::Checked : Qt::Unchecked);
    }
    table_->viewport()->update();
    updateHeaderCheck();
}

void DevicesPage::updateHeaderCheck()
{
    const int n = table_->rowCount(), marked = markedIds().size();
    const QSignalBlocker block(headerCheck_);
    headerCheck_->setCheckState(marked == 0 ? Qt::Unchecked : marked == n ? Qt::Checked : Qt::PartiallyChecked);
    headerCheck_->setEnabled(n > 0);
    updateCounters();
}

void DevicesPage::placeHeaderCheck()
{
    QHeaderView *h = table_->horizontalHeader();
    const QSize s = headerCheck_->sizeHint();
    headerCheck_->setGeometry(h->sectionViewportPosition(ColNum) + 7, (h->height() - s.height()) / 2, s.width(), s.height());
    headerCheck_->setVisible(!h->isSectionHidden(ColNum));
}

void DevicesPage::updateCounters()
{
    const int marked = markedIds().size();
    total_->setText(tr("Все устройства: <b style='color:white'>%1</b>").arg(store_->devices().size()) +
                    (marked ? tr("  ·  отмечено: <b style='color:white'>%1</b>").arg(marked) : QString()));
    online_->setText(tr("Онлайн: <b style='color:#2ecc40'>%1</b>").arg(store_->onlineCount()));
}

QVector<QString> DevicesPage::checkedIds() const
{
    QVector<QString> ids;
    for (int r = 0; r < table_->rowCount(); ++r) {
        QTableWidgetItem *it = table_->item(r, ColNum);
        if (it && (it->checkState() == Qt::Checked || table_->selectionModel()->isRowSelected(r, QModelIndex())))
            ids.push_back(it->data(IdRole).toString());
    }
    return ids;
}

void DevicesPage::removeChecked()
{
    const auto ids = checkedIds();
    if (ids.isEmpty()) {
        QMessageBox::information(this, tr("Удаление"), tr("Отметьте или выделите устройства для удаления."));
        return;
    }
    if (QMessageBox::question(this, tr("Удаление"), tr("Удалить устройств: %1?").arg(ids.size())) == QMessageBox::Yes)
        store_->removeDevices(ids);
}

void DevicesPage::addDevice(const QString &groupId)
{
    DeviceInfo d;
    d.groupId = groupId;
    DeviceDialog dlg(store_, d, true, this);
    connect(&dlg, &DeviceDialog::saveAndContinue, this, [this](const DeviceInfo &x) { store_->addDevice(x); });
    if (dlg.exec() == QDialog::Accepted)
        store_->addDevice(dlg.device());
}

void DevicesPage::editDevice(const QString &id)
{
    const DeviceInfo *d = store_->device(id);
    if (!d)
        return;
    DeviceDialog dlg(store_, *d, false, this);
    if (dlg.exec() == QDialog::Accepted)
        store_->updateDevice(dlg.device());
}

void DevicesPage::openDiscovery()
{
    DiscoveryDialog dlg(store_, probes_, this);
    dlg.exec();
}

// ---------------- CSV ----------------

// Пароли в файл открытым текстом не пишутся никогда: либо без паролей, либо зашифрованы паролем файла
static const QStringList kCsvHeader = {"name", "host", "vendor", "type", "port", "rtsp_port", "http_port",
                                       "user", "password_enc", "channels", "group"};

void DevicesPage::exportCsv()
{
    const QString path = QFileDialog::getSaveFileName(this, tr("Экспорт устройств"), "devices.csv", "CSV (*.csv)");
    if (path.isEmpty())
        return;
    QMessageBox box(QMessageBox::Question, tr("Экспорт"),
                    tr("Пароли устройств открытым текстом в файл не записываются.\n\n"
                       "«Без паролей» — после импорта пароли нужно будет ввести заново.\n"
                       "«Зашифровать» — пароли сохраняются зашифрованными (AES-256), "
                       "при импорте программа спросит пароль файла."),
                    QMessageBox::NoButton, this);
    QPushButton *bNo = box.addButton(tr("Без паролей"), QMessageBox::AcceptRole);
    QPushButton *bEnc = box.addButton(tr("Зашифровать паролем…"), QMessageBox::ActionRole);
    box.addButton(QMessageBox::Cancel);
    box.setDefaultButton(bNo);
    box.exec();
    if (box.clickedButton() != bNo && box.clickedButton() != bEnc)
        return;
    Crypto::PassKey key;
    if (box.clickedButton() == bEnc) {
        QString phrase;
        if (!askPassphrase(this, tr("Пароль файла"),
                           tr("Придумайте пароль для файла экспорта. Без него пароли устройств из файла не восстановить."),
                           true, &phrase))
            return;
        QApplication::setOverrideCursor(Qt::WaitCursor);
        key = Crypto::deriveKey(phrase);
        QApplication::restoreOverrideCursor();
    }
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        QMessageBox::warning(this, tr("Экспорт"), f.errorString());
        return;
    }
    QTextStream out(&f);
    out.setCodec("UTF-8");
    out.setGenerateByteOrderMark(true); // чтобы Excel открыл кириллицу
    out << kCsvHeader.join(';') << "\r\n";
    for (const auto &d : store_->devices()) {
        const QString group = d.groupId.isEmpty() ? QString() : store_->groupPath(d.groupId);
        QStringList row = {d.name, d.host, d.vendor, d.type, QString::number(d.port), QString::number(d.rtspPort),
                           QString::number(d.httpPort), d.user,
                           key.key.isEmpty() ? QString() : Crypto::seal(d.password, key),
                           QString::number(d.channels), group};
        for (auto &x : row)
            x = csvEscape(x);
        out << row.join(';') << "\r\n";
    }
}

// Полное дерево (группы, устройства со своими именами каналов, виды) — для переноса на другой компьютер
void DevicesPage::exportTree()
{
    const QString path = QFileDialog::getSaveFileName(this, tr("Экспорт дерева"), "dnocam-devices.dnocam",
                                                      tr("Дерево DNO.CAM (*.dnocam)"));
    if (path.isEmpty())
        return;
    QMessageBox box(QMessageBox::Question, tr("Экспорт дерева"),
                    tr("Сохранить всё дерево: группы, устройства, свои названия каналов и виды — для переноса "
                       "на другой компьютер.\n\n"
                       "Пароли устройств открытым текстом в файл не пишутся.\n"
                       "«С паролями» — пароли сохраняются зашифрованными, при импорте программа спросит пароль файла.\n"
                       "«Без паролей» — на другом компьютере пароли нужно будет ввести заново."),
                    QMessageBox::NoButton, this);
    QPushButton *bEnc = box.addButton(tr("С паролями…"), QMessageBox::AcceptRole);
    QPushButton *bNo = box.addButton(tr("Без паролей"), QMessageBox::ActionRole);
    box.addButton(QMessageBox::Cancel);
    box.setDefaultButton(bEnc);
    box.exec();
    if (box.clickedButton() != bEnc && box.clickedButton() != bNo)
        return;
    QString phrase;
    if (box.clickedButton() == bEnc) {
        if (!askPassphrase(this, tr("Пароль файла"),
                           tr("Придумайте пароль для файла переноса. Без него пароли устройств из файла не восстановить."),
                           true, &phrase))
            return;
    }
    QApplication::setOverrideCursor(Qt::WaitCursor);
    const QByteArray data = store_->exportTree(phrase);
    QApplication::restoreOverrideCursor();
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly) || f.write(data) != data.size() || !f.commit()) {
        QMessageBox::warning(this, tr("Экспорт дерева"), tr("Не удалось записать файл."));
        return;
    }
    QMessageBox::information(this, tr("Экспорт дерева"),
                             tr("Дерево сохранено: устройств %1, групп %2.\n\n"
                                "На другом компьютере: «Устройства» → «Импорт» → выберите этот файл.")
                                 .arg(store_->devices().size())
                                 .arg(store_->groups().size()));
}

// Полное дерево DNO.CAM (.dnocam): импорт с сохранением групп, своих имён каналов и видов
void DevicesPage::importTreeFile(DeviceStore *store, QWidget *parent, const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        QMessageBox::warning(parent, QObject::tr("Импорт дерева"), f.errorString());
        return;
    }
    const QByteArray data = f.readAll();
    // Если в файле есть зашифрованные пароли — спрашиваем пароль файла (до 3 попыток); «Отмена» — без паролей
    QString phrase;
    if (DeviceStore::treeHasPasswords(data)) {
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (!askPassphrase(parent, QObject::tr("Пароль файла"),
                               attempt == 0 ? QObject::tr("Пароли устройств в файле зашифрованы. Введите пароль файла "
                                                          "(«Отмена» — импортировать без паролей).")
                                            : QObject::tr("Неверный пароль файла. Попробуйте ещё раз."),
                               false, &phrase)) {
                phrase.clear(); // без паролей
                break;
            }
            bool wrong = false;
            DeviceStore::ImportStat probe;
            QString e;
            QApplication::setOverrideCursor(Qt::WaitCursor);
            const bool okTry = store->importTree(data, phrase, &probe, &wrong, &e);
            QApplication::restoreOverrideCursor();
            if (okTry) {
                QString t = QObject::tr("Добавлено устройств: %1, групп: %2, видов: %3.")
                                .arg(probe.devices).arg(probe.groups).arg(probe.views);
                if (probe.skipped)
                    t += QObject::tr("\nУже были (пропущены): %1.").arg(probe.skipped);
                if (probe.noPass)
                    t += QObject::tr("\nБез пароля (введите вручную): %1.").arg(probe.noPass);
                QMessageBox::information(parent, QObject::tr("Импорт дерева"), t);
                return;
            }
            if (!wrong) { // не из-за пароля — ошибка файла
                QMessageBox::warning(parent, QObject::tr("Импорт дерева"),
                                     e.isEmpty() ? QObject::tr("Не удалось прочитать файл.") : e);
                return;
            }
        }
    }
    QString err;
    DeviceStore::ImportStat st;
    bool wrong = false;
    const bool ok = store->importTree(data, phrase, &st, &wrong, &err); // phrase здесь пуст → без паролей
    if (!ok) {
        QMessageBox::warning(parent, QObject::tr("Импорт дерева"),
                             err.isEmpty() ? QObject::tr("Не удалось прочитать файл.") : err);
        return;
    }
    QString text = QObject::tr("Добавлено устройств: %1, групп: %2, видов: %3.").arg(st.devices).arg(st.groups).arg(st.views);
    if (st.skipped)
        text += QObject::tr("\nУже были (пропущены): %1.").arg(st.skipped);
    if (st.noPass)
        text += QObject::tr("\nБез пароля (введите вручную): %1.").arg(st.noPass);
    QMessageBox::information(parent, QObject::tr("Импорт дерева"), text);
}

// Таблица-заявка ЕЦХД (XML Excel 2003 или CSV с колонкой «Ссылка на видеотрансляцию»)
static void importEchd(DeviceStore *store, QWidget *parent, const QString &path)
{
    QString err;
    const auto rows = EchdImport::readTable(path, &err);
    const EchdImport::Plan plan = rows.isEmpty() ? EchdImport::Plan() : EchdImport::build(rows, &err);
    if (plan.devices.isEmpty()) {
        QMessageBox::warning(parent, QObject::tr("Импорт таблицы"),
                             err.isEmpty() ? QObject::tr("В таблице не найдено камер со ссылкой на поток.") : err);
        return;
    }
    // Уже добавленные (тот же сервер и тот же адрес потока) — пропускаем
    QVector<int> todo;
    QStringList lines;
    int skipped = 0;
    for (int i = 0; i < plan.devices.size(); ++i) {
        const DeviceInfo &d = plan.devices[i];
        const bool exists = std::any_of(store->devices().begin(), store->devices().end(), [&](const DeviceInfo &x) {
            return x.host == d.host && x.vendor == "custom" && x.customMain == d.customMain;
        });
        if (exists) {
            ++skipped;
            continue;
        }
        todo << i;
        if (lines.size() < 12)
            lines << QObject::tr("• %1 — %2").arg(d.name, d.channels > 1 ? QObject::tr("%1 каналов").arg(d.channels)
                                                                          : maskedUrl(d.customMain));
    }
    if (todo.size() > lines.size())
        lines << QObject::tr("… и ещё %1").arg(todo.size() - lines.size());
    QString text = QObject::tr("Камер в таблице: %1.").arg(plan.cameras);
    if (plan.noUrl)
        text += QObject::tr("\nБез ссылки на поток (пропущены): %1.").arg(plan.noUrl);
    if (skipped)
        text += QObject::tr("\nУже добавлены: %1.").arg(skipped);
    if (todo.isEmpty()) {
        QMessageBox::information(parent, QObject::tr("Импорт таблицы"), text + QObject::tr("\n\nДобавлять нечего."));
        return;
    }
    text += QObject::tr("\n\nБудет добавлено устройств: %1\n%2\n\nИмена каналов — из колонок «Имя камеры» и «Описание зоны обзора». "
                        "Пароли сохраняются зашифрованными. Добавить?")
                .arg(todo.size())
                .arg(lines.join('\n'));
    if (QMessageBox::question(parent, QObject::tr("Импорт таблицы ЕЦХД"), text) != QMessageBox::Yes)
        return;
    auto groupByPath = [store](const QString &gpath) -> QString {
        QString parentId;
        for (QString part : gpath.split('/', Qt::SkipEmptyParts)) {
            part = part.trimmed();
            QString found;
            for (const auto &g : store->groups())
                if (g.parentId == parentId && g.name == part)
                    found = g.id;
            parentId = found.isEmpty() ? store->addGroup(part, parentId) : found;
        }
        return parentId;
    };
    int channels = 0;
    for (int i : todo) {
        DeviceInfo d = plan.devices[i];
        if (!plan.groups[i].isEmpty())
            d.groupId = groupByPath(plan.groups[i]);
        store->addDevice(d);
        channels += d.channels;
    }
    QMessageBox::information(parent, QObject::tr("Импорт таблицы ЕЦХД"),
                             QObject::tr("Добавлено устройств: %1, камер: %2.\n\n"
                                         "Чтобы вести свой архив этих камер (как ЕЦХД), добавьте их в задание записи: "
                                         "Настройки → «Сервер записи».")
                                 .arg(todo.size())
                                 .arg(channels));
}

void DevicesPage::importCsv()
{
    const QString path = QFileDialog::getOpenFileName(this, tr("Импорт устройств"), QString(),
                                                      tr("Все (*.dnocam *.csv *.txt *.xml);;Дерево DNO.CAM (*.dnocam);;"
                                                         "CSV (*.csv *.txt);;XML-таблица Excel / заявка ЕЦХД (*.xml)"));
    if (path.isEmpty())
        return;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        QMessageBox::warning(this, tr("Импорт"), f.errorString());
        return;
    }
    // Полное дерево DNO.CAM: по расширению или по маркеру. Маркер «dnocamTree» в JSON идёт после массива устройств
    // (ключи сортируются по алфавиту), поэтому при сотне камер peek его не достаёт — надёжнее расширение.
    if (path.endsWith(".dnocam", Qt::CaseInsensitive) || DeviceStore::looksLikeTree(f.peek(2048))) {
        f.close();
        importTreeFile(store_, this, path);
        return;
    }
    if (EchdImport::looksLike(f.peek(8192))) { // заявка ЕЦХД и подобные таблицы с адресами потоков
        f.close();
        importEchd(store_, this, path);
        return;
    }
    QTextStream in(&f);
    in.setCodec("UTF-8");
    QStringList lines;
    while (!in.atEnd()) {
        const QString l = in.readLine();
        if (!l.trimmed().isEmpty())
            lines << l;
    }
    if (lines.isEmpty())
        return;
    const QChar sep = lines.first().count(';') >= lines.first().count(',') ? ';' : ',';
    QStringList header = csvSplit(lines.first(), sep);
    for (auto &h : header)
        h = h.trimmed().toLower().remove(QChar(0xFEFF));
    const bool hasHeader = header.contains("host") || header.contains("ip");
    auto col = [&](const QStringList &row, const QString &name, int def) -> QString {
        int i = hasHeader ? header.indexOf(name) : def;
        if (name == "host" && i < 0)
            i = header.indexOf("ip");
        return (i >= 0 && i < row.size()) ? row[i].trimmed() : QString();
    };

    // Группа по пути «А / Б» — создаём при необходимости
    auto groupByPath = [this](const QString &path) -> QString {
        QString parent;
        for (QString part : path.split('/', Qt::SkipEmptyParts)) {
            part = part.trimmed();
            QString found;
            for (const auto &g : store_->groups())
                if (g.parentId == parent && g.name == part)
                    found = g.id;
            parent = found.isEmpty() ? store_->addGroup(part, parent) : found;
        }
        return parent;
    };

    // Зашифрованные пароли (экспорт этой программы): спрашиваем пароль файла и проверяем на первой записи
    QString phrase, sample;
    bool decryptOk = false;
    QHash<QByteArray, QByteArray> keyCache;
    for (int i = hasHeader ? 1 : 0; i < lines.size() && sample.isEmpty(); ++i) {
        const QString v = col(csvSplit(lines[i], sep), "password_enc", -1);
        if (Crypto::isSealed(v))
            sample = v;
    }
    for (int attempt = 0; !sample.isEmpty() && attempt < 3 && !decryptOk; ++attempt) {
        if (!askPassphrase(this, tr("Пароль файла"),
                           attempt == 0 ? tr("Пароли устройств в файле зашифрованы. Введите пароль файла "
                                             "(«Отмена» — импорт без паролей).")
                                        : tr("Неверный пароль файла. Попробуйте ещё раз."),
                           false, &phrase))
            break;
        QApplication::setOverrideCursor(Qt::WaitCursor);
        Crypto::unseal(sample, phrase, &decryptOk, &keyCache);
        QApplication::restoreOverrideCursor();
    }

    QVector<QString> added;
    int skipped = 0, noPass = 0;
    for (int i = hasHeader ? 1 : 0; i < lines.size(); ++i) {
        const QStringList row = csvSplit(lines[i], sep);
        DeviceInfo d;
        d.host = col(row, "host", 1);
        if (d.host.isEmpty())
            continue;
        if (store_->deviceByHost(d.host)) {
            ++skipped;
            continue;
        }
        d.name = col(row, "name", 0);
        QString v = col(row, "vendor", 2).toLower();
        if (!v.isEmpty()) {
            for (const auto &p : VendorProfile::all())
                if (p.key == v || p.name.toLower().startsWith(v))
                    v = p.key;
            d.vendor = VendorProfile::byKey(v).key;
        }
        const VendorProfile &p = VendorProfile::byKey(d.vendor);
        d.type = col(row, "type", 3).toUpper();
        if (d.type.isEmpty())
            d.type = "IPC";
        d.port = col(row, "port", 4).toInt();
        if (!d.port)
            d.port = p.servicePort;
        d.rtspPort = col(row, "rtsp_port", 5).toInt();
        if (!d.rtspPort)
            d.rtspPort = p.rtspPort;
        d.httpPort = col(row, "http_port", 6).toInt();
        if (!d.httpPort)
            d.httpPort = 80;
        d.user = col(row, "user", 7);
        if (d.user.isEmpty())
            d.user = "admin";
        d.password = hasHeader ? col(row, "password", -1) : col(row, "password", 8); // таблица, составленная вручную
        const QString enc = col(row, "password_enc", -1);
        if (!enc.isEmpty()) {
            bool ok = false;
            d.password = decryptOk ? Crypto::unseal(enc, phrase, &ok, &keyCache) : QString();
            if (!ok)
                ++noPass;
        }
        d.channels = std::max(1, col(row, "channels", 9).toInt());
        const QString group = col(row, "group", 10);
        if (!group.isEmpty())
            d.groupId = groupByPath(group);
        added.push_back(store_->addDevice(d));
    }
    const auto ans = QMessageBox::question(
        this, tr("Импорт"),
        tr("Добавлено устройств: %1, пропущено (уже есть): %2.%3\n\n"
           "Определить модели, каналы и названия каналов автоматически?")
            .arg(added.size())
            .arg(skipped)
            .arg(noPass ? tr("\nБез пароля (введите вручную): %1.").arg(noPass) : QString()));
    if (ans == QMessageBox::Yes)
        probes_->enqueue(added);
}
