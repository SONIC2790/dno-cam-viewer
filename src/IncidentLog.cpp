#include "IncidentLog.h"
#include "DeviceStore.h"
#include "RecServer.h"

#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QHeaderView>
#include <QJsonDocument>
#include <QLabel>
#include <QPushButton>
#include <QSettings>
#include <QTableWidget>
#include <QVBoxLayout>

#include <algorithm>

namespace {

constexpr auto kLogKey = "diagnostics/incidentLog";
constexpr int kLimit = 1500;

} // namespace

IncidentLog::IncidentLog(DeviceStore *store, RecServer *server, QObject *parent)
    : QObject(parent), entries_(QJsonDocument::fromJson(QSettings().value(kLogKey).toByteArray()).array())
{
    connect(store, &DeviceStore::onlineChanged, this, [this, store](const QString &id) {
        const auto *device = store->device(id);
        if (!device)
            return;
        const bool offline = store->online(id) == DeviceStore::Online::Offline;
        const bool seen = seenDevices_.contains(id);
        seenDevices_.insert(id);
        if (offline || seen) {
            append(id, device->name, offline ? tr("Видеопорт устройства недоступен") : tr("Связь с устройством восстановлена"));
            save();
        }
    });
    connect(server, &RecServer::changed, this, [this, server] {
        const bool offline = server->state() == RecServer::State::Offline;
        const bool online = server->state() == RecServer::State::Online;
        if ((!offline && !online) || (serviceSeen_ && offline == serviceOffline_))
            return;
        const bool seen = serviceSeen_;
        serviceSeen_ = true;
        serviceOffline_ = offline;
        if (offline || seen) {
            append(QString(), tr("Служба записи"), offline ? tr("Служба записи недоступна") : tr("Связь со службой записи восстановлена"));
            save();
        }
    });
    connect(server, &RecServer::statusUpdated, this, [this, store, server] {
        const auto status = server->status();
        if (status.value("recordingEvents").isArray()) {
            const auto recording = status.value("recordingEvents").toArray();
            if (recording.isEmpty())
                return;
            const QString latest = recording.last().toObject().value("key").toString();
            if (latest == lastRecordingEvent_)
                return;
            lastRecordingEvent_ = latest;

            QSet<QString> seen;
            QVector<QJsonObject> merged;
            for (const auto &value : entries_) {
                const auto event = value.toObject();
                seen.insert(event.value("key").toString());
                merged.append(event);
            }
            for (const auto &value : recording) {
                const auto event = value.toObject();
                const QString key = event.value("key").toString();
                if (!key.isEmpty() && !seen.contains(key)) {
                    seen.insert(key);
                    merged.append(event);
                }
            }
            std::stable_sort(merged.begin(), merged.end(), [](const QJsonObject &a, const QJsonObject &b) {
                return a.value("time").toString() > b.value("time").toString();
            });
            entries_ = {};
            for (int i = 0; i < qMin(kLimit, merged.size()); ++i)
                entries_.append(merged[i]);
            save();
            return;
        }
        bool changed = false;
        const auto cameras = status.value("cams").toArray();
        for (const auto &value : cameras) {
            const auto cam = value.toObject();
            const QString channelId = cam.value("id").toString();
            CameraInfo camera;
            if (!store->channel(channelId, &camera))
                continue;
            const auto *device = store->device(camera.deviceId);
            const QString state = cam.value("state").toString();
            const bool failed = state == "error" || (state == "connecting" && !cam.value("error").toString().isEmpty());
            if (failed && !recordingFailures_.contains(channelId)) {
                recordingFailures_.insert(channelId);
                append(device->id, device->name, tr("%1 — сбой записи").arg(camera.name));
                changed = true;
            } else if (state == "recording" && recordingFailures_.remove(channelId)) {
                append(device->id, device->name, tr("%1 — запись восстановлена").arg(camera.name));
                changed = true;
            }
        }
        if (changed)
            save();
    });
}

void IncidentLog::append(const QString &deviceId, const QString &deviceName, const QString &message)
{
    while (entries_.size() >= kLimit)
        entries_.removeLast();
    entries_.prepend(QJsonObject{{"time", QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)},
                                 {"id", deviceId}, {"name", deviceName}, {"event", message}});
}

void IncidentLog::save()
{
    QSettings().setValue(kLogKey, QJsonDocument(entries_).toJson(QJsonDocument::Compact));
}

void IncidentLog::show(QWidget *parent)
{
    QDialog dialog(parent);
    dialog.setWindowTitle(tr("Журнал сбоев"));
    dialog.resize(780, 470);
    auto *layout = new QVBoxLayout(&dialog);
    auto *filter = new QComboBox(&dialog);
    filter->addItem(tr("Все устройства и служба записи"));
    filter->addItem(tr("Служба записи"), QString());
    auto *label = new QLabel(tr("Устройство"), &dialog);
    label->setBuddy(filter);
    layout->addWidget(label);
    layout->addWidget(filter);

    auto *table = new QTableWidget(0, 3, &dialog);
    table->setHorizontalHeaderLabels({tr("Время"), tr("Устройство"), tr("Событие")});
    table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    table->horizontalHeader()->setStretchLastSection(true);
    table->verticalHeader()->hide();
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    layout->addWidget(table);

    auto *empty = new QLabel(&dialog);
    layout->addWidget(empty);
    const auto refresh = [this, filter, table, empty] {
        for (const auto &value : entries_) {
            const auto event = value.toObject();
            const QString id = event.value("id").toString();
            if (!id.isEmpty() && filter->findData(id) < 0)
                filter->addItem(event.value("name").toString(), id);
        }
        table->setRowCount(0);
        const QString selected = filter->currentData().toString();
        for (const auto &value : entries_) {
            const auto event = value.toObject();
            if (filter->currentIndex() > 0 && selected != event.value("id").toString())
                continue;
            const int row = table->rowCount();
            table->insertRow(row);
            const auto time = QDateTime::fromString(event.value("time").toString(), Qt::ISODateWithMs).toLocalTime();
            table->setItem(row, 0, new QTableWidgetItem(time.toString("dd.MM.yyyy HH:mm:ss")));
            table->setItem(row, 1, new QTableWidgetItem(event.value("name").toString()));
            table->setItem(row, 2, new QTableWidgetItem(event.value("event").toString()));
        }
        empty->setText(table->rowCount() == 0 ? tr("Событий нет") : QString());
        empty->setVisible(table->rowCount() == 0);
    };
    connect(filter, QOverload<int>::of(&QComboBox::currentIndexChanged), &dialog, refresh);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    auto *reload = buttons->addButton(tr("Обновить"), QDialogButtonBox::ActionRole);
    connect(reload, &QPushButton::clicked, &dialog, refresh);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    refresh();
    dialog.exec();
}
