#include "ExportDialog.h"
#include "HikSdk.h"
#include <QTimer>
#include <QUrlQuery>
#include "RecServer.h"
#include "Archive.h"
#include "DeviceStore.h"
#include "Theme.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDateTimeEdit>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QStandardPaths>
#include <QSettings>
#include <QSpinBox>
#include <QTableWidget>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>

namespace {

QString safeName(QString s)
{
    static const QString bad = QStringLiteral("\\/:*?\"<>|");
    for (QChar &c : s)
        if (bad.contains(c) || c.unicode() < 32)
            c = '_';
    s = s.trimmed();
    return s.isEmpty() ? QStringLiteral("camera") : s;
}

bool canWriteTo(const QString &dir)
{
    if (!QDir().mkpath(dir))
        return false;
    QFile f(dir + "/.camviewer_write_test");
    if (!f.open(QIODevice::WriteOnly))
        return false;
    const bool ok = f.write("ok", 2) == 2;
    f.close();
    f.remove();
    return ok;
}

QString defaultExportDir(DeviceStore *store)
{
    const QString pref = store->exportDir();
    if (canWriteTo(pref))
        return pref;
    return QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/" + QObject::tr("Экспорт");
}

// Ориентировочный битрейт результата, бит/с (для оценки размера)
double estimateBitrate(ExportQuality q)
{
    switch (q) {
    case ExportQuality::Good: return 1.6e6;
    case ExportQuality::Strong: return 0.85e6;
    case ExportQuality::Max: return 0.38e6;
    default: return 2.5e6; // оригинал: типичный поток 720p–1080p
    }
}

QString sizeText(double bytes)
{
    if (bytes > 1e9)
        return QObject::tr("%1 ГБ").arg(bytes / 1e9, 0, 'f', 1);
    return QObject::tr("%1 МБ").arg(std::max(1.0, bytes / 1e6), 0, 'f', 0);
}

} // namespace

// ---------------- Диалог параметров ----------------

ExportDialog::ExportDialog(DeviceStore *store, const QVector<QString> &channels, const QVector<QString> &checked,
                           const QDateTime &from, const QDateTime &to, QWidget *parent, Mode mode)
    : QDialog(parent), store_(store), mode_(mode),
      source_(Archive::source()), channels_(channels)
{
    setWindowTitle(mode_ == Mode::Files ? tr("Файлы архива") : tr("Экспорт архива"));
    setWindowFlags(windowFlags() & ~Qt::WindowContextHelpButtonHint);
    setMinimumWidth(mode_ == Mode::Files ? 690 : 560);
    auto *l = new QVBoxLayout(this);
    l->setSpacing(10);

    auto *f = new QFormLayout;
    f->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
    f->setVerticalSpacing(9);

    list_ = new QListWidget;
    list_->setMaximumHeight(130);
    for (const QString &id : channels_) {
        CameraInfo cam;
        if (!store_->visible(id, DeviceStore::Right::Archive) || !store_->channel(id, &cam))
            continue;
        auto *it = new QListWidgetItem(Theme::icon("camera", Theme::kText, 16), cam.name, list_);
        it->setData(Qt::UserRole, id);
        it->setFlags(it->flags() | Qt::ItemIsUserCheckable);
        it->setCheckState(checked.isEmpty() || checked.contains(id) ? Qt::Checked : Qt::Unchecked);
    }
    f->addRow(tr("Каналы:"), list_);

    from_ = new QDateTimeEdit(from, this);
    to_ = new QDateTimeEdit(to, this);
    for (auto *e : {from_, to_}) {
        e->setDisplayFormat("dd.MM.yyyy  HH:mm:ss");
        e->setCalendarPopup(true);
    }
    if (mode_ == Mode::Files) {
        from_->hide();
        to_->hide();
        f->addRow(tr("Дата архива:"), new QLabel(from.date().toString("dd.MM.yyyy")));
    } else {
        auto *range = new QHBoxLayout;
        range->addWidget(from_);
        range->addWidget(new QLabel(QStringLiteral("—")));
        range->addWidget(to_);
        range->addStretch();
        f->addRow(tr("Период:"), range);
    }

    quality_ = new QComboBox;
    quality_->addItem(tr("Оригинал — без сжатия (быстро, без потери качества)"), int(ExportQuality::Original));
    quality_->addItem(tr("Сжатие: хорошее качество (H.264, исходное разрешение)"), int(ExportQuality::Good));
    quality_->addItem(tr("Сильное сжатие (H.264, до 720p)"), int(ExportQuality::Strong));
    quality_->addItem(tr("Максимальное сжатие (H.264, до 480p) — для мессенджеров"), int(ExportQuality::Max));
    f->addRow(tr("Качество:"), quality_);
    qualityHint_ = new QLabel;
    qualityHint_->setObjectName("Hint");
    qualityHint_->setWordWrap(true);
    f->addRow(QString(), qualityHint_);

    format_ = new QComboBox;
    format_->addItem(tr("MP4 (открывается везде)"), "mp4");
    format_->addItem(tr("MKV"), "mkv");
    audio_ = new QCheckBox(tr("Со звуком"));
    audio_->setChecked(true);
    auto *fmtRow = new QHBoxLayout;
    fmtRow->addWidget(format_);
    fmtRow->addSpacing(16);
    fmtRow->addWidget(audio_);
    fmtRow->addStretch();
    f->addRow(tr("Формат:"), fmtRow);

    accelerate_ = new QCheckBox(tr("Ускорять выгрузку, если устройство поддерживает"), this);
    accelerate_->setChecked(true);
    accelerate_->setToolTip(tr("При отказе программа вернётся к воспроизведению. Если скачивание медленнее просмотра, снимите флажок."));
    if (!store_->remote() && source_ == Archive::Source::Device && mode_ == Mode::Period)
        f->addRow(QString(), accelerate_);
    else
        accelerate_->hide();

    if (!store_->remote() && source_ == Archive::Source::Device && mode_ == Mode::Period && !HikSdk::locate().exe.isEmpty()) {
        for (const auto &id : channels_) {
            CameraInfo cam;
            if (!store_->visible(id, DeviceStore::Right::Archive) || !store_->channel(id, &cam))
                continue;
            const auto *device = store_->device(cam.deviceId);
            if (!device || !Archive::usesHikvisionArchive(*device))
                continue;
            hikSdk_ = new QCheckBox(tr("Сначала использовать Hikvision SDK"));
            hikSdk_->setChecked(false);
            hikSdk_->setToolTip(tr("Служебный порт устройства, обычно 8000. Если флажок снят, программа сначала попробует ISAPI. Для SDK нужно свободное место во временной папке Windows."));
            f->addRow(QString(), hikSdk_);
            connect(accelerate_, &QCheckBox::toggled, hikSdk_, &QWidget::setEnabled);
            break;
        }
    }

    if (!store_->remote() && source_ == Archive::Source::Device && mode_ == Mode::Period && !HikSdk::locate(true).exe.isEmpty()) {
        for (const auto &id : channels_) {
            CameraInfo cam;
            if (!store_->visible(id, DeviceStore::Right::Archive) || !store_->channel(id, &cam))
                continue;
            const auto *device = store_->device(cam.deviceId);
            if (!device || device->vendor != "dahua")
                continue;
            dahuaSdk_ = new QCheckBox(tr("Сначала использовать Dahua NetSDK"));
            dahuaSdk_->setToolTip(tr("Скачивание через служебный порт, обычно 37777. Если флажок снят, программа сначала попробует HTTP."));
            f->addRow(QString(), dahuaSdk_);
            connect(accelerate_, &QCheckBox::toggled, dahuaSdk_, &QWidget::setEnabled);
            break;
        }
    }

    dir_ = new QLineEdit(QDir::toNativeSeparators(defaultExportDir(store_)));
    auto *browse = new QToolButton;
    browse->setIcon(Theme::icon("folderopen"));
    browse->setToolTip(tr("Выбрать папку"));
    browse->setAutoRaise(true);
    connect(browse, &QToolButton::clicked, this, [this] {
        const QString d = QFileDialog::getExistingDirectory(this, tr("Папка для экспорта"), dir_->text());
        if (!d.isEmpty())
            dir_->setText(QDir::toNativeSeparators(d));
    });
    auto *dirRow = new QHBoxLayout;
    dirRow->addWidget(dir_, 1);
    dirRow->addWidget(browse);
    f->addRow(tr("Папка:"), dirRow);
    l->addLayout(f);

    estimate_ = new QLabel;
    estimate_->setObjectName("Hint");
    estimate_->setWordWrap(true);
    l->addWidget(estimate_);
    estimate_->setVisible(mode_ == Mode::Period);

    if (source_ == Archive::Source::Device || mode_ == Mode::Files) {
        findFiles_ = new QPushButton(mode_ == Mode::Files ? tr("Обновить список") : tr("Найти файлы архива"));
        connect(findFiles_, &QPushButton::clicked, this, &ExportDialog::findFiles);
        auto *fileRow = new QHBoxLayout;
        fileRow->addWidget(findFiles_);
        fileProtocol_ = new QComboBox;
        fileProtocol_->addItem(tr("Протокол автоматически"), "auto");
        if (!store_->remote())
            fileProtocol_->addItem(tr("DNO.CAM SDK · скачать файл с устройства"), "native");
        fileProtocol_->addItem(tr("Прямая выгрузка HTTP / ISAPI"), "http");
        fileProtocol_->addItem(tr("Воспроизведение RTSP"), "rtsp");
        if (!HikSdk::locate().exe.isEmpty() || !HikSdk::locate(true).exe.isEmpty())
            fileProtocol_->addItem(tr("SDK по времени выбранного файла"), "sdk");
        fileProtocol_->hide();
        fileRow->addWidget(fileProtocol_);
        fileRow->addStretch();
        auto *filePane = new QWidget;
        auto *fileLayout = new QVBoxLayout(filePane);
        fileLayout->setContentsMargins(0, 0, 0, 0);
        fileLayout->addLayout(fileRow);
        fileStatus_ = new QLabel;
        fileStatus_->setWordWrap(true);
        fileLayout->addWidget(fileStatus_);
        files_ = new QListWidget;
        files_->setMinimumHeight(mode_ == Mode::Files ? 220 : 145);
        files_->setVisible(mode_ == Mode::Files);
        fileLayout->addWidget(files_);
        if (mode_ == Mode::Files)
            f->insertRow(2, tr("Файлы:"), filePane);
        else
            l->addWidget(filePane);
        connect(from_, &QDateTimeEdit::dateTimeChanged, this, &ExportDialog::clearFiles);
        connect(to_, &QDateTimeEdit::dateTimeChanged, this, &ExportDialog::clearFiles);
        if (mode_ == Mode::Files) {
            auto *refresh = new QTimer(this);
            refresh->setSingleShot(true);
            refresh->setInterval(250);
            connect(refresh, &QTimer::timeout, this, &ExportDialog::findFiles);
            connect(list_, &QListWidget::itemChanged, this, [this, refresh] {
                clearFiles();
                fileStatus_->setText(tr("Обновляем список файлов…"));
                refresh->start();
            });
            QTimer::singleShot(0, this, &ExportDialog::findFiles);
        } else {
            connect(list_, &QListWidget::itemChanged, this, &ExportDialog::clearFiles);
        }
    }
    auto *bb = new QDialogButtonBox;
    auto *ok = bb->addButton(mode_ == Mode::Files ? tr("Выгрузить выбранные") : tr("Экспортировать"),
                             QDialogButtonBox::AcceptRole);
    if (mode_ == Mode::Files) {
        const auto updateButton = [this, ok] {
            for (int i = 0; i < files_->count(); ++i) {
                if (files_->item(i)->checkState() == Qt::Checked) {
                    ok->setEnabled(true);
                    return;
                }
            }
            ok->setEnabled(false);
        };
        connect(files_, &QListWidget::itemChanged, this, updateButton);
        connect(files_->model(), &QAbstractItemModel::modelReset, this, updateButton);
        updateButton();
    }
    ok->setObjectName("Primary");
    ok->setIcon(Theme::icon("export", Qt::white, 16));
    ok->setDefault(true);
    bb->addButton(tr("Отмена"), QDialogButtonBox::RejectRole);
    connect(bb, &QDialogButtonBox::accepted, this, &ExportDialog::accept);
    connect(bb, &QDialogButtonBox::rejected, this, &QDialog::reject);
    l->addWidget(bb);

    connect(quality_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &ExportDialog::updateEstimate);
    connect(from_, &QDateTimeEdit::dateTimeChanged, this, &ExportDialog::updateEstimate);
    connect(to_, &QDateTimeEdit::dateTimeChanged, this, &ExportDialog::updateEstimate);
    connect(list_, &QListWidget::itemChanged, this, &ExportDialog::updateEstimate);
    updateEstimate();
    Theme::darkTitleBar(this);
}

void ExportDialog::updateEstimate()
{
    const auto q = ExportQuality(quality_->currentData().toInt());
    switch (q) {
    case ExportQuality::Original:
        qualityHint_->setText(tr("H.264 и H.265 копируются без перекодирования. Скорость зависит от устройства и сети."));
        break;
    case ExportQuality::Good:
        qualityHint_->setText(tr("Файл в 1,5–3 раза меньше. Сжатие на видеокарте, если есть (кодеры: %1).")
                                  .arg(ExportJob::encoderSummary()));
        break;
    case ExportQuality::Strong:
        qualityHint_->setText(tr("Удобно для отправки по почте. Разрешение не выше 1280×720."));
        break;
    case ExportQuality::Max:
        qualityHint_->setText(tr("Самый маленький файл: не выше 854×480, детали хуже."));
        break;
    }
    int n = 0;
    for (int i = 0; i < list_->count(); ++i)
        if (list_->item(i)->checkState() == Qt::Checked)
            ++n;
    const qint64 secs = from_->dateTime().secsTo(to_->dateTime());
    if (secs <= 0) {
        estimate_->setText(tr("<span style='color:#e74c3c'>Конец периода должен быть позже начала.</span>"));
        return;
    }
    const double bytes = estimateBitrate(q) * secs / 8.0;
    estimate_->setText(tr("Длительность: %1 · каналов: %2 · примерный размер: %3 на канал")
                           .arg(QTime(0, 0).addSecs(int(std::min<qint64>(secs, 86399))).toString("HH:mm:ss"))
                           .arg(n)
                           .arg((q == ExportQuality::Original ? QStringLiteral("~") : QString()) + sizeText(bytes)));
}

void ExportDialog::clearFiles()
{
    if (fileSearch_) {
        fileSearch_->disconnect(this);
        fileSearch_->cancel();
        fileSearch_->deleteLater();
        fileSearch_ = nullptr;
    }
    archiveFiles_.clear();
    fileChannels_.clear();
    fileErrors_.clear();
    files_->clear();
    files_->setVisible(mode_ == Mode::Files);
    fileProtocol_->hide();
    fileStatus_->clear();
    findFiles_->setEnabled(true);
}

void ExportDialog::findFiles()
{
    clearFiles();
    if (from_->dateTime().secsTo(to_->dateTime()) <= 0 || (mode_ == Mode::Period && from_->dateTime().secsTo(to_->dateTime()) > 86400)) {
        fileStatus_->setText(tr("Выберите период до 24 часов."));
        return;
    }
    for (int i = 0; i < list_->count(); ++i) {
        const auto *item = list_->item(i);
        CameraInfo cam;
        const QString id = item->data(Qt::UserRole).toString();
        if (item->checkState() != Qt::Checked || !store_->channel(id, &cam))
            continue;
        const auto *device = store_->device(cam.deviceId);
        if (device && (store_->remote() || Archive::supportsFileList(*device, source_)))
            fileChannels_.push_back(id);
    }
    if (fileChannels_.isEmpty()) {
        fileStatus_->setText(tr("Отметьте каналы с доступным архивом."));
        return;
    }
    findFiles_->setEnabled(false);
    fileStatus_->setText(tr("Запрашиваем список файлов…"));
    findNextChannel();
}

void ExportDialog::findNextChannel()
{
    if (fileChannels_.isEmpty()) {
        findFiles_->setEnabled(true);
        bool nativeOptions = source_ == Archive::Source::Device && !archiveFiles_.isEmpty();
        for (const auto &entry : archiveFiles_) {
            CameraInfo camera;
            const auto *device = store_->channel(entry.channelId, &camera) ? store_->device(camera.deviceId) : nullptr;
            if (entry.file.interval || !device || (device->vendor != "dahua" && !Archive::usesHikvisionArchive(*device)))
                nativeOptions = false;
        }
        fileProtocol_->setVisible(nativeOptions);
        files_->setVisible(mode_ == Mode::Files || !archiveFiles_.isEmpty());
        const QString status = archiveFiles_.isEmpty() ? tr("Записи за выбранный период не найдены.")
            : mode_ == Mode::Files ? tr("Найдено записей: %1. Отметьте нужные для выгрузки.").arg(archiveFiles_.size())
            : tr("Найдено записей: %1. Отметьте нужные для отдельных заданий. Без отметок экспортируется период.")
                .arg(archiveFiles_.size());
        fileStatus_->setText(status + (fileErrors_.isEmpty() ? QString() : "\n" + fileErrors_.join("\n")));
        if (mode_ == Mode::Period)
            adjustSize();
        return;
    }
    const QString id = fileChannels_.takeFirst();
    CameraInfo cam;
    if (!store_->channel(id, &cam) || !store_->device(cam.deviceId)) {
        findNextChannel();
        return;
    }
    auto *search = fileSearch_ = new RecordSearch(this);
    connect(search, &RecordSearch::finished, this, [this, search, id, cam](const QVector<RecordSegment> &segments, const QString &error) {
        fileSearch_ = nullptr;
        if (!error.isEmpty())
            fileErrors_.push_back(cam.name + " — " + error);
        auto found = search->files();
        if (found.isEmpty() && error.isEmpty()) {
            for (const auto &segment : segments) {
                const auto start = std::max(segment.start, from_->dateTime());
                const auto end = std::min(segment.end, to_->dateTime());
                if (start < end)
                    found.push_back({start, end, {}, 0, true});
            }
        }
        std::sort(found.begin(), found.end(), [](const ArchiveFile &a, const ArchiveFile &b) { return a.start < b.start; });
        for (const auto &file : found) {
            if (file.end <= from_->dateTime() || file.start >= to_->dateTime() || file.start.secsTo(file.end) > 86400)
                continue;
            auto *item = new QListWidgetItem(tr("%1 · %2 — %3").arg(cam.name,
                file.start.toString("dd.MM.yyyy HH:mm:ss"), file.end.toString("dd.MM.yyyy HH:mm:ss"))
                + (file.bytes > 0 ? " · " + sizeText(file.bytes) : QString())
                + (file.interval ? tr(" · отрезок") : tr(" · файл")), files_);
            item->setCheckState(Qt::Unchecked);
            archiveFiles_.push_back({id, file});
        }
        search->deleteLater();
        findNextChannel();
    });
    if (auto server = store_->remote()) {
        auto day = from_->date();
        const QByteArray prefix = source_==Archive::Source::Server ? "/api/archive/day?src=server&cam=" :
                                                                   "/api/archive/day?src=device&cam=";
        auto path = prefix + QUrl::toPercentEncoding(id) +
                    "&date=" + day.toString(Qt::ISODate).toLatin1();
        server->fetch(search,path,[search,day](RemoteSession::Reply r) {
            QVector<RecordSegment> segments;
            const QDateTime start(day,QTime(0,0));
            for (auto value : r.data["segments"].toArray()) {
                auto o = value.toObject();
                segments.append({start.addSecs(o["s"].toInt()),start.addSecs(o["e"].toInt()),RecordSegment::Continuous});
            }
            emit search->finished(segments,r.error);
        });
        return;
    }
    search->start(*store_->device(cam.deviceId), cam.channel, from_->date(), source_, false,
                  to_->dateTime().addSecs(-1).date());
}

void ExportDialog::accept()
{
    if (from_->dateTime() >= to_->dateTime()) {
        QMessageBox::warning(this, windowTitle(), tr("Конец периода должен быть позже начала."));
        return;
    }
    if (mode_ == Mode::Period && from_->dateTime().secsTo(to_->dateTime()) > 24 * 3600) {
        QMessageBox::warning(this, windowTitle(), tr("За один раз можно выгрузить не больше суток."));
        return;
    }
    bool any = false;
    for (int i = 0; i < list_->count(); ++i)
        any |= list_->item(i)->checkState() == Qt::Checked;
    if (!any) {
        QMessageBox::warning(this, windowTitle(), tr("Отметьте хотя бы один канал."));
        return;
    }
    if (!canWriteTo(QDir::fromNativeSeparators(dir_->text()))) {
        QMessageBox::warning(this, windowTitle(),
                             tr("Нет доступа к папке:\n%1\n\nВыберите другую папку.").arg(dir_->text()));
        return;
    }
    if (fileSearch_) {
        QMessageBox::information(this, windowTitle(), tr("Подождите завершения поиска файлов."));
        return;
    }
    if (requests().isEmpty()) {
        QMessageBox::warning(this, windowTitle(), tr("Для выбранных записей этот способ выгрузки недоступен."));
        return;
    }
    QDialog::accept();
}

QVector<ExportRequest> ExportDialog::requests() const
{
    QVector<ExportRequest> out;
    const QDateTime from = from_->dateTime(), to = to_->dateTime();
    if (files_) {
        bool selected = false;
        for (int i = 0; i < files_->count(); ++i) {
            if (files_->item(i)->checkState() != Qt::Checked)
                continue;
            selected = true;
            const auto &entry = archiveFiles_.at(i);
            CameraInfo cam;
            if (!store_->visible(entry.channelId, DeviceStore::Right::Archive) || !store_->channel(entry.channelId, &cam))
                continue;
            if (const auto *d = store_->device(cam.deviceId)) {
                const auto r = makeRequest(*d, cam, entry.file.start, entry.file.end, &entry.file);
                if (r.url.isEmpty() && !r.hikChannel && !r.nativeDownload.valid())
                    return {};
                out.push_back(r);
            }
        }
        if (selected || mode_ == Mode::Files)
            return out;
    }
    for (int i = 0; i < list_->count(); ++i) {
        if (list_->item(i)->checkState() != Qt::Checked)
            continue;
        CameraInfo cam;
        if (!store_->channel(list_->item(i)->data(Qt::UserRole).toString(), &cam))
            continue;
        const DeviceInfo *d = store_->device(cam.deviceId);
        if (!d)
            continue;
        const auto r = makeRequest(*d, cam, from, to);
        if (!r.url.isEmpty() || r.hikChannel || r.nativeDownload.valid())
            out.push_back(r);
    }
    return out;
}

ExportRequest ExportDialog::makeRequest(const DeviceInfo &d, const CameraInfo &cam, const QDateTime &from,
                                        const QDateTime &to, const ArchiveFile *file) const
{
    const QString dir = QDir::fromNativeSeparators(dir_->text());
    const QString ext = format_->currentData().toString();
    ExportRequest r;
    r.name = file ? cam.name + " · " + from.toString("HH:mm:ss") : cam.name;
    r.durationSec = from.secsTo(to);
    r.quality = ExportQuality(quality_->currentData().toInt());
    r.audio = audio_->isChecked();
    r.accelerate = accelerate_->isChecked();
    if (store_->remote()) {
        r.url = "dnocam://remote/export";
        const QByteArray prefix = source_==Archive::Source::Server ? "/api/archive/play?src=server&export=1&cam=" :
                                                                   "/api/archive/play?src=device&export=1&cam=";
        const QByteArray path = prefix + QUrl::toPercentEncoding(cam.id) +
            "&from=" + from.toString(Qt::ISODate).toLatin1() + "&to=" + to.toString(Qt::ISODate).toLatin1();
        r.remote = [s = *store_->remote(), path](const std::atomic<bool> &stop, QString &error) {
            return s.video(path,stop,error);
        };
    } else if (r.accelerate || source_ == Archive::Source::Server)
        r.url = Archive::downloadUrl(d, cam.channel, from, to, &r.format, source_);
    const bool nativeFile = file && !file->interval && (d.vendor == "dahua" || Archive::usesHikvisionArchive(d));
    const QString protocol = file ? (nativeFile && !fileProtocol_->isHidden()
                                          ? fileProtocol_->currentData().toString() : QString("auto")) : QString();
    if (!store_->remote() && source_ == Archive::Source::Device) {
        const bool autoSdk = !file || protocol == "auto";
        const bool mayUseSdk = autoSdk || protocol == "sdk";
        const bool dahuaSdk = mayUseSdk && d.vendor == "dahua" && !HikSdk::locate(true).exe.isEmpty();
        const bool hikSdk = mayUseSdk && Archive::usesHikvisionArchive(d) && !HikSdk::locate().exe.isEmpty();
        if ((r.accelerate || protocol == "sdk") && (dahuaSdk || hikSdk)) {
            r.accelerate = true;
            r.hikDevice.setScheme(dahuaSdk ? "dahua" : "hik");
            r.hikDevice.setHost(d.host);
            r.hikDevice.setPort(d.port > 0 ? d.port : (dahuaSdk ? 37777 : 8000));
            r.hikDevice.setUserName(d.user, QUrl::DecodedMode);
            r.hikDevice.setPassword(d.password, QUrl::DecodedMode);
            r.hikChannel = cam.channel;
            r.hikFrom = from;
            r.hikTo = to;
            r.sdkAfterDirect = autoSdk && (file || !(dahuaSdk ? dahuaSdk_ && dahuaSdk_->isChecked()
                                                            : hikSdk_ && hikSdk_->isChecked()));
        }
        const QString play = file ? Archive::filePlaybackUrl(d, cam.channel, *file) : Archive::playbackUrl(d, cam.channel, from, to, source_);
        if (r.accelerate && r.url.isEmpty())
            r.url = Archive::hikDownload(d, cam.channel, from, to, &r.downloads);
        // Если индекс ещё не загружен, пробуем ISAPI по времени со сдвигом часов устройства.
        if (!file && r.accelerate && r.url.isEmpty() && Archive::usesHikvisionArchive(d)
            && !play.isEmpty() && !QUrlQuery(QUrl(play)).hasQueryItem("name")
            && !QUrlQuery(QUrl(play)).hasQueryItem("size"))
            r.nativeDownload = DnoArchiveSdk::hikvision(Archive::downloadDevice(d), QUrl(play));
        if (!r.accelerate) {
            r.url = play;
        } else if (!r.url.isEmpty()) {
            r.fallbackUrl = play;
        } else if (play.startsWith("xmeye://")) {
            r.url = play + "&download=1";
            r.fallbackUrl = play;
        } else {
            r.url = play;
        }
    }
    if (!file && r.format == "dhav" && r.accelerate)
        r.dahuaStarts = Archive::dahuaFileStarts(d, cam.channel, from, to);
    if (nativeFile && source_ == Archive::Source::Device) {
        if (!store_->remote() && (protocol == "native" || (protocol == "auto" && r.accelerate))) {
            const auto device = Archive::downloadDevice(d);
            if (d.vendor == "dahua") {
                r.nativeDownload = DnoArchiveSdk::dahuaFile(device, file->reference, file->bytes);
                if (protocol == "native" && !r.nativeDownload.valid())
                    r.nativeDownload = DnoArchiveSdk::dahuaPeriod(device, cam.channel, from, to);
                r.hikFrom = from;
            } else {
                r.nativeDownload = DnoArchiveSdk::hikvision(device, QUrl(file->reference));
                if (r.nativeDownload.wholeRecording)
                    r.nativeDownload.expectedBytes = file->bytes;
            }
            if (protocol == "native") {
                r.nativeOnly = true;
                r.accelerate = true;
                r.url.clear();
                r.fallbackUrl.clear();
                r.downloads.clear();
                return r;
            }
        }
        bool exactFile = false;
        if (protocol == "auto" || protocol == "http") {
            QByteArray xml;
            const auto direct = Archive::exactFileUrl(d, cam.channel, *file, &xml, &r.format);
            if (!direct.isEmpty()) {
                r.url = direct;
                r.downloads.clear();
                if (!xml.isEmpty()) {
                    r.downloads.append(qMakePair(0, xml));
                    r.namedIsapiFile = true;
                }
                exactFile = true;
            }
        }
        if (protocol == "sdk") {
            r.url.clear();
            r.fallbackUrl.clear();
            r.downloads.clear();
        } else if (protocol != "auto") {
            r.fallbackUrl.clear();
            r.hikChannel = 0;
            if (protocol == "rtsp") {
                r.url = Archive::filePlaybackUrl(d, cam.channel, *file);
                r.downloads.clear();
                r.format.clear();
            } else if (!exactFile) {
                r.url.clear();
                r.downloads.clear();
            }
        }
    }
    if (r.sdkAfterDirect && !r.nativeDownload.valid() && r.downloads.isEmpty() && r.format != "dhav")
        r.sdkAfterDirect = false;
    if (RecServer::isPlayUrl(r.url))
        r.headers = RecServer::authHeaders();
    QString base = dir + "/" + safeName(cam.name) + "_" + from.toString("yyyy-MM-dd_HH-mm-ss") + "_" +
                   to.toString(from.date() == to.date() ? "HH-mm-ss" : "yyyy-MM-dd_HH-mm-ss");
    r.outFile = base + "." + ext;
    return r;
}

// ---------------- Окно заданий ----------------

ExportWindow::ExportWindow(QWidget *parent) : QDialog(parent)
{
    setWindowTitle(tr("Экспорт — задания"));
    setWindowFlags(windowFlags() & ~Qt::WindowContextHelpButtonHint);
    resize(1020, 340);
    auto *l = new QVBoxLayout(this);
    table_ = new QTableWidget(0, 4);
    table_->setHorizontalHeaderLabels({tr("Канал / файл"), tr("Ход"), tr("Состояние"), QString()});
    table_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Interactive);
    table_->setColumnWidth(0, 210);
    table_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Fixed);
    table_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    table_->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    table_->setColumnWidth(1, 160);
    table_->verticalHeader()->hide();
    table_->setSelectionMode(QAbstractItemView::NoSelection);
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    l->addWidget(table_, 1);
    auto *row = new QHBoxLayout;
    summary_ = new QLabel;
    summary_->setObjectName("Hint");
    row->addWidget(summary_, 1);
    auto *rate = new QLabel;
    row->addWidget(rate);
    auto *meter = new QTimer(this);
    connect(meter, &QTimer::timeout, this, [this, rate] {
        double total = 0;
        for (const auto &item : items_)
            if (item.state == Item::Running) total += item.job->transferRate();
        rate->setText(total > 0 ? tr("Всего ~%1 МБ/с").arg(total, 0, 'f', 2) : QString());
    });
    meter->start(500);
    auto *parallelLabel = new QLabel(tr("Скачиваний одновременно"));
    parallelDownloads_ = new QSpinBox;
    parallelDownloads_->setRange(1, 32);
    parallelDownloads_->setValue(QSettings().value("archive/parallelDownloads", 10).toInt());
    parallelDownloads_->setToolTip(tr("Общий предел подключений. При перегрузке регистратора уменьшите число."));
    parallelLabel->setBuddy(parallelDownloads_);
    row->addWidget(parallelLabel);
    row->addWidget(parallelDownloads_);
    connect(parallelDownloads_, QOverload<int>::of(&QSpinBox::valueChanged), this, [this](int value) {
        QSettings().setValue("archive/parallelDownloads", value);
        pump();
    });
    auto *clear = new QPushButton(tr("Убрать завершённые"));
    connect(clear, &QPushButton::clicked, this, [this] {
        for (int i = items_.size() - 1; i >= 0; --i) {
            if (items_[i].state == Item::Waiting || items_[i].state == Item::Running)
                continue;
            items_[i].job->deleteLater();
            items_.removeAt(i);
            table_->removeRow(i);
        }
    });
    auto *close = new QPushButton(tr("Скрыть"));
    connect(close, &QPushButton::clicked, this, &QDialog::hide);
    row->addWidget(clear);
    row->addWidget(close);
    l->addLayout(row);
    Theme::darkTitleBar(this);
}

int ExportWindow::activeCount() const
{
    int n = 0;
    for (const auto &it : items_)
        if (it.state == Item::Waiting || it.state == Item::Running)
            ++n;
    return n;
}

void ExportWindow::add(const QVector<ExportRequest> &reqs)
{
    QSet<QString> reserved;
    // Одинаковое имя возможно и в одном пакете, и среди уже ожидающих заданий.
    auto nameKey = [](const QString &path) {
        const QString absolute = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
#ifdef Q_OS_WIN
        return absolute.toCaseFolded();
#else
        return absolute;
#endif
    };
    for (const auto &item : items_)
        if (item.state == Item::Waiting || item.state == Item::Running)
            reserved.insert(nameKey(item.job->request().outFile));
    for (auto r : reqs) {
        const QFileInfo target(r.outFile);
        for (int n = 2; reserved.contains(nameKey(r.outFile)) || QFileInfo::exists(r.outFile); ++n)
            r.outFile = target.dir().filePath(QString("%1 (%2).%3").arg(target.completeBaseName()).arg(n).arg(target.suffix()));
        reserved.insert(nameKey(r.outFile));
        auto *job = new ExportJob(r, this);
        const int row = items_.size();
        items_.push_back({job, Item::Waiting});
        table_->insertRow(row);
        auto *name = new QTableWidgetItem(Theme::icon("camera", Theme::kText, 16), r.name);
        name->setToolTip(QDir::toNativeSeparators(r.outFile));
        table_->setItem(row, 0, name);
        auto *bar = new QProgressBar;
        bar->setRange(0, 1000);
        bar->setValue(0);
        bar->setTextVisible(true);
        bar->setFormat("%p%");
        table_->setCellWidget(row, 1, bar);
        table_->setItem(row, 2, new QTableWidgetItem(tr("В очереди")));
        rowButtons(row);

        connect(job, &ExportJob::progress, this, [this, job](double f, const QString &info) {
            for (int i = 0; i < items_.size(); ++i)
                if (items_[i].job == job) {
                    if (auto *b = qobject_cast<QProgressBar *>(table_->cellWidget(i, 1)))
                        b->setValue(int(f * 1000));
                    table_->item(i, 2)->setText(info);
                    table_->item(i, 2)->setToolTip(info);
                }
        });
        connect(job, &ExportJob::finished, this, [this, job](bool ok, const QString &msg) {
            for (int i = 0; i < items_.size(); ++i) {
                if (items_[i].job != job)
                    continue;
                const bool canceled = !ok && msg == tr("Отменено");
                items_[i].state = ok ? Item::Done : canceled ? Item::Canceled : Item::Failed;
                if (auto *b = qobject_cast<QProgressBar *>(table_->cellWidget(i, 1))) {
                    b->setValue(ok ? 1000 : b->value());
                    if (ok)
                        b->setStyleSheet(QString("QProgressBar::chunk { background-color: %1; }").arg(Theme::kOnline.name()));
                }
                if (ok) {
                    const qint64 size = QFileInfo(msg).size();
                    auto *status = table_->item(i, 2);
                    status->setText(tr("Готово · %1 · %2").arg(sizeText(double(size)), status->text()));
                    status->setToolTip(status->text());
                    table_->item(i, 2)->setForeground(Theme::kOnline);
                } else {
                    table_->item(i, 2)->setText(msg);
                    table_->item(i, 2)->setToolTip(msg);
                    table_->item(i, 2)->setForeground(canceled ? Theme::kTextDim : Theme::kDanger);
                }
                rowButtons(i);
            }
            pump();
        });
    }
    pump();
    show();
    raise();
}

void ExportWindow::rowButtons(int row)
{
    auto *w = new QWidget;
    auto *h = new QHBoxLayout(w);
    h->setContentsMargins(2, 0, 2, 0);
    h->setSpacing(2);
    ExportJob *job = items_[row].job;
    const auto st = items_[row].state;
    if (st == Item::Waiting || st == Item::Running) {
        auto *c = new QToolButton;
        c->setIcon(Theme::icon("close", Theme::kDanger, 16));
        c->setToolTip(tr("Отменить"));
        c->setAutoRaise(true);
        connect(c, &QToolButton::clicked, this, [this, job] {
            for (int i = 0; i < items_.size(); ++i)
                if (items_[i].job == job && items_[i].state == Item::Waiting) {
                    items_[i].state = Item::Canceled;
                    table_->item(i, 2)->setText(tr("Отменено"));
                    rowButtons(i);
                    return;
                }
            job->cancel();
        });
        h->addWidget(c);
    } else if (st == Item::Done) {
        const QString file = job->request().outFile;
        auto *open = new QToolButton;
        open->setIcon(Theme::icon("play", Theme::kText, 16));
        open->setToolTip(tr("Открыть файл"));
        open->setAutoRaise(true);
        connect(open, &QToolButton::clicked, this, [file] { QDesktopServices::openUrl(QUrl::fromLocalFile(file)); });
        auto *folder = new QToolButton;
        folder->setIcon(Theme::icon("folder", Theme::kText, 16));
        folder->setToolTip(tr("Открыть папку"));
        folder->setAutoRaise(true);
        connect(folder, &QToolButton::clicked, this,
                [file] { QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(file).absolutePath())); });
        h->addWidget(open);
        h->addWidget(folder);
    }
    table_->setCellWidget(row, 3, w);
}

void ExportWindow::pump()
{
    const int limit = parallelDownloads_->value();
    const auto connections = [limit](const ExportRequest &r) { return r.dahuaStarts.isEmpty() || limit == 1 ? 1 : 2; };
    int running = 0, occupied = 0, waiting = 0, done = 0, encoding = 0;
    for (const auto &it : items_) {
        if (it.state == Item::Running) {
            ++running;
            occupied += connections(it.job->request());
            encoding += it.job->request().quality != ExportQuality::Original;
        }
        waiting += it.state == Item::Waiting;
        done += it.state == Item::Done;
    }
    for (int i = 0; i < items_.size() && occupied < limit; ++i) {
        if (items_[i].state != Item::Waiting)
            continue;
        const auto &req = items_[i].job->request();
        const bool compress = req.quality != ExportQuality::Original;
        if (occupied + connections(req) > limit || (compress && encoding >= 2))
            continue;
        occupied += connections(req);
        if (limit == 1)
            items_[i].job->disablePrefetch();
        encoding += compress;
        items_[i].state = Item::Running;
        table_->item(i, 2)->setText(tr("Подключение…"));
        items_[i].job->start();
        ++running;
        --waiting;
    }
    summary_->setText(tr("Выполняется: %1 · в очереди: %2 · готово: %3").arg(running).arg(waiting).arg(done));
    emit changed();
}
