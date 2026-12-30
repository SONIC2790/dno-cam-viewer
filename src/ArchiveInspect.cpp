#include "ArchivePage.h"
#include "DeviceStore.h"
#include "ExportDialog.h"
#include "Timeline.h"
#include "Theme.h"
#include "VideoGrid.h"
#include "StreamManager.h"
#include "ZoneScan.h"
#include <QComboBox>
#include <QFileInfo>
#include <QSignalBlocker>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QSpinBox>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTimeEdit>
#include <QVBoxLayout>
#include <QTimer>
#include <algorithm>

namespace {
class ZoneView : public QWidget {
    QImage frame;
    QString hint;
    QPoint origin;
    QRect picture() const {
        if (frame.isNull()) return {};
        QRect r({}, frame.size().scaled(size(), Qt::KeepAspectRatio));
        r.moveCenter(rect().center());
        return r;
    }
public:
    QRectF area{0,0,1,1};
    bool hasFrame() const { return !frame.isNull(); }
    void setFrame(QImage image, const QString &message = {}) {
        frame = std::move(image);
        hint = message;
        area = {0,0,1,1};
        update();
    }
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.fillRect(rect(), QColor("#10151b"));
        const auto r = picture();
        if (r.isEmpty()) {
            p.setPen(Qt::white);
            p.drawText(rect(), Qt::AlignCenter, hint);
            return;
        }
        p.drawImage(r,frame);
        QRectF box(r.x()+area.x()*r.width(), r.y()+area.y()*r.height(),
                   area.width()*r.width(), area.height()*r.height());
        p.setPen(QPen(QColor("#42cfff"),2));
        p.setBrush(QColor(48,180,255,42));
        p.drawRect(box.adjusted(1,1,-1,-1));
    }
    void mousePressEvent(QMouseEvent *e) override {
        if (e->button()==Qt::RightButton) { area={0,0,1,1}; update(); }
        origin=e->pos();
    }
    void mouseMoveEvent(QMouseEvent *e) override {
        const auto r = picture();
        if (!(e->buttons() & Qt::LeftButton) || !r.contains(origin)) return;
        const auto b = QRect(origin,e->pos()).normalized().intersected(r);
        if (b.width()<6 || b.height()<6) return;
        area = QRectF(double(b.x()-r.x())/r.width(), double(b.y()-r.y())/r.height(),
                      double(b.width())/r.width(), double(b.height())/r.height());
        update();
    }
};
}

void ArchivePage::inspectArchive(bool journal)
{
    if (journal && (!admin_ || store_->remote())) return;
    if (rowCams_.isEmpty()) {
        QMessageBox::information(this,tr("Архив"),tr("Добавьте камеру в окно архива."));
        return;
    }
    const auto day = timeline_->day();

    QDialog dlg(this);
    dlg.setWindowTitle((journal ? tr("Журнал устройства") : tr("Поиск событий")) + " · " + day.toString("dd.MM.yyyy"));
    dlg.resize(840, journal ? 510 : 600);
    Theme::darkTitleBar(&dlg);
    auto *layout = new QVBoxLayout(&dlg);
    auto *top = new QHBoxLayout;
    layout->addLayout(top);
    auto *camera = new QComboBox;
    for (const auto &id : rowCams_) {
        CameraInfo cam;
        if (!store_->visible(id, DeviceStore::Right::Archive) || !store_->channel(id,&cam)) continue;
        const auto *dev = store_->device(cam.deviceId);
        if (journal && (!dev || (dev->vendor!="dahua" && !Archive::usesHikvisionArchive(*dev)))) continue;
        camera->addItem((journal ? dev->name + " · " : QString()) + cam.name, id);
    }
    if (!camera->count()) {
        delete camera;
        QMessageBox::information(this,tr("Архив"),tr("Добавьте канал Hikvision или Dahua с доступом к архиву."));
        return;
    }
    const bool resume = playStart_.isValid() && !paused_;
    if (resume) setPaused(true);
    const int previous = camera->findData(lastSearchCamera_);
    if (!journal && previous>=0) camera->setCurrentIndex(previous);
    top->addWidget(camera,1);
    const bool server = Archive::source()==Archive::Source::Server;
    const auto markFile = [&] {
        return MotionMarks::path(*store_,camera->currentData().toString(),day,server);
    };
    auto *mode = new QComboBox;
    top->addWidget(mode);
    if (!journal) mode->addItems({tr("Метки движения и тревоги"),tr("Движение в области"),tr("Сохранённые метки")});
    mode->setVisible(!journal);
    auto *from = new QTimeEdit(QTime(0,0));
    auto *to = new QTimeEdit(QTime(23,59,59));
    for (auto *time : {from,to}) { time->setDisplayFormat("HH:mm:ss"); top->addWidget(time); }
    if (!journal && timeline_->hasSelection()) {
        from->setTime(timeline_->selectionFrom().time());
        if (timeline_->selectionTo().date()==day) to->setTime(timeline_->selectionTo().time());
    }
    auto *start = new QPushButton(journal ? tr("Загрузить") : tr("Найти"));
    start->setObjectName("Primary");
    top->addWidget(start);
    auto *zone = new ZoneView;
    zone->setMinimumHeight(190);
    zone->setCursor(Qt::CrossCursor);
    layout->addWidget(zone,2);
    auto *options = new QWidget;
    auto *row = new QHBoxLayout(options);
    row->setContentsMargins(0,0,0,0);
    row->addWidget(new QLabel(tr("Выделите зону мышью. Правая кнопка — весь кадр.")),1);
    auto *refresh = new QPushButton(tr("Загрузить кадр"));
    refresh->setToolTip(tr("Получить кадр из первой записи в заданном интервале и сбросить выделение"));
    row->addWidget(refresh);
    row->addWidget(new QLabel(tr("Чувствительность")));
    auto *sensitivity = new QSpinBox;
    sensitivity->setRange(1,100);
    sensitivity->setValue(65);
    row->addWidget(sensitivity);
    layout->addWidget(options);
    auto *filter = new QLineEdit;
    filter->setPlaceholderText(tr("Фильтр по событию, времени или каналу"));
    layout->addWidget(filter);
    auto *table = new QTableWidget(0,3);
    table->setHorizontalHeaderLabels({tr("Время"),journal ? tr("Канал в журнале") : tr("Окончание"),tr("Событие")});
    table->horizontalHeader()->setStretchLastSection(true);
    table->setColumnWidth(1,155);
    table->verticalHeader()->hide();
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    layout->addWidget(table,2);
    auto *bottom = new QHBoxLayout;
    auto *status = new QLabel;
    status->setTextFormat(Qt::PlainText);
    status->setWordWrap(true);
    bottom->addWidget(status,1);
    auto *clearMarks = new QPushButton(tr("Очистить за день"));
    clearMarks->setToolTip(tr("Удалить только локальные метки выбранной камеры за этот день"));
    bottom->addWidget(clearMarks);
    auto *play = new QPushButton(tr("К записи"));
    auto *save = new QPushButton(tr("Выгрузить"));
    auto *close = new QPushButton(tr("Закрыть"));
    for (auto *b : {play,save,close}) bottom->addWidget(b);
    layout->addLayout(bottom);
    const auto showMatches = [&] {
        for (int i=0;i<table->rowCount();++i) {
            QString line;
            for (int c=0;c<3;++c) line += table->item(i,c)->text()+" ";
            table->setRowHidden(i,!line.contains(filter->text(),Qt::CaseInsensitive));
        }
    };
    connect(filter,&QLineEdit::textChanged,&dlg,showMatches);
    const auto describe = [](const QString &type) {
        static const QHash<QString,QString> labels = {
            {"videoloss",tr("Потеря видеосигнала")},{"videomotion",tr("Движение")},
            {"motionstart",tr("Начало движения")},{"motionstop",tr("Конец движения")},
            {"login",tr("Вход")},{"logout",tr("Выход")},{"reboot",tr("Перезагрузка")},
            {"shutdown",tr("Выключение")},{"diskerror",tr("Ошибка диска")},
            {"hddfull",tr("Диск заполнен")},{"recordstart",tr("Начало записи")},
            {"recordstop",tr("Остановка записи")},{"clearlog",tr("Очистка журнала")}
        };
        if (type.isEmpty()) return tr("Событие устройства");
        const auto label = labels.value(type.section('/',-1).trimmed().toLower());
        return label.isEmpty() ? type : label+" · "+type;
    };
    const auto add = [&](QDateTime a, QDateTime b, QString text, int channel=0) {
        const int i=table->rowCount();
        table->insertRow(i);
        auto *item = new QTableWidgetItem(a.toString("HH:mm:ss"));
        item->setData(Qt::UserRole,a);
        item->setData(Qt::UserRole+1,b);
        if (journal && channel > 0) item->setToolTip(tr("Номер из журнала устройства. Переход по времени на выбранной камере."));
        table->setItem(i,0,item);
        table->setItem(i,1,new QTableWidgetItem(journal ? (channel>0 ? QString::number(channel) : "—") : b.toString("HH:mm:ss")));
        table->setItem(i,2,new QTableWidgetItem(text));
    };
    RecordSearch log;
    QTemporaryDir scratch;
    ExportJob *job = nullptr;
    bool busy=false, abort=false, saveFailed=false;
    QString scanFile;
    const auto working = [&](bool on) {
        busy=on;
        for (QWidget *w : QList<QWidget*>{camera,mode,from,to,options,zone,play,save}) w->setEnabled(!on);
        start->setText(on ? tr("Остановить") : journal ? tr("Загрузить") : tr("Найти"));
    };
    const auto done = [&](QString error = {}) {
        working(false);
        showMatches();
        if (saveFailed) error += (error.isEmpty() ? QString() : " · ") + tr("Не все метки удалось сохранить на ПК");
        status->setText((error.isEmpty() ? QString() : error+" · ")+tr("Найдено: %1").arg(table->rowCount()));
    };
    QTimer previewTimer;
    previewTimer.setInterval(100);
    QElapsedTimer elapsed;
    std::shared_ptr<StreamDecoder> preview;
    const auto stopPreview = [&] {
        previewTimer.stop();
        preview.reset();
        refresh->setEnabled(true);
    };
    const auto loadPreview = [&] {
        stopPreview();
        const auto id = camera->currentData().toString();
        CameraInfo cam;
        if (timeline_->day()!=day || !store_->visible(id, DeviceStore::Right::Archive) || !store_->channel(id,&cam))
            return zone->setFrame({},tr("Канал недоступен"));
        if (pendingSearches_) {
            zone->setFrame({},tr("Загружается шкала архива…"));
            return;
        }
        const QDateTime begin(day,from->time()), limit=QDateTime(day,to->time()).addSecs(1);
        for (const auto &seg : timeline_->segments(rowCams_.indexOf(id))) {
            const auto time = std::max(begin,seg.start);
            if (time>=std::min(limit,seg.end)) continue;
            const auto url = previewUrl(cam,time,seg.end);
            if (url.isEmpty()) continue;
            zone->setFrame({},tr("Загружается кадр за %1…").arg(time.toString("HH:mm:ss")));
            preview = StreamManager::instance().acquire(url,cam.tcp,false,true,true,1,{},store_->remote());
            refresh->setEnabled(false);
            elapsed.restart();
            previewTimer.start();
            return;
        }
        zone->setFrame({},tr("Нет доступной записи в выбранном интервале"));
    };
    connect(&previewTimer,&QTimer::timeout,&dlg,[&] {
        if (!preview) {
            if (!pendingSearches_) loadPreview();
            else if (elapsed.hasExpired(30000)) {
                stopPreview();
                zone->setFrame({},tr("Шкала ещё не загружена. Повторите загрузку кадра."));
            }
            return;
        }
        const auto image = VideoGrid::previewImage(preview->latestCpu(nullptr));
        if (!image.isNull()) {
            zone->setFrame(image);
            stopPreview();
        } else if (elapsed.hasExpired(20000) || preview->state()==StreamDecoder::State::Ended ||
                   preview->state()==StreamDecoder::State::Error) {
            stopPreview();
            zone->setFrame({},tr("Не удалось получить кадр. Выберите другое время и нажмите «Загрузить кадр»."));
        }
    });
    const auto requestPreview = [&] {
        loadPreview();
        if (pendingSearches_ && !preview) {
            elapsed.restart();
            previewTimer.start();
        }
    };
    connect(refresh,&QPushButton::clicked,&dlg,requestPreview);
    const auto reset = [&] {
        if (busy) return;
        table->setRowCount(0);
        const bool scan=mode->currentIndex()==1;
        const bool saved=mode->currentIndex()==2;
        clearMarks->setVisible(saved);
        from->setVisible(!saved);
        to->setVisible(!saved);
        start->setVisible(!saved);
        zone->setVisible(scan);
        options->setVisible(scan);
        stopPreview();
        filter->clear();
        if (saved) {
            MotionMarks::List marks;
            const bool ok = MotionMarks::read(markFile(),marks);
            clearMarks->setEnabled(!marks.isEmpty());
            const QDateTime midnight(day,QTime(0,0));
            int nearest = 0;
            const auto at = current();
            for (const auto &m : marks) {
                const auto a = midnight.addSecs(m.first);
                if (a<=at) nearest = table->rowCount();
                add(a,midnight.addSecs(m.second),tr("Движение · локальная метка"));
            }
            if (!marks.isEmpty()) {
                table->selectRow(nearest);
                table->scrollToItem(table->item(nearest,0));
            }
            status->setText(!ok ? tr("Не удалось прочитать локальные метки") : marks.isEmpty()
                ? tr("Нет сохранённых меток. Выберите «Движение в области» для анализа.")
                : tr("Метки на этом ПК за день: %1. Двойной щелчок — к записи.").arg(marks.size()));
            return;
        }
        if (scan) {
            zone->setFrame(grid_->archivePreview(camera->currentData().toString()));
            if (!zone->hasFrame()) requestPreview();
        }
        status->setText(journal ? tr("Журнал всего устройства. Для перехода используется выбранная камера.") :
                        scan ? tr("Найденные участки сохраняются на этом ПК и отмечаются на шкале.") : tr("Поиск по событиям на шкале архива."));
    };
    const auto openCameraResults = [&] {
        if (!journal) {
            lastSearchCamera_=camera->currentData().toString();
            const QSignalBlocker block(mode);
            if (QFileInfo::exists(markFile())) mode->setCurrentIndex(2);
            else if (mode->currentIndex()==2) mode->setCurrentIndex(0);
        }
        reset();
    };
    connect(camera,QOverload<int>::of(&QComboBox::currentIndexChanged),&dlg,openCameraResults);
    connect(mode,QOverload<int>::of(&QComboBox::currentIndexChanged),&dlg,reset);
    connect(clearMarks,&QPushButton::clicked,&dlg,[&] {
        const auto file = markFile();
        if (busy || file.isEmpty() || QMessageBox::question(&dlg,tr("Очистить метки"),
            tr("Удалить локальные метки камеры «%1» за %2? Записи и события регистратора сохранятся.")
            .arg(camera->currentText(),day.toString("dd.MM.yyyy")),QMessageBox::Yes|QMessageBox::No,QMessageBox::No)!=QMessageBox::Yes) return;
        if (file!=markFile() || !MotionMarks::clear(file)) {
            status->setText(tr("Не удалось удалить метки"));
            return;
        }
        reloadMotionMarks();
        reset();
    });
    openCameraResults();
    QDateTime selected, end;

    bool exportHit=false;
    const auto choose = [&](bool saveClip) {
        if (busy || table->currentRow()<0 || table->isRowHidden(table->currentRow())) return;
        const auto *it=table->item(table->currentRow(),0);
        selected=it->data(Qt::UserRole).toDateTime();
        end=it->data(Qt::UserRole+1).toDateTime();
        exportHit=saveClip;
        dlg.accept();
    };
    connect(play,&QPushButton::clicked,&dlg,[&] { choose(false); });
    connect(save,&QPushButton::clicked,&dlg,[&] { choose(true); });
    connect(table,&QTableWidget::cellDoubleClicked,&dlg,[&] { choose(false); });
    connect(close,&QPushButton::clicked,&dlg,&QDialog::reject);

    QVector<QPair<QDateTime,QDateTime>> parts;
    int index=0;
    qint64 missingMs=0;
    std::function<void()> next;
    next = [&] {
        if (abort) return done(tr("Остановлено"));
        if (index>=parts.size())
            return done(missingMs ? tr("На концах записей не получено %1 с").arg(missingMs/1000.0,0,'f',1) : QString());
        const auto interval=parts[index++];
        const auto id=camera->currentData().toString();
        if (scanFile.isEmpty() || scanFile!=markFile()) return done(tr("Нет доступа к архиву"));
        ExportDialog builder(store_,{id},{id},interval.first,interval.second,&dlg);
        auto requests=builder.requests();
        if (requests.isEmpty() || !scratch.isValid()) return done(tr("Не удалось подготовить фрагмент"));
        auto req=requests.first();
        req.audio=false;
        req.quality=ExportQuality::Original;
        req.outFile=scratch.filePath("scan.mkv");
        auto hits=std::make_shared<QVector<QPair<int,int>>>();
        req.analyze=[hits,area=zone->area,level=sensitivity->value()](const QString &file,const std::atomic<bool> &stop) {
            return scanZone(file,area,level,stop,*hits);
        };
        job=new ExportJob(req,&dlg);
        status->setText(tr("Фрагмент %1 из %2").arg(index).arg(parts.size()));
        connect(job,&ExportJob::progress,&dlg,[&](double f,const QString &) {
            status->setText(tr("Фрагмент %1 из %2 · %3").arg(index).arg(parts.size())
                            .arg(f>=1 ? tr("Анализ движения") : tr("Загрузка %1%").arg(int(f*100))));
        });
        connect(job,&ExportJob::finished,&dlg,[&,hits,interval](bool ok,const QString &message) {
            const auto received = interval.first.addMSecs(job->analyzedVideoMs());
            job->deleteLater();
            job=nullptr;
            if (abort || !ok) return done(abort ? tr("Остановлено") : message);
            const auto needed = index < parts.size() ? std::min(interval.second,parts[index].first) : interval.second;
            if (received.msecsTo(needed)>150) missingMs+=received.msecsTo(needed);
            MotionMarks::List found;
            const QDateTime midnight(day,QTime(0,0));
            for (const auto &hit:*hits) {
                const auto a=interval.first.addSecs(hit.first/1000);
                const auto b=std::min(interval.second,interval.first.addSecs((hit.second+999)/1000));
                if (b<=a) continue;
                found.append(qMakePair(int(midnight.secsTo(a)),int(midnight.secsTo(b))));
                // В перекрытии повторно обнаруживается то же движение.
                const int last = table->rowCount()-1;
                if (last>=0) {
                    auto *item = table->item(last,0);
                    const auto prevEnd = item->data(Qt::UserRole+1).toDateTime();
                    if (a<=prevEnd) {
                        if (b>prevEnd) {
                            item->setData(Qt::UserRole+1,b);
                            table->item(last,1)->setText(b.toString("HH:mm:ss"));
                        }
                        continue;
                    }
                }
                add(a,b,tr("Движение в области"));
            }
            if (!found.isEmpty()) {
                MotionMarks::List merged;
                if (scanFile!=markFile() || !MotionMarks::append(scanFile,found,merged)) saveFailed=true;
                else if (day==timeline_->day() && server==(Archive::source()==Archive::Source::Server))
                    timeline_->setMotionMarks(rowCams_.indexOf(camera->currentData().toString()),merged);
            }
            showMatches();
            QTimer::singleShot(0,&dlg,next);
        });
        job->start();
    };
    connect(start,&QPushButton::clicked,&dlg,[&] {
        if (busy) {
            abort=true;
            if (job) job->cancel();
            else if (journal) { log.cancel(); done(tr("Остановлено")); }
            return;
        }
        const auto id=camera->currentData().toString();
        CameraInfo cam;
        if (!store_->visible(id,DeviceStore::Right::Archive) || !store_->channel(id,&cam)) return;
        const QDateTime a(day,from->time()), b=QDateTime(day,to->time()).addSecs(1);
        if (a>=b) { status->setText(tr("Начало должно быть раньше окончания")); return; }
        if (!journal && mode->currentIndex()==1 && !zone->hasFrame()) {
            if (previewTimer.isActive()) {
                status->setText(tr("Дождитесь загрузки кадра для выделения области"));
                return;
            }
            if (QMessageBox::question(&dlg,tr("Поиск движения"),
                    tr("Кадр недоступен. Искать движение по всему изображению?"),
                    QMessageBox::Yes | QMessageBox::No,QMessageBox::No)!=QMessageBox::Yes) return;
        }
        table->setRowCount(0);
        abort=false;
        saveFailed=false;
        if (!journal) scanFile=markFile();
        working(true);
        if (journal) {
            const auto *dev=store_->device(cam.deviceId);
            if (!dev || !admin_) return done(tr("Нет доступа к журналу"));
            status->setText(tr("Запрашиваем журнал…"));
            log.readLog(*dev,day,[&,a,b](QVector<RecordSearch::LogEntry> entries, QString error) {
                std::sort(entries.begin(),entries.end(),[](const auto &x,const auto &y){return x.time<y.time;});
                for (const auto &e:entries)
                    if (e.time>=a && e.time<b) add(e.time,e.time.addSecs(10),describe(e.type),e.channel);
                done(error);
            });
            return;
        }
        if (timeline_->day()!=day) return done(tr("Дата архива изменилась. Откройте поиск заново"));
        if (pendingSearches_) return done(tr("Дождитесь загрузки шкалы"));
        if (searchErrors_.contains(id)) return done(searchErrors_.value(id));
        parts.clear();
        index=0;
        missingMs=0;
        const bool scan=mode->currentIndex()==1;
        QDateTime cursor=a;
        for (const auto &seg:timeline_->segments(rowCams_.indexOf(id))) {
            auto begin=std::max(cursor,seg.start);
            auto until=std::min(b,seg.end);
            if (begin>=until) continue;
            if (!scan) {
                if (seg.kind==RecordSegment::Motion || seg.kind==RecordSegment::Alarm)
                    add(begin,until,seg.kind==RecordSegment::Motion ? tr("Движение / событие") : tr("Тревога"));
                continue;
            }
            while (begin<until) {
                // Не оставляем на конце отдельный запрос длиной в несколько кадров.
                const auto limit = begin.secsTo(until)<=305 ? until : begin.addSecs(300);
                parts.append(qMakePair(begin,limit));
                if (limit==until) break;
                begin=limit.addSecs(-3);
            }
            cursor=until;
        }
        if (!scan) return done();
        if (parts.isEmpty()) return done(tr("На шкале нет записи за этот период"));
        next();
    });
    if (journal) QTimer::singleShot(0,start,&QPushButton::click);
    const auto result=dlg.exec();
    stopPreview();
    if (job) { job->cancel(); delete job; job=nullptr; }
    log.cancel();
    if (resume && (result!=QDialog::Accepted || exportHit)) setPaused(false);
    if (result!=QDialog::Accepted || !selected.isValid()) return;
    const auto id=camera->currentData().toString();
    if (!store_->visible(id,DeviceStore::Right::Archive)) return;
    if (exportHit) openExport(selected.addSecs(-2),end.addSecs(2),{id},{id});
    else seek(selected);
}
