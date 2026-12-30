#pragma once
#include "Export.h"
#include "Archive.h"

#include <QDateTime>
#include <QDialog>
#include <QVector>

class DeviceStore;
class QCheckBox;
class QComboBox;
class QSpinBox;
class QDateTimeEdit;
class QLabel;
class QLineEdit;
class QListWidget;
class QTableWidget;
class QPushButton;

// Параметры выгрузки фрагмента: каналы, период, качество (сжатие), формат, папка.
class ExportDialog : public QDialog {
    Q_OBJECT
public:
    enum class Mode { Period, Files };
    ExportDialog(DeviceStore *store, const QVector<QString> &channels, const QVector<QString> &checked,
                 const QDateTime &from, const QDateTime &to, QWidget *parent = nullptr, Mode mode = Mode::Period);
    QVector<ExportRequest> requests() const;
    void accept() override;

private:
    void updateEstimate();
    void findFiles();
    void findNextChannel();
    void clearFiles();
    ExportRequest makeRequest(const DeviceInfo &d, const CameraInfo &cam, const QDateTime &from, const QDateTime &to,
                              const ArchiveFile *file = nullptr) const;

    struct FileRow { QString channelId; ArchiveFile file; };
    QVector<FileRow> archiveFiles_;
    QStringList fileChannels_;
    QStringList fileErrors_;
    RecordSearch *fileSearch_ = nullptr;
    QListWidget *files_ = nullptr;
    QPushButton *findFiles_ = nullptr;
    QComboBox *fileProtocol_ = nullptr;
    QLabel *fileStatus_ = nullptr;

    DeviceStore *store_;
    const Mode mode_;
    const Archive::Source source_;
    QVector<QString> channels_;
    QListWidget *list_;
    QDateTimeEdit *from_, *to_;
    QComboBox *quality_, *format_;
    QCheckBox *audio_, *accelerate_, *hikSdk_ = nullptr;
    QCheckBox *dahuaSdk_ = nullptr;
    QLineEdit *dir_;
    QLabel *estimate_;
    QLabel *qualityHint_;
};

// Окно заданий выгрузки: ход, скорость, отмена, открыть папку.
class ExportWindow : public QDialog {
    Q_OBJECT
public:
    explicit ExportWindow(QWidget *parent = nullptr);
    void add(const QVector<ExportRequest> &reqs);
    int activeCount() const;
    int totalCount() const { return items_.size(); }

signals:
    void changed(); // задания добавлены / начались / закончились

private:
    void pump();
    void rowButtons(int row);

    struct Item {
        ExportJob *job = nullptr;
        enum { Waiting, Running, Done, Failed, Canceled } state = Waiting;
    };
    QVector<Item> items_;
    QTableWidget *table_;
    QLabel *summary_;
    QSpinBox *parallelDownloads_;
};
