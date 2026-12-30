#pragma once
#include "D3DInterop.h"
#include "Model.h"
#include "StreamDecoder.h"

#include <QOpenGLFunctions>
#include <QOpenGLShaderProgram>
#include <QOpenGLWidget>
#include <QHash>
#include <QTimer>

#include <functional>
#include <memory>

class DeviceStore;
class QMimeData;
class QMenu;

// Сетка видео: все плитки рисуются в одном OpenGL-контексте, YUV -> RGB считается шейдером.
// На плитке: панель при наведении (запись, снимок, звук, тип потока, развернуть, закрыть),
// меню ПКМ, индикатор ручной записи.
class VideoGrid : public QOpenGLWidget, protected QOpenGLFunctions {
    Q_OBJECT
public:
    explicit VideoGrid(DeviceStore *store, QWidget *parent = nullptr);
    ~VideoGrid() override;

    static constexpr const char *kMimeTree = "application/x-camviewer-items";
    static constexpr const char *kMimeCell = "application/x-camviewer-cell";

    void loadView(const ViewInfo &view);
    QVector<QString> cells() const;
    QVector<int> streamModes() const; // выбор потока по ячейкам (для сохранения раскладки)
    void muteAudio();                 // выключить звук (смена плитки, выход из полного окна / экрана)
    // Окно спрятано (трей): живые потоки отпускаются (не тратим сеть и процессор), раскладка остаётся;
    // ручная запись продолжается. false — подключиться снова
    void setSuspended(bool on);
    QString layoutName() const { return layout_.name; }
    void setLayoutName(const QString &name);

    void assignCamera(int cell, const QString &camId);
    void placeCameras(const QVector<QString> &ids, int startCell);
    void clearAll();
    int selectedCell() const { return selected_; }
    int firstFreeCell() const;

    void reloadDevice(const QString &deviceId);
    void restartAll();

    void setShowInfo(bool on) { showInfo_ = on; update(); }
    void setEditable(bool on) { editable_ = on; } // оператор не переименовывает каналы
    bool showInfo() const { return showInfo_; }
    // Растягивать картинку на всю плитку (как в SmartPSS) или сохранять пропорции
    void setStretch(bool on) { stretch_ = on; update(); }
    bool stretch() const { return stretch_; }
    void toggleMaximize(int cell);

    // Действия с плиткой (меню, панель, горячие клавиши)
    void toggleAudio(int cell);
    void toggleRecording(int cell);
    QImage frameImage(int cell);
    void takeSnapshot(int cell);
    int recordingCount() const;
    void stopAllRecordings();

    // Режим архива: адрес потока даёт страница архива (по текущему времени воспроизведения)
    void setArchiveMode(std::function<QString(const CameraInfo &, QString *)> urlProvider);
    void syncArchiveTile(int cell, const QDateTime &time, const QDateTime &recordEnd, const QString &status);
    int archiveSpeed() const { return archiveSpeed_; }
    void setArchiveSpeed(int speed) { archiveSpeed_ = speed; }
    bool archiveMode() const { return bool(archiveUrl_); }
    void setPaused(bool on, bool keepPreview = false);
    bool paused() const { return paused_; }
    QDateTime archiveTime() const;
    double tilePosition(int cell) const; // секунд от начала воспроизведения, -1 — нет
    bool tileEnded(int cell) const;
    int tileCount() const { return tiles_.size(); }
    QImage archivePreview(const QString &id);
    static QImage previewImage(const FramePtr &frame, double dar = 0, int maxWidth = 960);
    QString tileCamera(int cell) const { return cell >= 0 && cell < tiles_.size() ? tiles_[cell].camId : QString(); }

signals:
    void cellsChanged();
    void stats(int streams, int playing);
    void fullscreenRequested();
    void stretchChanged(bool on);
    void exportRequested(const QString &camId); // архив: выгрузить фрагмент канала
    void archiveRequested(const QString &camId); // живой просмотр: открыть архив этого канала
    void propertiesRequested(const QString &camId); // окно «Свойства» устройства канала
    void renameRequested(const QString &camId);     // своё имя канала (на этом ПК)
    void ptzRequested(const QString &camId);        // окно управления поворотной камерой
    void folderBlocked(const QString &preferred, const QString &used); // запись в папку запрещена системой
    void message(const QString &text); // для строки состояния

protected:
    void initializeGL() override;
    void paintGL() override;
    void resizeGL(int w, int h) override;

    void mousePressEvent(QMouseEvent *e) override;
    void mouseMoveEvent(QMouseEvent *e) override;
    void mouseReleaseEvent(QMouseEvent *e) override;
    void mouseDoubleClickEvent(QMouseEvent *e) override;
    void leaveEvent(QEvent *e) override;
    void contextMenuEvent(QContextMenuEvent *e) override;
    void keyPressEvent(QKeyEvent *e) override;
    void dragEnterEvent(QDragEnterEvent *e) override;
    void dragMoveEvent(QDragMoveEvent *e) override;
    void dragLeaveEvent(QDragLeaveEvent *e) override;
    void dropEvent(QDropEvent *e) override;

private:
    bool allowed(const QString &camId) const;
    static QRect diskBadgeRect(const QRect &tile);
    bool diskTip_ = false; // показана подсказка значка диска
    enum class Force { Auto, Main, Sub };
    enum class BarBtn { None, Record, Snapshot, Audio, Stream, Maximize, Close };
    struct Tile {
        QString camId;
        std::shared_ptr<StreamDecoder> stream;
        std::shared_ptr<StreamDecoder> pending;
        std::shared_ptr<StreamDecoder> gridStream; // подключение к доп. потоку, пока плитка развёрнута
        std::shared_ptr<StreamDecoder> recStream; // основной поток для записи
        bool usingMain = false;
        bool pendingMain = false;
        Force force = Force::Auto;
        bool audio = false;
        uint64_t seq = 0;
        QString archiveStatus;
        QImage pausedPreview;
        QDateTime archiveEnd, archiveStart;
        bool archiveResynced = false;
        GLuint tex[3] = {0, 0, 0};
        int texW[3] = {0, 0, 0};
        int texH[3] = {0, 0, 0};
        int fmt = -1;             // формат текстур; kFmtGpu — своя текстура D3DInterop (zero-copy)
        unsigned gpuTex = 0;      // текстура GL текстуры декодера (zero-copy), рисуется только при gpuHeld
        bool gpuHeld = false;
        int fw = 0, fh = 0;
        double dar = 0;
        float sx = 1.f;
        bool fullRange = false;
        bool bt709 = false;
        bool subBroken = false;
        qint64 subStartMs = 0;
        // Слабая сеть: обрывы/выбросы основного потока за последние 2 мин; при частых — временно доп. поток
        const StreamDecoder *troubleStream = nullptr;
        int seenTrouble = 0;
        QVector<qint64> trouble;
        qint64 degradedUntil = 0;
        QString toast;        // короткое сообщение на плитке («Снимок сохранён»)
        qint64 toastUntil = 0;
        qint64 recStartMs = 0;
        QString recFile;
    };

    QRect cellRect(int i) const;
    bool cellVisible(int i) const;
    int cellAt(const QPoint &p) const;
    QVector<QPair<BarBtn, QRect>> barButtons(int i) const;
    BarBtn barButtonAt(int i, const QPoint &p) const;
    bool barVisible(int i) const;
    void releaseTile(Tile &t);
    void resetTile(Tile &t);
    void deleteTextures(Tile &t);
    void refreshStreams();
    void updateTileStream(int i);
    void tick();
    void upload(Tile &t, const AVFrame *f);
    bool takeGpu(Tile &t); // zero-copy: взять готовую текстуру декодера; false — прежний путь
    void prepareTile(Tile &t, const QRect &r); // новый кадр → текстура (до блокировки интеропа)
    void drawTile(Tile &t, const QRect &r);
    void releaseGpu();
    void drawOverlay(QPainter &p, int i, const QRect &r);
    void drawBar(QPainter &p, int i, const QRect &r, const CameraInfo &cam);
    void showToast(int cell, const QString &text);
    void setForce(int cell, Force f);
    void setSelected(int cell);       // выбор плитки; звук другой плитки выключается
    void barAction(int cell, BarBtn b, const QPoint &globalPos);
    void streamMenu(QMenu *m, int cell);
    void reconnect(int cell);
    QString outputDir(const QString &base, const QString &fallbackName, const QString &camName);
    QVector<QString> idsFromMime(const QMimeData *md) const;

    DeviceStore *store_;
    bool editable_ = true;
    bool suspended_ = false;
    LayoutTemplate layout_;
    QVector<Tile> tiles_;
    int maximized_ = -1;
    int selected_ = -1;
    int dropCell_ = -1;
    int hoverCell_ = -1;
    BarBtn hoverBtn_ = BarBtn::None;
    BarBtn pressBtn_ = BarBtn::None;
    QPoint pressPos_;
    int pressCell_ = -1;
    bool showInfo_ = false;
    bool stretch_ = true;
    QHash<QString, double> mainDar_;
    std::function<QString(const CameraInfo &, QString *)> archiveUrl_;
    int archiveSpeed_ = 1;
    bool paused_ = false; // пропорции основного потока камеры (доп. поток бывает 352x288)
    bool glReady_ = false;

    QOpenGLShaderProgram progNv12_;
    QOpenGLShaderProgram progYuv_;
    QOpenGLShaderProgram progRgb_;
    std::unique_ptr<D3DInterop> dx_; // zero-copy вывод D3D11VA (Windows, Desktop GL); нет — прежний путь
    std::vector<std::pair<std::shared_ptr<D3DFrameOut>, D3DFrameOut::View>> gpuHeld_; // взятые на кадр текстуры
    qint64 dxCollectMs_ = 0;

    QTimer tickTimer_;
    QTimer refreshTimer_;
    int slowCounter_ = 0;
    qint64 lastPaintMs_ = 0; // ограничение частоты перерисовки на больших стенах (узкое место — поток интерфейса)
};
