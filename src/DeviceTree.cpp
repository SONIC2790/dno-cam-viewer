#include "DeviceTree.h"
#include "DiskHealth.h"

#include <functional>
#include "RecServer.h"

#include <QPainter>
#include <QTimer>
#include "DevicePropertiesDialog.h"
#include "DeviceStore.h"
#include "Theme.h"
#include "VideoGrid.h"

#include <QContextMenuEvent>
#include <QDesktopServices>
#include <QHash>
#include <QHeaderView>
#include <QInputDialog>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QUrl>

#include <algorithm>

DeviceTree::DeviceTree(DeviceStore *store, QWidget *parent) : QTreeWidget(parent), store_(store)
{
    setHeaderHidden(true);
    setSelectionMode(QAbstractItemView::ExtendedSelection);
    setDragEnabled(true);
    setAcceptDrops(true);
    setDropIndicatorShown(true);
    setDragDropMode(QAbstractItemView::DragDrop);
    setDefaultDropAction(Qt::MoveAction);
    setExpandsOnDoubleClick(false);
    setIndentation(14);
    setIconSize(QSize(18, 18));
    setAnimated(true);

    connect(store_, &DeviceStore::devicesChanged, this, &DeviceTree::rebuild);
    connect(store_, &DeviceStore::accessChanged, this, &DeviceTree::rebuild);
    connect(store_, &DeviceStore::onlineChanged, this, &DeviceTree::updateStatus);
    recTimer_.setInterval(3000);
    connect(&recTimer_, &QTimer::timeout, this, &DeviceTree::refreshRecording);
    recTimer_.start();
    connect(this, &QTreeWidget::itemCollapsed, this, [this](QTreeWidgetItem *it) {
        if (rebuilding_)
            return;
        const QString id = it->data(0, IdRole).toString();
        expanded_.remove(id);
    });
    connect(this, &QTreeWidget::itemExpanded, this, [this](QTreeWidgetItem *it) {
        if (rebuilding_)
            return;
        const QString id = it->data(0, IdRole).toString();
        expanded_.insert(id);
    });
    connect(this, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem *it) {
        const int type = it->data(0, TypeRole).toInt();
        const QString id = it->data(0, IdRole).toString();
        if (type == ChannelType)
            emit showChannels({id});
        else if (type == DeviceType)
            emit showChannels(store_->channelsOfDevice(id));
        else
            it->setExpanded(!it->isExpanded());
    });
    rebuild();
}

QTreeWidgetItem *DeviceTree::deviceItem(const QString &id) const
{
    for (QTreeWidgetItemIterator it(const_cast<DeviceTree *>(this)); *it; ++it)
        if ((*it)->data(0, TypeRole).toInt() == DeviceType && (*it)->data(0, IdRole).toString() == id)
            return *it;
    return nullptr;
}

void DeviceTree::updateStatus(const QString &deviceId)
{
    QTreeWidgetItem *it = deviceItem(deviceId);
    const DeviceInfo *d = store_->device(deviceId);
    if (!it || !d)
        return;
    const auto st = store_->online(deviceId);
    const QColor c = st == DeviceStore::Online::Online ? Theme::kOnline
                     : st == DeviceStore::Online::Offline ? Theme::kOffline
                                                          : Theme::kTextDim;
    const bool single = it->childCount() == 0;
    QIcon devIcon = Theme::icon(d->type == "IPC" ? "camera" : "nvr", c);
    // Неисправный диск устройства (фоновая проверка DiskHealth): цветной значок диска и подробности в подсказке
    QString tip = QString("%1\n%2 %3\n%4").arg(d->host, VendorProfile::byKey(d->vendor).name, d->model, d->type);
    if (DiskHealth *dh = store_->remote() ? nullptr : DiskHealth::instance()) {
        const DiskHealth::Problem dp = dh->forDevice(deviceId);
        if (dp.level > 0) {
            devIcon = withDiskBadge(devIcon, dp.level);
            tip += "\n\n" + dp.tooltip();
        }
    }
    if (store_->remote()) tip = store_->remote()->address.authority() + " • " + d->name;
    auto recorded = [this](const QString &id) {
        return store_->remote() ? store_->remote()->recording.contains(id) : RecServer::recordingNow(id);
    };
    it->setToolTip(0, tip);
    it->setIcon(0, single && recorded(channelId(deviceId, d->firstChannel)) ? withRecDot(devIcon) : devIcon);
    it->setForeground(0, st == DeviceStore::Online::Offline ? QBrush(Theme::kOffline) : QBrush(Theme::kText));
    const QIcon chIcon = Theme::icon("camera", st == DeviceStore::Online::Offline ? Theme::kOffline : Theme::kAccent);
    for (int i = 0; i < it->childCount(); ++i) {
        QTreeWidgetItem *ch = it->child(i);
        ch->setIcon(0, recorded(ch->data(0, IdRole).toString()) ? withRecDot(chIcon) : chIcon);
    }
}

// Значок с цветным диском слева сверху: 1 — предупреждение (жёлтый), 2 — неисправность (красный)
QIcon DeviceTree::withDiskBadge(const QIcon &base, int level)
{
    QPixmap pm = base.pixmap(QSize(36, 36));
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(20, 22, 25));
    p.drawRoundedRect(QRectF(0, 0, 20, 18), 3, 3);
    Theme::paintIcon(p, "hdd", level >= 2 ? QColor(240, 70, 60) : QColor(245, 185, 50), QRectF(0, -1, 20, 20));
    return QIcon(pm);
}

// Значок с красной точкой — камеру сейчас пишет служба записи
QIcon DeviceTree::withRecDot(const QIcon &base)
{
    QPixmap pm = base.pixmap(QSize(36, 36));
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(QPen(QColor(20, 22, 25), 2.5));
    p.setBrush(QColor(240, 60, 50));
    p.drawEllipse(QPointF(pm.width() - 8.5, pm.height() - 8.5), 7.5, 7.5);
    return QIcon(pm);
}

void DeviceTree::refreshDisks()
{
    for (const auto &d : store_->devices())
        updateStatus(d.id);
}

void DeviceTree::refreshRecording()
{
    if (store_->remote()) return;
    // Меняем значки только если набор пишущихся камер изменился (не дёргаем дерево каждые 4 с)
    QStringList now;
    if (RecServer *rs = RecServer::instance())
        for (const auto &d : store_->devices())
            for (int ch = d.firstChannel; ch < d.firstChannel + std::max(1, d.channels); ++ch)
                if (rs->isRecording(channelId(d.id, ch)))
                    now << channelId(d.id, ch);
    if (now == recShown_)
        return;
    recShown_ = now;
    for (const auto &d : store_->devices())
        updateStatus(d.id);
}

void DeviceTree::rebuild()
{
    rebuilding_ = true;
    clear();
    const QIcon groupIcon = Theme::icon("folder", QColor("#e0b050"));

    QHash<QString, QTreeWidgetItem *> groupItems;
    QVector<GroupInfo> pending = store_->groups();
    std::sort(pending.begin(), pending.end(),
              [](const GroupInfo &a, const GroupInfo &b) { return a.name.localeAwareCompare(b.name) < 0; });
    for (int pass = 0; pass < 64 && !pending.isEmpty(); ++pass) {
        QVector<GroupInfo> rest;
        for (const auto &g : pending) {
            QTreeWidgetItem *parent = g.parentId.isEmpty() ? nullptr : groupItems.value(g.parentId);
            if (!g.parentId.isEmpty() && !parent) {
                rest.push_back(g);
                continue;
            }
            auto *it = parent ? new QTreeWidgetItem(parent) : new QTreeWidgetItem(this);
            it->setText(0, g.name);
            it->setIcon(0, groupIcon);
            it->setData(0, TypeRole, GroupType);
            it->setData(0, IdRole, g.id);
            it->setFlags(it->flags() | Qt::ItemIsDragEnabled | Qt::ItemIsDropEnabled);
            groupItems.insert(g.id, it);
        }
        if (rest.size() == pending.size())
            for (auto &g : rest)
                g.parentId.clear();
        pending = rest;
    }

    QVector<DeviceInfo> devs = store_->devices();
    std::sort(devs.begin(), devs.end(),
              [](const DeviceInfo &a, const DeviceInfo &b) { return a.name.localeAwareCompare(b.name) < 0; });
    bool restricted = false; // вошедшему пользователю видны не все каналы
    for (const auto &d : devs) {
        const bool devMatch = filter_.isEmpty() || d.name.contains(filter_, Qt::CaseInsensitive) ||
                              d.host.contains(filter_, Qt::CaseInsensitive) ||
                              d.model.contains(filter_, Qt::CaseInsensitive);
        QVector<int> chans;
        int allowed = 0; // каналов, доступных вошедшему пользователю
        for (int i = 0; i < d.channels; ++i) {
            const int ch = d.firstChannel + i;
            if (!store_->visible(channelId(d.id, ch)))
                continue;
            ++allowed;
            if (devMatch || channelName(d, ch).contains(filter_, Qt::CaseInsensitive))
                chans.push_back(ch);
        }
        if (allowed < d.channels)
            restricted = true;
        if (allowed == 0 && d.channels > 0)
            continue; // устройство без доступных каналов не показываем
        if (!devMatch && chans.isEmpty())
            continue;

        QTreeWidgetItem *parent = groupItems.value(d.groupId);
        auto *it = parent ? new QTreeWidgetItem(parent) : new QTreeWidgetItem(this);
        it->setText(0, d.channels > 1 ? QString("%1  (%2)").arg(d.name).arg(allowed) : d.name);
        it->setToolTip(0, QString("%1\n%2 %3\n%4").arg(d.host, VendorProfile::byKey(d.vendor).name, d.model, d.type));
        it->setData(0, TypeRole, DeviceType);
        it->setData(0, IdRole, d.id);
        it->setFlags((it->flags() | Qt::ItemIsDragEnabled) & ~Qt::ItemIsDropEnabled);
        if (d.channels > 1) {
            for (int ch : chans) {
                auto *c = new QTreeWidgetItem(it);
                const QString title = channelTitle(d, ch);
                c->setText(0, title.isEmpty() ? tr("Канал %1").arg(ch) : QString("%1. %2").arg(ch).arg(title));
                if (d.channelAliases.contains(ch)) {
                    const QString onDev = d.channelNames.value(ch);
                    c->setToolTip(0, tr("Своё имя (только на этом компьютере)\nНа устройстве: %1")
                                         .arg(onDev.isEmpty() ? tr("Канал %1").arg(ch) : onDev));
                }
                c->setData(0, TypeRole, ChannelType);
                c->setData(0, IdRole, channelId(d.id, ch));
                c->setFlags((c->flags() | Qt::ItemIsDragEnabled) & ~Qt::ItemIsDropEnabled);
            }
        }
        updateStatus(d.id);
    }

    // Ограниченному пользователю пустые группы не показываем (администратору нужны — раскладывать устройства)
    if (restricted) {
        std::function<bool(QTreeWidgetItem *)> prune = [&](QTreeWidgetItem *g) {
            bool any = false;
            for (int i = g->childCount() - 1; i >= 0; --i) {
                QTreeWidgetItem *c = g->child(i);
                if (c->data(0, TypeRole).toInt() != GroupType || prune(c))
                    any = true;
                else
                    delete c;
            }
            return any;
        };
        for (int i = topLevelItemCount() - 1; i >= 0; --i) {
            QTreeWidgetItem *t = topLevelItem(i);
            if (t->data(0, TypeRole).toInt() == GroupType && !prune(t))
                delete t;
        }
    }

    // При запуске ветки свёрнуты, при обновлении дерева сохраняем выбор пользователя.
    // Поиск временно раскрывает всё найденное.
    for (QTreeWidgetItemIterator it(this); *it; ++it)
        if ((*it)->childCount() > 0) {
            const QString id = (*it)->data(0, IdRole).toString();
            (*it)->setExpanded(!filter_.isEmpty() || expanded_.contains(id));
        }
    rebuilding_ = false;
}

void DeviceTree::setFilter(const QString &text)
{
    filter_ = text.trimmed();
    rebuild();
}

QString DeviceTree::currentGroupId() const
{
    QTreeWidgetItem *it = currentItem();
    while (it && it->data(0, TypeRole).toInt() != GroupType)
        it = it->parent();
    return it ? it->data(0, IdRole).toString() : QString();
}

QStringList DeviceTree::mimeTypes() const { return {VideoGrid::kMimeTree}; }

QMimeData *DeviceTree::mimeData(const QList<QTreeWidgetItem *> items) const
{
    QStringList lines;
    for (auto *it : items) {
        const QString id = it->data(0, IdRole).toString();
        switch (it->data(0, TypeRole).toInt()) {
        case GroupType: lines << "group:" + id; break;
        case DeviceType: lines << "dev:" + id; break;
        case ChannelType: lines << "ch:" + id; break;
        }
    }
    auto *md = new QMimeData;
    md->setData(VideoGrid::kMimeTree, lines.join('\n').toUtf8());
    return md;
}

void DeviceTree::dragEnterEvent(QDragEnterEvent *e)
{
    if (e->source() == this)
        e->acceptProposedAction();
    else
        e->ignore();
}

void DeviceTree::dragMoveEvent(QDragMoveEvent *e)
{
    QTreeWidget::dragMoveEvent(e);
    if (e->source() == this)
        e->acceptProposedAction();
}

void DeviceTree::dropEvent(QDropEvent *e)
{
    if (!editable_) {
        e->ignore();
        return;
    }
    // Перенос устройств и групп в группу под курсором
    QString target;
    QTreeWidgetItem *it = itemAt(e->pos());
    while (it && it->data(0, TypeRole).toInt() != GroupType)
        it = it->parent();
    if (it)
        target = it->data(0, IdRole).toString();
    const QStringList lines =
        QString::fromUtf8(e->mimeData()->data(VideoGrid::kMimeTree)).split('\n', Qt::SkipEmptyParts);
    for (const QString &l : lines) {
        if (l.startsWith("dev:"))
            store_->moveDevice(l.mid(4), target);
        else if (l.startsWith("group:"))
            store_->moveGroup(l.mid(6), target);
    }
    e->setDropAction(Qt::IgnoreAction);
    e->accept();
}

QVector<QString> DeviceTree::selectedChannels() const
{
    QVector<QString> ids;
    auto add = [&ids](const QVector<QString> &l) {
        for (const auto &x : l)
            if (!ids.contains(x))
                ids.push_back(x);
    };
    for (auto *it : selectedItems()) {
        const QString id = it->data(0, IdRole).toString();
        switch (it->data(0, TypeRole).toInt()) {
        case GroupType: add(store_->channelsInGroup(id)); break;
        case DeviceType: add(store_->channelsOfDevice(id)); break;
        case ChannelType: add({id}); break;
        }
    }
    return ids;
}

void DeviceTree::contextMenuEvent(QContextMenuEvent *e)
{
    QTreeWidgetItem *it = itemAt(e->pos());
    if (it && !it->isSelected())
        setCurrentItem(it);
    const int type = it ? it->data(0, TypeRole).toInt() : 0;
    const QString id = it ? it->data(0, IdRole).toString() : QString();
    const QString groupId = currentGroupId();

    QMenu menu(this);
    if (it)
        menu.addAction(Theme::icon("view"), tr("Показать в сетке"), [this] { emit showChannels(selectedChannels()); });
    if (!store_->remote() && (type == DeviceType || type == ChannelType)) {
        const QString devId = type == ChannelType ? it->parent()->data(0, IdRole).toString() : id;
        menu.addAction(Theme::icon("info"), tr("Свойства…"),
                       [this, devId] { DevicePropertiesDialog::showFor(store_, devId, editable_, this); });
    }
    if (type == ChannelType && editable_)
        menu.addAction(Theme::icon("edit"), tr("Переименовать канал (на этом ПК)…\tF2"),
                       [this, id] { DevicePropertiesDialog::renameChannel(store_, id, this); });
    if (!editable_) {
        if (!menu.isEmpty())
            menu.exec(e->globalPos());
        return;
    }
    if (type == DeviceType || type == ChannelType) {
        QString devId = id;
        if (type == ChannelType)
            devId = it->parent()->data(0, IdRole).toString();
        menu.addAction(Theme::icon("edit"), tr("Изменить устройство…"), [this, devId] { emit editDevice(devId); });
        if (const DeviceInfo *d = store_->device(devId)) {
            const QString url = QString("http://%1:%2/").arg(d->host).arg(d->httpPort);
            menu.addAction(Theme::icon("web"), tr("Веб-интерфейс устройства"), [url] { QDesktopServices::openUrl(QUrl(url)); });
        }
    }
    menu.addSeparator();
    menu.addAction(Theme::icon("add"), tr("Добавить устройство…"), [this, groupId] { emit addDevice(groupId); });
    menu.addAction(Theme::icon("folder"), tr("Новая группа…"), [this, groupId] {
        bool ok = false;
        const QString name =
            QInputDialog::getText(this, tr("Новая группа"), tr("Название:"), QLineEdit::Normal, QString(), &ok);
        if (ok && !name.trimmed().isEmpty())
            store_->addGroup(name.trimmed(), groupId);
    });
    if (type == GroupType) {
        menu.addAction(tr("Переименовать группу…"), [this, id, it] {
            bool ok = false;
            const QString name = QInputDialog::getText(this, tr("Переименовать"), tr("Название:"), QLineEdit::Normal,
                                                       it->text(0), &ok);
            if (ok && !name.trimmed().isEmpty())
                store_->renameGroup(id, name.trimmed());
        });
        menu.addAction(Theme::icon("trash"), tr("Удалить группу"), [this, id, it] {
            if (QMessageBox::question(this, tr("Удаление группы"),
                                      tr("Удалить группу «%1»? Устройства останутся и перейдут в родительскую группу.")
                                          .arg(it->text(0))) == QMessageBox::Yes)
                store_->removeGroup(id);
        });
    }
    menu.exec(e->globalPos());
}

void DeviceTree::keyPressEvent(QKeyEvent *e)
{
    QTreeWidgetItem *cur = currentItem();
    if ((e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter) && !selectedItems().isEmpty())
        emit showChannels(selectedChannels());
    else if (e->key() == Qt::Key_F2 && editable_ && cur && cur->data(0, TypeRole).toInt() == ChannelType)
        DevicePropertiesDialog::renameChannel(store_, cur->data(0, IdRole).toString(), this);
    else
        QTreeWidget::keyPressEvent(e);
}
