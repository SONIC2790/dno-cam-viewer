#pragma once
#include "Archive.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QHash>
#include <QSet>
#include <QWidget>

class DeviceStore;
class DeviceTree;
class RecordSearch;
class Timeline;
class VideoGrid;
class QButtonGroup;
class QCalendarWidget;
class QLabel;
class QToolButton;
class ExportWindow;

// Просмотр архива: записи с карт памяти камер и дисков регистраторов.
// Слева — устройства и календарь, в центре — до 16 каналов одновременно, снизу — шкала времени.
class ArchivePage : public QWidget {
    Q_OBJECT
public:
    explicit ArchivePage(DeviceStore *store, QWidget *parent = nullptr);
    ~ArchivePage() override;
    void setActive(bool on); // страницу скрыли — ставим на паузу
    void setEditable(bool on);
    int exportsActive() const;
    void showExports(); // показать окно заданий выгрузки (его можно закрыть — выгрузка идёт дальше)
    // Открыть архив канала (из меню плитки живого просмотра): добавить в окна, начать воспроизведение
    void openCamera(const QString &camId);
    void setLayoutName(const QString &name); // сетка окон архива: "1x1", "2x2", …

signals:
    void exportsChanged(int active, int total); // для кнопки «Выгрузки» в шапке
    void message(const QString &text);
    void folderBlocked(const QString &preferred, const QString &used);

private:
    int remoteGeneration_ = 0;
    void searchRemoteDay(int row, const QDate &day);
    QDateTime current() const;  // текущее время воспроизведения
    void syncArchiveDay(const QDate &day);
    void seek(const QDateTime &t);
    void setPaused(bool on);
    void step(int secs);
    void dayChanged(const QDate &d);
    void rebuildRows();
    void searchesDone();
    void refreshCalendarDays();
    void probeCalendarDay();
    void markCalendarDay(const QDate &day);
    void tick();
    void updatePlayback(const QDateTime &time);
    void updateBookmark(const QJsonObject &mark,bool remove);
    void addBookmark();
    void showBookmarks();
    QString previewUrl(const CameraInfo &cam, const QDateTime &from, const QDateTime &end) const;
    QString urlFor(const CameraInfo &cam, QString *fastUrl) const;
    class QPushButton *logButton_ = nullptr;
    bool admin_ = false;
    void inspectArchive(bool journal);
    void reloadMotionMarks();
    QString lastSearchCamera_;
    void openArchiveFiles();
    void openExport(const QDateTime &from, const QDateTime &to, const QVector<QString> &checked,
                    const QVector<QString> &channels = {}, bool files = false);

    DeviceStore *store_;
    DeviceTree *tree_;
    QCalendarWidget *calendar_;
    VideoGrid *grid_;
    Timeline *timeline_;
    QButtonGroup *layoutGroup_;
    QToolButton *playBtn_;
    QLabel *timeLabel_;
    QLabel *hint_;
    QToolButton *cutBtn_;
    QToolButton *deviceSourceBtn_;
    QToolButton *serverSourceBtn_;
    ExportWindow *exportWin_ = nullptr;

    QVector<RecordSearch *> searches_;
    QVector<QString> rowCams_;
    QVector<QString> calendarCams_;
    Archive::Source calendarSource_ = Archive::Source::Device;
    QDate calendarMonth_, calendarLast_, calendarProbeDay_;
    QHash<QDate, QPair<QDate, int>> calendarProgress_;
    QSet<QPair<QDate, int>> calendarDailyFallback_;
    QSet<QDate> markedDays_;
    RecordSearch *calendarSearch_ = nullptr;
    bool remoteCalendarPending_ = false;
    int calendarProbeRow_ = 0;
    int calendarGeneration_ = 0;
    QSet<QString> serverCalendarRequested_;
    int pendingSearches_ = 0;
    QHash<QString, QString> searchErrors_;
    QElapsedTimer playbackClock_;
    QElapsedTimer playbackWaiting_;
    QDateTime playStart_;  // с какого момента запущены потоки
    QDateTime pausedAt_;
    bool paused_ = true;
    bool active_ = false;
    bool autoStartPending_ = false;
};
