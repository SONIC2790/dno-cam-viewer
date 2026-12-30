#pragma once
#include "Model.h"

#include <QDateTime>
#include <QObject>
#include <QPair>
#include <QStringList>
#include <QVector>
#include <QUrl>

#include <atomic>
#include <functional>
#include <memory>

class OnvifClient;
class QNetworkAccessManager;
class QNetworkReply;

// Отрезок записи на устройстве (время устройства, обычно совпадает с местным временем ПК)
struct RecordSegment {
    enum Kind { Continuous, Motion, Alarm, Manual };
    QDateTime start, end;
    Kind kind = Continuous;
};

struct ArchiveFile {
    QDateTime start, end;
    QString reference;
    qint64 bytes = 0;
    bool interval = false;
};

namespace Archive {
// Откуда берётся архив: с устройства (карта памяти / диск регистратора) или со службы записи (src/server)
enum class Source { Device, Server };
Source source();            // выбранный на странице «Архив» (и для выгрузки оттуда)
void setSource(Source s);
// Умеет ли устройство отдавать архив (карта памяти камеры / диск регистратора)
bool supported(const DeviceInfo &d, Source src = source());
bool supportsCalendarRange(const DeviceInfo &d);
bool usesHikvisionArchive(const DeviceInfo &d);
bool supportsFileList(const DeviceInfo &d, Source src = source());
QVector<QDateTime> dahuaFileStarts(const DeviceInfo &d, int channel, const QDateTime &from, const QDateTime &to);
QString filePlaybackUrl(const DeviceInfo &d, int channel, const ArchiveFile &file);
QUrl downloadDevice(const DeviceInfo &d);
QString exactFileUrl(const DeviceInfo &d, int channel, const ArchiveFile &file, QByteArray *xml, QString *format);
// Адрес RTSP для воспроизведения архива канала с момента from (до to)
QString playbackUrl(const DeviceInfo &d, int channel, const QDateTime &from, const QDateTime &to, Source src = source());
QDateTime playbackEnd(const DeviceInfo &d, const QDateTime &from, Source src = source());
// Выгрузка ISAPI по результату поиска. Именованный файл может выдаваться целиком.
QString hikDownload(const DeviceInfo &d, int channel, const QDateTime &from, const QDateTime &to, QVector<QPair<int, QByteArray>> *parts);
// Прямая выгрузка по HTTP (Dahua или служба записи).
QString downloadUrl(const DeviceInfo &d, int channel, const QDateTime &from, const QDateTime &to, QString *format,
                    Source src = source());
} // namespace Archive

// Поиск записей канала за сутки. Dahua — mediaFileFind.cgi, Hikvision — ISAPI ContentMgmt/search,
// Uniview/Uniarch — ONVIF Profile G (Search: записи канала, события «есть запись / нет записи»);
// XMeye / Xiongmai — DVRIP OPFileQuery (порт 34567).
class RecordSearch : public QObject {
    Q_OBJECT
public:
    explicit RecordSearch(QObject *parent = nullptr);
    ~RecordSearch() override;
    void start(const DeviceInfo &d, int channel, const QDate &day, Archive::Source src = Archive::source(),
               bool calendarOnly = false, const QDate &lastDay = {});
    struct LogEntry { QDateTime time; QString type; int channel = 0; };
    using LogCallback = std::function<void(QVector<LogEntry>, QString)>;
    void readLog(const DeviceInfo &device, QDate day, LogCallback callback);
    void cancel();
    // Предупреждение после поиска (пусто — нет): например, на карте отрезок, начатый при сбитых часах
    const QVector<ArchiveFile> &files() const { return files_; }
    QString warning() const { return warning_; }

signals:
    void finished(const QVector<RecordSegment> &segments, const QString &error);

private:
    using Cb = std::function<void(int http, const QByteArray &body)>;
    void request(const QString &path, const QByteArray &postBody, Cb cb);
    QString logToken_;
    QVector<LogEntry> logs_;
    LogCallback logCallback_;
    void logPage();
    void closeLog();
    void finishLog(QString error = {});
    void dahuaCreate();
    void dahuaFind();
    void dahuaNext();
    void dahuaClose();
    void hikSearch(int position, bool subStream = false);
    void hikCalendar();
    void hikProbe();             // ISAPI-время: местное или UTC (зависит от прошивки) — один раз на устройство
    void hikProbeSearch(int step);
    // Uniview / ONVIF Profile G
    void onvifSearch();
    void onvifCall(const QString &url, const QString &body, std::function<void(bool, const QByteArray &)> cb);
    void onvifFindRecordings();
    void onvifRecordingResults(int round);
    void onvifFindEvents();
    void onvifGetReplayUri();
    void onvifEventResults(int round);
    void onvifBuildSegments();
    void onvifEnd(const QString &token);
    void trassirSearch();
    void xmeyeSearch();
    void hichipSearch();
    void echdSearch();
    void everfocusSearch();
    void xiaomiSearch(bool cloud = false);
    void dlinkSearch(const QString &hour = QString(), int pageSize = 100);
    void finish(const QString &error = QString());

    QNetworkAccessManager *nam_;
    DeviceInfo dev_;
    int channel_ = 1;
    QDate day_, lastDay_;
    QString object_; // Dahua: объект поиска
    QVector<RecordSegment> segs_;
    QVector<ArchiveFile> files_;
    QStringList dlinkFiles_, dlinkHours_;
    QString searchId_;
    QString warning_;
    bool hikChecked_ = false;
    QDateTime hikNow_; // часы устройства (местное время)
    int hikOff_ = 0;   // часовой пояс устройства, с
    OnvifClient *onvif_ = nullptr;
    std::shared_ptr<std::atomic<bool>> trassirStop_;
    QString replayUrl_;
    QString searchUrl_;      // адрес службы поиска ONVIF
    QString recToken_;       // запись (Recording) этого канала
    QDateTime recFrom_, recTo_; // вся запись канала: от и до (если событий нет)
    struct OnvifRec {
        QString token, sourceId;
        QDateTime from, to;
    };
    QVector<OnvifRec> recs_;
    QVector<QPair<QDateTime, bool>> states_; // «есть запись» по времени
    bool done_ = true;
    bool calendarOnly_ = false;
    bool xiaomiIndexFailed_ = false;
    int generation_ = 0;
};
