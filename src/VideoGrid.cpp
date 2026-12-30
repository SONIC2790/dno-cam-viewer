#include "VideoGrid.h"
#include "RecServer.h"
#include "Ptz.h"
#include "DeviceStore.h"
#include "AudioOutput.h"
#include "StreamManager.h"
#include "Theme.h"
#include "StreamLog.h"
#include <QOpenGLContext>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}

#include <QApplication>
#include <QContextMenuEvent>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QStandardPaths>
#include <QImage>
#include <QLinearGradient>
#include <QTimer>
#include <QToolTip>
#include "DiskHealth.h"
#include <QDrag>
#include <QGenericMatrix>
#include <QMenu>
#include <QMimeData>
#include <QPainter>
#include <QVector3D>

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>

namespace {

const char *kVertex = R"(
attribute vec2 aPos;
attribute vec2 aTex;
varying vec2 vTex;
void main() {
    vTex = aTex;
    gl_Position = vec4(aPos, 0.0, 1.0);
}
)";

const char *kFragNv12 = R"(
#ifdef GL_ES
precision mediump float;
#endif
varying vec2 vTex;
uniform sampler2D tY;
uniform sampler2D tUV;
uniform mat3 uM;
uniform vec3 uOff;
void main() {
    float y = texture2D(tY, vTex).r;
    vec4 c = texture2D(tUV, vTex);
    vec3 yuv = vec3(y, c.r, c.a) - uOff;
    gl_FragColor = vec4(clamp(uM * yuv, 0.0, 1.0), 1.0);
}
)";

const char *kFragYuv = R"(
#ifdef GL_ES
precision mediump float;
#endif
varying vec2 vTex;
uniform sampler2D tY;
uniform sampler2D tU;
uniform sampler2D tV;
uniform mat3 uM;
uniform vec3 uOff;
void main() {
    vec3 yuv = vec3(texture2D(tY, vTex).r, texture2D(tU, vTex).r, texture2D(tV, vTex).r) - uOff;
    gl_FragColor = vec4(clamp(uM * yuv, 0.0, 1.0), 1.0);
}
)";

// Zero-copy: готовая текстура RGB от видеопроцессора D3D11 (D3DInterop)
const char *kFragRgb = R"(
#ifdef GL_ES
precision mediump float;
#endif
varying vec2 vTex;
uniform sampler2D tRGB;
void main() {
    gl_FragColor = vec4(texture2D(tRGB, vTex).rgb, 1.0);
}
)";

constexpr int kFmtGpu = -100; // Tile::fmt: текстура плитки — своя текстура D3DInterop

// Матрицы YUV -> RGB (построчно).
QMatrix3x3 colorMatrix(bool bt709, bool full)
{
    float m[9];
    if (full) { // BT.601 full range (JPEG)
        const float v[9] = {1.f, 0.f, 1.402f, 1.f, -0.344f, -0.714f, 1.f, 1.772f, 0.f};
        std::copy(v, v + 9, m);
    } else if (bt709) {
        const float v[9] = {1.164f, 0.f, 1.793f, 1.164f, -0.213f, -0.533f, 1.164f, 2.112f, 0.f};
        std::copy(v, v + 9, m);
    } else {
        const float v[9] = {1.164f, 0.f, 1.596f, 1.164f, -0.392f, -0.813f, 1.164f, 2.017f, 0.f};
        std::copy(v, v + 9, m);
    }
    return QMatrix3x3(m);
}

} // namespace

static QString safeFileName(QString s)
{
    static const QString bad = QStringLiteral("\\/:*?\"<>|");
    for (QChar &c : s)
        if (bad.contains(c) || c.unicode() < 32)
            c = '_';
    s = s.trimmed();
    return s.isEmpty() ? QStringLiteral("camera") : s;
}

// Можно ли создать файл в папке (Защитник Windows с «контролируемым доступом к папкам»
// молча запрещает запись в «Изображения»/«Видео»/«Документы» незнакомым программам)
static bool canWriteTo(const QString &dir)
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

// Папка для записи/снимков камеры: основная из настроек, при запрете — резервная в профиле программы
QString VideoGrid::outputDir(const QString &base, const QString &fallbackName, const QString &camName)
{
    const QString preferred = base + "/" + camName;
    if (canWriteTo(preferred))
        return preferred;
    const QString fb = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/" + fallbackName +
                       "/" + camName;
    if (canWriteTo(fb)) {
        emit folderBlocked(QDir::toNativeSeparators(base), QDir::toNativeSeparators(fb));
        return fb;
    }
    return QString();
}

VideoGrid::VideoGrid(DeviceStore *store, QWidget *parent) : QOpenGLWidget(parent), store_(store)
{
    setAcceptDrops(true);
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);
    layout_ = LayoutTemplate::byName("4x4");
    tiles_.resize(layout_.cells.size());

    tickTimer_.setInterval(15);
    connect(&tickTimer_, &QTimer::timeout, this, &VideoGrid::tick);
    tickTimer_.start();

    refreshTimer_.setSingleShot(true);
    refreshTimer_.setInterval(300);
    connect(&refreshTimer_, &QTimer::timeout, this, &VideoGrid::refreshStreams);
    // Сменился пользователь или его список камер: недоступные плитки гаснут, доступные подключаются
    connect(store_, &DeviceStore::accessChanged, this, [this] {
        restartAll();
        update();
    });
}

// Значок неисправного диска: левый нижний угол плитки
QRect VideoGrid::diskBadgeRect(const QRect &tile)
{
    const int s = 18;
    return QRect(tile.left() + 4, tile.bottom() - s - 8, s + 6, s + 4);
}

// Право вошедшего пользователя на плитку: в архиве — на архив, иначе — на живое видео
bool VideoGrid::allowed(const QString &camId) const
{
    return store_->visible(camId, archiveUrl_ ? DeviceStore::Right::Archive : DeviceStore::Right::Live);
}

VideoGrid::~VideoGrid()
{
    // Базовый QOpenGLWidget уничтожит контекст уже после уничтожения полей VideoGrid.
    if (context())
        disconnect(context(), &QOpenGLContext::aboutToBeDestroyed, this, nullptr);
    AudioOutput::instance().setSource(nullptr);
    makeCurrent();
    releaseGpu();
    for (auto &t : tiles_)
        releaseTile(t);
    doneCurrent();
}

// ---------------- Раскладка и камеры ----------------

void VideoGrid::loadView(const ViewInfo &view)
{
    maximized_ = -1;
    selected_ = -1;
    makeCurrent();
    for (auto &t : tiles_)
        releaseTile(t);
    doneCurrent();
    layout_ = LayoutTemplate::byName(view.layout);
    tiles_.clear();
    tiles_.resize(layout_.cells.size());
    for (int i = 0; i < tiles_.size() && i < view.cells.size(); ++i)
        if (store_->channel(view.cells[i], nullptr)) {
            tiles_[i].camId = view.cells[i];
            const int m = i < view.streams.size() ? view.streams[i] : 0;
            tiles_[i].force = m == 1 ? Force::Main : m == 2 ? Force::Sub : Force::Auto;
        }
    refreshStreams();
    update();
}

QVector<int> VideoGrid::streamModes() const
{
    QVector<int> out;
    for (const auto &t : tiles_)
        out.push_back(t.camId.isEmpty() ? 0 : t.force == Force::Main ? 1 : t.force == Force::Sub ? 2 : 0);
    return out;
}

void VideoGrid::muteAudio()
{
    for (auto &t : tiles_)
        if (t.audio) {
            t.audio = false;
            if (t.stream)
                t.stream->setAudioEnabled(false);
            if (t.pending)
                t.pending->setAudioEnabled(false);
        }
    AudioOutput::instance().setSource(nullptr);
}

void VideoGrid::setSelected(int cell)
{
    if (cell == selected_)
        return;
    // Звук — только у выбранной плитки: ушли с плитки — звук выключается
    if (selected_ >= 0 && selected_ < tiles_.size() && tiles_[selected_].audio)
        muteAudio();
    selected_ = cell;
    update();
}

QVector<QString> VideoGrid::cells() const
{
    QVector<QString> out;
    for (const auto &t : tiles_)
        out.push_back(t.camId);
    return out;
}

void VideoGrid::setLayoutName(const QString &name)
{
    makeCurrent();
    const LayoutTemplate next = LayoutTemplate::byName(name);
    // Лишние плитки освобождаем, оставшиеся сохраняют камеры и потоки.
    for (int i = next.cells.size(); i < tiles_.size(); ++i)
        releaseTile(tiles_[i]);
    doneCurrent();
    layout_ = next;
    tiles_.resize(layout_.cells.size());
    maximized_ = -1;
    if (selected_ >= tiles_.size())
        selected_ = -1;
    hoverCell_ = -1;
    refreshStreams();
    update();
    emit cellsChanged();
}

void VideoGrid::assignCamera(int cell, const QString &camId)
{
    if (cell < 0 || cell >= tiles_.size())
        return;
    Tile &t = tiles_[cell];
    if (t.camId == camId)
        return;
    makeCurrent();
    releaseTile(t);
    doneCurrent();
    t.camId = camId;
    updateTileStream(cell);
    update();
    emit cellsChanged();
}

void VideoGrid::placeCameras(const QVector<QString> &ids, int startCell)
{
    if (ids.isEmpty())
        return;
    if (startCell < 0)
        startCell = firstFreeCell() >= 0 ? firstFreeCell() : 0;
    int cell = startCell;
    for (const auto &id : ids) {
        if (cell >= tiles_.size())
            break;
        assignCamera(cell++, id);
    }
}

void VideoGrid::clearAll()
{
    makeCurrent();
    for (auto &t : tiles_)
        releaseTile(t);
    doneCurrent();
    maximized_ = -1;
    update();
    emit cellsChanged();
}

int VideoGrid::firstFreeCell() const
{
    for (int i = 0; i < tiles_.size(); ++i)
        if (tiles_[i].camId.isEmpty())
            return i;
    return -1;
}

void VideoGrid::reloadDevice(const QString &deviceId)
{
    bool removed = false;
    const QString prefix = deviceId + "/";
    for (int i = 0; i < tiles_.size(); ++i) {
        Tile &t = tiles_[i];
        if (!t.camId.startsWith(prefix))
            continue;
        if (!store_->channel(t.camId, nullptr)) { // устройство удалено или каналов стало меньше
            makeCurrent();
            releaseTile(t);
            doneCurrent();
            removed = true;
            continue;
        }
        resetTile(t);
        updateTileStream(i);
    }
    update();
    if (removed)
        emit cellsChanged();
}

void VideoGrid::restartAll()
{
    for (auto &t : tiles_) {
        resetTile(t);
        t.archiveEnd = t.archiveStart = QDateTime();
        t.archiveStatus.clear();
        t.archiveResynced = false;
    }
    refreshStreams();
}

void VideoGrid::toggleMaximize(int cell)
{
    if (cell < 0 || cell >= tiles_.size())
        return;
    if (maximized_ == cell)
        muteAudio(); // выход из полноокононного просмотра — звук не продолжаем
    maximized_ = (maximized_ == cell) ? -1 : cell;
    setSelected(cell);
    refreshStreams();
    update();
}

// Полностью освободить плитку: поток, запись, звук, текстуры
void VideoGrid::releaseTile(Tile &t)
{
    if (t.recStream) {
        t.recStream->stopRecording();
        if (!t.recFile.isEmpty())
            emit message(tr("Запись сохранена: %1").arg(QDir::toNativeSeparators(t.recFile)));
    }
    if (t.audio && t.stream) {
        t.stream->setAudioEnabled(false);
        AudioOutput::instance().setSource(nullptr);
    }
    deleteTextures(t);
    t = Tile();
}

// Переподключить поток, сохранив камеру, режим, звук и запись
void VideoGrid::resetTile(Tile &t)
{
    t.pausedPreview = {};
    if (t.audio && t.stream) {
        t.stream->setAudioEnabled(false);
        AudioOutput::instance().setSource(nullptr);
    }
    t.stream.reset();
    t.pending.reset();
    t.gridStream.reset();
    t.seq = 0;
    t.subBroken = false;
    t.degradedUntil = 0; // ручное переподключение — снова пробуем основной поток
    t.troubleStream = nullptr;
    t.trouble.clear();
}

void VideoGrid::reconnect(int cell)
{
    if (cell < 0 || cell >= tiles_.size())
        return;
    resetTile(tiles_[cell]);
    updateTileStream(cell);
    update();
}

void VideoGrid::deleteTextures(Tile &t)
{
    if (glReady_ && (t.tex[0] || t.tex[1] || t.tex[2]))
        glDeleteTextures(3, t.tex);
    t.gpuTex = 0; // регистрацию снимет D3DInterop::collect, когда текстура перестанет рисоваться
    t.gpuHeld = false;
    for (int k = 0; k < 3; ++k) {
        t.tex[k] = 0;
        t.texW[k] = t.texH[k] = 0;
    }
    t.fmt = -1;
}

// ---------------- Выбор основного / дополнительного потока ----------------

void VideoGrid::setSuspended(bool on)
{
    if (suspended_ == on)
        return;
    suspended_ = on;
    if (on) {
        muteAudio();
        for (auto &t : tiles_) {
            t.stream.reset();
            t.pending.reset();
            t.gridStream.reset();
            t.seq = 0;
        }
    } else {
        refreshStreams();
    }
    update();
}

void VideoGrid::refreshStreams()
{
    for (int i = 0; i < tiles_.size(); ++i)
        updateTileStream(i);
}

void VideoGrid::updateTileStream(int i)
{
    Tile &t = tiles_[i];
    if (suspended_) {
        t.stream.reset();
        t.pending.reset();
        t.gridStream.reset();
        return;
    }
    CameraInfo camInfo;
    if (t.camId.isEmpty() || !allowed(t.camId) || !store_->channel(t.camId, &camInfo) || camInfo.mainUrl.isEmpty()) {
        t.stream.reset();
        t.pending.reset();
        t.gridStream.reset();
        return;
    }
    // Скрытые плитки живого просмотра держат соединение, но приостанавливают выдачу кадров.
    if (!cellVisible(i)) {
        if (t.audio && t.stream) {
            t.stream->setAudioEnabled(false);
            AudioOutput::instance().setSource(nullptr);
        }
        t.pending.reset();
        if (archiveUrl_) {
            t.stream.reset();
            t.seq = 0;
        } else {
            if (t.gridStream) {
                t.stream = std::move(t.gridStream);
                t.usingMain = false;
                t.seq = 0;
            }
            StreamManager::setViewing(t.stream, false);
        }
        return;
    }
    const CameraInfo *cam = &camInfo;
    auto &mgr = StreamManager::instance();
    if (archiveUrl_) {
        // Архив: всегда основной поток с текущей позиции; на паузе держим последний кадр
        if (paused_ || t.stream || !t.archiveStatus.isEmpty())
            return;
        QString fastUrl;
        const QString url = archiveUrl_(*cam, &fastUrl);
        if (url.isEmpty())
            return;
        t.stream = mgr.acquire(url, cam->tcp, false, true, /*playback*/ true, archiveSpeed_, fastUrl, store_->remote());
        t.usingMain = true;
        t.pending.reset();
        t.seq = 0;
        if (t.audio) {
            t.stream->setAudioEnabled(true);
            AudioOutput::instance().setSource(t.stream.get());
        }
        return;
    }
    StreamManager::setViewing(t.stream, true);
    const qreal dpr = devicePixelRatioF();
    const int tileH = int(cellRect(i).height() * dpr);
    bool wantMain;
    if (t.force == Force::Main)
        wantMain = true;
    else if (t.force == Force::Sub)
        wantMain = false;
    else
        wantMain = (maximized_ == i) || tileH >= store_->mainStreamThreshold();
    // Основной поток не проходит по сети — временно доп. поток (только в автоматическом режиме)
    if (t.force == Force::Auto && t.degradedUntil > QDateTime::currentMSecsSinceEpoch())
        wantMain = false;
    if (cam->subUrl.isEmpty() || (t.subBroken && t.force != Force::Sub))
        wantMain = true;
    if (!wantMain && (!t.stream || t.usingMain))
        t.subStartMs = QDateTime::currentMSecsSinceEpoch();

    if (!t.stream) {
        t.stream = mgr.acquire(buildStreamUrl(*cam, wantMain), cam->tcp, !wantMain, true, false, 1, {}, store_->remote());
        t.usingMain = wantMain;
        t.pending.reset();
        t.seq = 0;
        if (t.audio) {
            t.stream->setAudioEnabled(true);
            AudioOutput::instance().setSource(t.stream.get());
        }
        return;
    }
    if (wantMain == t.usingMain) {
        t.pending.reset();
        if (maximized_ < 0)
            t.gridStream.reset();
        return;
    }
    if (t.pending && t.pendingMain == wantMain)
        return;
    auto next = mgr.acquire(buildStreamUrl(*cam, wantMain), cam->tcp, !wantMain, true, false, 1, {}, store_->remote());
    if (maximized_ < 0)
        t.gridStream.reset(); // соединение уже удерживает next, если это доп. поток
    if (next == t.stream) { // у камеры один поток
        t.usingMain = wantMain;
        t.pending.reset();
        return;
    }
    t.pending = next;
    t.pendingMain = wantMain;
}

void VideoGrid::setForce(int cell, Force f)
{
    if (cell < 0 || cell >= tiles_.size())
        return;
    Tile &t = tiles_[cell];
    t.force = f;
    if (f == Force::Sub)
        t.subBroken = false;
    updateTileStream(cell);
    update();
    emit cellsChanged(); // выбор потока сохраняется в раскладке
}

void VideoGrid::tick()
{
    bool dirty = false;
    int streams = 0, playing = 0;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (int i = 0; i < tiles_.size(); ++i) {
        Tile &t = tiles_[i];
        if (!cellVisible(i))
            continue;
        if (t.pending && t.pending->seq() > 0) {
            // Звук переезжает на новый поток вместе с картинкой
            if (t.audio) {
                if (t.stream)
                    t.stream->setAudioEnabled(false);
                t.pending->setAudioEnabled(true);
                AudioOutput::instance().setSource(t.pending.get());
            }
            if (!archiveUrl_ && maximized_ == i && t.pendingMain && !t.usingMain && t.stream) {
                StreamManager::setViewing(t.stream, false);
                t.gridStream = std::move(t.stream);
            }
            t.stream = std::move(t.pending);
            t.pending.reset();
            t.usingMain = t.pendingMain;
            t.seq = 0;
            dirty = true;
        }
        // Доп. поток не подключается (выключен на камере, нет прав): за 12 с ни кадра и уже 2+ неудачных попытки —
        // переходим на основной. Медленный доп. поток (1 к/с, редкие ключевые кадры) сломанным не считается:
        // в маленьких плитках остаётся доп. поток
        if (!t.subBroken && t.force != Force::Sub && t.subStartMs > 0 && now - t.subStartMs > 12000) {
            const bool waitingSubCurrent = t.stream && !t.usingMain && t.stream->seq() == 0 && t.stream->failures() >= 2;
            const bool waitingSubPending = t.pending && !t.pendingMain && t.pending->seq() == 0 && t.pending->failures() >= 2;
            if (waitingSubCurrent || waitingSubPending) {
                t.subBroken = true;
                t.pending.reset();
                if (waitingSubCurrent) {
                    if (t.audio)
                        t.stream->setAudioEnabled(false);
                    t.stream.reset();
                }
                updateTileStream(i);
                dirty = true;
                t.subStartMs = 0;
            } else {
                // Доп. поток дал кадр — следить больше незачем; ещё подключается — проверим позже
                const bool subGotFrame = (t.stream && !t.usingMain && t.stream->seq() > 0) ||
                                         (t.pending && !t.pendingMain && t.pending->seq() > 0);
                const bool waitingSub = (t.stream && !t.usingMain) || (t.pending && !t.pendingMain);
                if (subGotFrame || !waitingSub)
                    t.subStartMs = 0;
            }
        }
        if (!t.stream)
            continue;
        // Темп показа по размеру плитки: на стене из мелких плиток незачем тянуть из GPU и грузить текстуру по 25 к/с.
        // Развёрнутая камера, архив и крупные плитки — полный темп (0). Главный выигрыш нагрузки именно здесь.
        int showFps = 0;
        if (maximized_ < 0 && !archiveUrl_) {
            const int h = cellRect(i).height();
            if (h < 150)
                showFps = 20;
            else if (h < 240)
                showFps = 25;
        }
        t.stream->setMaxFps(showFps);
        // Zero-copy: декодер сам готовит текстуру размером с плитку (с учётом масштаба Windows)
        if (dx_ && dx_->available()) {
            const QRect cr = cellRect(i);
            const double dpr = devicePixelRatioF();
            t.stream->setGpuTarget(std::max(2, int(cr.width() * dpr)), std::max(2, int(cr.height() * dpr)));
        } else {
            t.stream->setGpuTarget(0, 0);
        }
        // ---- Слабая сеть ----
        if (!archiveUrl_) {
            if (t.troubleStream != t.stream.get()) { // другой поток — счёт заново
                t.troubleStream = t.stream.get();
                t.seenTrouble = t.stream->drops() + t.stream->lagDrops();
                t.trouble.clear();
            }
            const int troubleNow = t.stream->drops() + t.stream->lagDrops();
            for (; t.seenTrouble < troubleNow; ++t.seenTrouble)
                t.trouble.push_back(now);
            while (!t.trouble.isEmpty() && now - t.trouble.first() > 120000)
                t.trouble.removeFirst();
            // 3 сбоя основного потока за 2 мин — переходим на доп. поток на 5 мин
            if (t.usingMain && t.force == Force::Auto && !t.subBroken && t.trouble.size() >= 3 &&
                maximized_ != i) {
                CameraInfo cam;
                if (store_->channel(t.camId, &cam) && !cam.subUrl.isEmpty() && cam.subUrl != cam.mainUrl) {
                    t.degradedUntil = now + 300000;
                    t.trouble.clear();
                    showToast(i, tr("Сеть перегружена — временно доп. поток"));
                    updateTileStream(i);
                    dirty = true;
                }
            }
            if (t.degradedUntil > 0 && now >= t.degradedUntil) { // пробуем вернуться на основной
                t.degradedUntil = 0;
                updateTileStream(i);
            }
        }
        ++streams;
        if (t.stream->state() == StreamDecoder::State::Playing)
            ++playing;
        if (cellVisible(i) && t.stream->seq() != t.seq)
            dirty = true;
    }
    // Надписи о состоянии, таймер записи, всплывающие сообщения — раз в ~0.5 с
    if (++slowCounter_ >= 33) {
        slowCounter_ = 0;
        dirty = true;
        emit stats(streams, playing);
    }
    // Ограничение частоты перерисовки на больших стенах. Упор не в декодеры (ЦП/GPU ~25 % на 100 камерах),
    // а в поток интерфейса: каждая перерисовка грузит текстуры и рисует надписи всех видимых плиток, при vsync
    // всё сериализуется и общий темп падает — получается неровное «слайдшоу». Ровные 15–30 к/с на обзорной стене
    // выглядят лучше дёрганых 5–10. Развёрнутая камера (одна видимая) — без ограничения, полный темп.
    int minPaintMs = 0;
    if (maximized_ < 0) {
        if (streams > 48)
            minPaintMs = 40; // тик 15 мс → ~22 к/с
        else if (streams > 24)
            minPaintMs = 30; // ~33 к/с
        else if (streams > 12)
            minPaintMs = 25; // ~33 к/с
    }
    if (dirty && now - lastPaintMs_ >= minPaintMs) {
        lastPaintMs_ = now;
        update();
    }
}

// ---------------- Действия с плиткой ----------------

void VideoGrid::showToast(int cell, const QString &text)
{
    if (cell < 0 || cell >= tiles_.size())
        return;
    tiles_[cell].toast = text;
    tiles_[cell].toastUntil = QDateTime::currentMSecsSinceEpoch() + 2500;
    update();
}

void VideoGrid::toggleAudio(int cell)
{
    if (cell < 0 || cell >= tiles_.size() || tiles_[cell].camId.isEmpty() || !allowed(tiles_[cell].camId))
        return;
    if (archiveSpeed_ > 1) {
        showToast(cell, tr("Звук доступен на скорости 1×"));
        return;
    }
    Tile &t = tiles_[cell];
    if (t.audio) {
        t.audio = false;
        if (t.stream)
            t.stream->setAudioEnabled(false);
        AudioOutput::instance().setSource(nullptr);
        showToast(cell, tr("Звук выключен"));
        return;
    }
    // Звучит только одна камера
    for (auto &o : tiles_) {
        if (o.audio) {
            o.audio = false;
            if (o.stream)
                o.stream->setAudioEnabled(false);
        }
    }
    t.audio = true;
    if (t.stream) {
        t.stream->setAudioEnabled(true);
        AudioOutput::instance().setSource(t.stream.get());
    }
    if (t.stream && t.stream->audioSearching()) {
        // Звук MJPEG-камеры ищется на отдельных адресах HTTP — ответ позже
        showToast(cell, tr("Поиск звука…"));
        std::weak_ptr<StreamDecoder> wd = t.stream;
        auto check = std::make_shared<std::function<void(int)>>();
        std::weak_ptr<std::function<void(int)>> wc = check; // без цикла ссылок: держит только таймер
        *check = [this, cell, wd, wc](int left) {
            auto d = wd.lock();
            if (!d || cell >= tiles_.size() || tiles_[cell].stream != d || !tiles_[cell].audio)
                return;
            if (d->audioSearching() && left > 0) {
                if (auto c = wc.lock())
                    QTimer::singleShot(500, this, [c, left] { (*c)(left - 1); });
                return;
            }
            showToast(cell, d->hasAudio() ? tr("Звук включён") : tr("Звук у камеры не найден (подробности — в журнале потоков)"));
        };
        QTimer::singleShot(500, this, [check] { (*check)(80); });
    } else if (t.stream && t.stream->state() == StreamDecoder::State::Playing && !t.stream->hasAudio()) {
        showToast(cell, tr("В потоке нет звука"));
    } else {
        showToast(cell, tr("Звук включён"));
    }
}

void VideoGrid::toggleRecording(int cell)
{
    if (cell < 0 || cell >= tiles_.size() || tiles_[cell].camId.isEmpty() || !allowed(tiles_[cell].camId))
        return;
    Tile &t = tiles_[cell];
    if (archiveUrl_ && !t.recStream) {
        emit exportRequested(t.camId); // в архиве — полноценный экспорт с выбором периода и сжатия
        return;
    }
    if (t.recStream) {
        const QString file = t.recStream->recordingFile();
        t.recStream->stopRecording();
        t.recStream.reset();
        t.recStartMs = 0;
        const QString shown = QDir::toNativeSeparators(file.isEmpty() ? t.recFile : file);
        t.recFile.clear();
        showToast(cell, tr("Запись остановлена"));
        emit message(tr("Запись сохранена: %1").arg(shown));
        update();
        return;
    }
    CameraInfo cam;
    if (!store_->channel(t.camId, &cam) || cam.mainUrl.isEmpty())
        return;
    const QString name = safeFileName(cam.name);
    const QString dir = outputDir(store_->recordDir(), tr("Записи"), name);
    if (dir.isEmpty()) {
        showToast(cell, tr("Нет доступа к папке записи"));
        emit message(tr("Нет доступа к папке: %1").arg(QDir::toNativeSeparators(store_->recordDir())));
        return;
    }
    const QString base = dir + "/" + name + "_" + QDateTime::currentDateTime().toString("yyyy-MM-dd_HH-mm-ss");
    // Пишется основной поток без перекодирования; его видео не декодируется, если его не смотрят
    const QString recUrl = archiveUrl_ ? archiveUrl_(cam, nullptr) : buildStreamUrl(cam, true);
    if (recUrl.isEmpty())
        return;
    t.recStream = StreamManager::instance().acquire(recUrl, cam.tcp, false, /*view*/ false, bool(archiveUrl_), 1, {}, store_->remote());
    t.recStream->startRecording(base);
    t.recStartMs = QDateTime::currentMSecsSinceEpoch();
    t.recFile = base;
    showToast(cell, archiveUrl_ ? tr("Сохранение фрагмента начато") : tr("Ручная запись начата"));
    emit message(tr("Запись: %1").arg(QDir::toNativeSeparators(dir)));
    update();
}

int VideoGrid::recordingCount() const
{
    int n = 0;
    for (const auto &t : tiles_)
        if (t.recStream)
            ++n;
    return n;
}

void VideoGrid::stopAllRecordings()
{
    for (int i = 0; i < tiles_.size(); ++i)
        if (tiles_[i].recStream)
            toggleRecording(i);
}

QImage VideoGrid::archivePreview(const QString &id)
{
    for (const auto &t : tiles_) {
        if (t.camId != id) continue;
        if (!t.pausedPreview.isNull()) return t.pausedPreview;
        if (t.stream) {
            const auto image = previewImage(t.stream->latestCpu(nullptr), t.dar);
            if (!image.isNull()) return image;
        }
    }
    return {};
}

QImage VideoGrid::frameImage(int cell)
{
    if (cell < 0 || cell >= tiles_.size() || !tiles_[cell].stream) return {};
    const auto &t = tiles_[cell];
    const double dar = (!t.usingMain && mainDar_.contains(t.camId)) ? mainDar_.value(t.camId) : t.dar;
    return previewImage(t.stream->latestCpu(nullptr), dar, 0);
}

QImage VideoGrid::previewImage(const FramePtr &f, double dar, int maxWidth)
{
    if (!f || f->width <= 0 || f->height <= 0) {
        return {};
    }
    const int width = maxWidth ? std::min(maxWidth, f->width) : f->width;
    const int height = std::max(1, qRound(double(f->height) * width / f->width));
    SwsContext *sws = sws_getContext(f->width, f->height, AVPixelFormat(f->format), width, height,
                                     AV_PIX_FMT_RGB24, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws) {
        return {};
    }
    QImage img(width, height, QImage::Format_RGB888);
    if (img.isNull()) { sws_freeContext(sws); return {}; }
    uint8_t *dst[4] = {img.bits(), nullptr, nullptr, nullptr};
    int dstStride[4] = {int(img.bytesPerLine()), 0, 0, 0};
    sws_scale(sws, f->data, f->linesize, 0, f->height, dst, dstStride);
    sws_freeContext(sws);
    // Неквадратные пиксели (352×288, 704×576 у доп. потока) — приводим к пропорциям основного потока
    if (dar > 0) {
        const int w = int(std::lround(height * dar));
        if (std::abs(w - width) > 4)
            img = img.scaled(w, height, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    }

    return img;
}

void VideoGrid::takeSnapshot(int cell)
{
    if (cell < 0 || cell >= tiles_.size() || !tiles_[cell].stream)
        return;
    Tile &t = tiles_[cell];
    const auto img = frameImage(cell);
    if (img.isNull()) {
        showToast(cell, tr("Нет изображения"));
        return;
    }
    CameraInfo cam;
    store_->channel(t.camId, &cam);
    const QString name = safeFileName(cam.name);
    const QString dir = outputDir(store_->snapshotDir(), tr("Снимки"), name);
    if (dir.isEmpty()) {
        showToast(cell, tr("Нет доступа к папке снимков"));
        emit message(tr("Нет доступа к папке: %1").arg(QDir::toNativeSeparators(store_->snapshotDir())));
        return;
    }
    const QString file =
        dir + "/" + name + "_" + QDateTime::currentDateTime().toString("yyyy-MM-dd_HH-mm-ss-zzz") + ".jpg";
    if (img.save(file, "JPG", 95)) {
        showToast(cell, tr("Снимок сохранён"));
        emit message(tr("Снимок: %1").arg(QDir::toNativeSeparators(file)));
    } else {
        showToast(cell, tr("Не удалось сохранить снимок"));
    }
}
// ---------------- Геометрия ----------------

QRect VideoGrid::cellRect(int i) const
{
    if (maximized_ >= 0)
        return i == maximized_ ? rect() : QRect();
    if (i < 0 || i >= layout_.cells.size())
        return QRect();
    const QRect c = layout_.cells[i];
    const int W = width(), H = height();
    const int x0 = c.x() * W / layout_.cols, x1 = (c.x() + c.width()) * W / layout_.cols;
    const int y0 = c.y() * H / layout_.rows, y1 = (c.y() + c.height()) * H / layout_.rows;
    return QRect(x0, y0, x1 - x0, y1 - y0);
}

bool VideoGrid::cellVisible(int i) const { return maximized_ < 0 || maximized_ == i; }

int VideoGrid::cellAt(const QPoint &p) const
{
    for (int i = 0; i < tiles_.size(); ++i)
        if (cellVisible(i) && cellRect(i).contains(p))
            return i;
    return -1;
}

// ---------------- OpenGL ----------------

void VideoGrid::initializeGL()
{
    initializeOpenGLFunctions();
    auto build = [](QOpenGLShaderProgram &p, const char *frag) {
        p.addShaderFromSourceCode(QOpenGLShader::Vertex, kVertex);
        p.addShaderFromSourceCode(QOpenGLShader::Fragment, frag);
        p.bindAttributeLocation("aPos", 0);
        p.bindAttributeLocation("aTex", 1);
        if (!p.link())
            qWarning("Shader link failed: %s", qPrintable(p.log()));
    };
    build(progNv12_, kFragNv12);
    build(progYuv_, kFragYuv);
    build(progRgb_, kFragRgb);
    glReady_ = true;

    // Zero-copy вывод D3D11VA. Контекст GL пересоздаётся (смена окна верхнего уровня) — интероп заводится заново.
    QString dxWhy;
    releaseGpu();
    dx_.reset(new D3DInterop);
    dx_->init(QOpenGLContext::currentContext(), &dxWhy);
    connect(QOpenGLContext::currentContext(), &QOpenGLContext::aboutToBeDestroyed, this, [this] {
        makeCurrent();
        releaseGpu();
        doneCurrent();
    });

    // Диагностика видеовывода (для перехода на zero-copy D3D11): какой бэкенд GL и доступен ли интероп с D3D11.
    // Строка пишется в streams.log; пользователь присылает её, чтобы выбрать путь без угадывания.
    {
        QOpenGLContext *ctx = QOpenGLContext::currentContext();
        const bool gles = ctx && ctx->isOpenGLES();
        const char *rend = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
        const char *ver = reinterpret_cast<const char *>(glGetString(GL_VERSION));
        // Desktop GL: интероп через WGL_NV_DX_interop2 (поддерживают NVIDIA, AMD, Intel) — проверяем, резолвится ли точка входа
        const bool wglDx = ctx && ctx->getProcAddress("wglDXOpenDeviceNV") != nullptr;
        QString egl;
#ifdef Q_OS_WIN
        if (gles && ctx) {
            // ANGLE: интероп через EGL_ANGLE_d3d_texture_client_buffer — смотрим расширения текущего дисплея
            using GetDisp = void *(*)();
            using QueryStr = const char *(*)(void *, int);
            auto getDisp = reinterpret_cast<GetDisp>(ctx->getProcAddress("eglGetCurrentDisplay"));
            auto query = reinterpret_cast<QueryStr>(ctx->getProcAddress("eglQueryString"));
            if (getDisp && query) {
                const char *e = query(getDisp(), 0x3055 /*EGL_EXTENSIONS*/);
                egl = e ? QString::fromLatin1(e) : QString();
            }
        }
#endif
        StreamLog::write(QStringLiteral("ВИДЕОВЫВОД: бэкенд=%1; RENDERER=%2; VERSION=%3; WGL_NV_DX_interop=%4; ANGLE EGL=%5; zero-copy=%6")
                             .arg(gles ? "ANGLE/GLES" : "Desktop GL")
                             .arg(rend ? rend : "?", ver ? ver : "?")
                             .arg(wglDx ? "есть" : "нет", egl.contains("d3d_texture") ? "d3d_texture есть" : egl.isEmpty() ? "-" : "d3d_texture нет")
                             .arg(dx_->available() ? QStringLiteral("да") : QStringLiteral("нет (%1)").arg(dxWhy)));
    }
}

void VideoGrid::resizeGL(int, int) { refreshTimer_.start(); }

// Освободить все текстуры интеропа и сам интероп (в контексте GL)
void VideoGrid::releaseGpu()
{
    if (!dx_)
        return;
    for (auto &h : gpuHeld_)
        h.first->release(h.second);
    gpuHeld_.clear();
    for (auto &t : tiles_) {
        t.gpuTex = 0;
        t.gpuHeld = false;
        if (t.fmt == kFmtGpu) {
            t.fmt = -1;
            t.seq = 0; // следующий кадр — заново
        }
        if (t.stream)
            t.stream->setGpuTarget(0, 0); // декодеры — обратно на копию через память
    }
    dx_->shutdown();
    dx_.reset();
}

bool VideoGrid::takeGpu(Tile &t)
{
    if (!dx_ || !dx_->available() || !t.stream)
        return false;
    std::shared_ptr<D3DFrameOut> out = t.stream->gpuOut();
    D3DFrameOut::View v;
    if (!out || !out->acquire(&v))
        return false;
    const unsigned gl = dx_->bind(v);
    if (!gl) {
        out->release(v);
        if (dx_->failed()) {
            StreamLog::write(QStringLiteral("ВИДЕОВЫВОД: zero-copy выключен — %1; дальше копией через память")
                                 .arg(dx_->failReason()));
            releaseGpu();
        }
        return false;
    }
    gpuHeld_.push_back({out, v}); // декодер не перезапишет эту текстуру до конца рисования
    if (t.fmt != kFmtGpu) {
        deleteTextures(t);
        t.fmt = kFmtGpu;
    }
    t.gpuTex = gl;
    t.gpuHeld = true;
    t.fw = v.fw;
    t.fh = v.fh;
    t.sx = 1.f;
    t.dar = v.dar > 0 ? v.dar : 16.0 / 9.0;
    return true;
}

void VideoGrid::upload(Tile &t, const AVFrame *f)
{
    const int fmt = f->format;
    const bool nv12 = fmt == AV_PIX_FMT_NV12;
    const int planes = nv12 ? 2 : 3;
    if (t.fmt != fmt) {
        deleteTextures(t);
        t.fmt = fmt;
    }
    if (!t.tex[0])
        glGenTextures(3, t.tex);

    for (int k = 0; k < planes; ++k) {
        if (f->linesize[k] <= 0 || !f->data[k])
            return;
        const bool chroma = k > 0;
        const GLenum glFmt = (nv12 && chroma) ? GL_LUMINANCE_ALPHA : GL_LUMINANCE;
        const int w = (nv12 && chroma) ? f->linesize[k] / 2 : f->linesize[k];
        const int h = chroma ? (f->height + 1) / 2 : f->height;
        glBindTexture(GL_TEXTURE_2D, t.tex[k]);
        if (t.texW[k] != w || t.texH[k] != h) {
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, glFmt, w, h, 0, glFmt, GL_UNSIGNED_BYTE, f->data[k]);
            t.texW[k] = w;
            t.texH[k] = h;
        } else {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, glFmt, GL_UNSIGNED_BYTE, f->data[k]);
        }
    }
    t.fw = f->width;
    t.fh = f->height;
    t.sx = float(f->width) / float(f->linesize[0]);
    double sar = (f->sample_aspect_ratio.num > 0 && f->sample_aspect_ratio.den > 0)
                     ? double(f->sample_aspect_ratio.num) / f->sample_aspect_ratio.den
                     : 1.0;
    t.dar = f->height > 0 ? f->width * sar / f->height : 16.0 / 9.0;
    t.fullRange = f->color_range == AVCOL_RANGE_JPEG || fmt == AV_PIX_FMT_YUVJ420P;
    t.bt709 = f->colorspace == AVCOL_SPC_BT709 ||
              (f->colorspace == AVCOL_SPC_UNSPECIFIED && f->height >= 720);
}

void VideoGrid::prepareTile(Tile &t, const QRect &r)
{
    if (!t.stream && !paused_)
        return;
    Q_UNUSED(r);
    uint64_t seq = 0;
    FramePtr f = t.stream ? t.stream->latest(&seq) : FramePtr();
    // Zero-copy: последняя готовая текстура декодера (каждый кадр рисования — заново, она защищена до unlock)
    if (takeGpu(t)) {
        t.seq = seq;
        return;
    }
    if (f && (seq != t.seq || t.fmt == kFmtGpu)) {
        if (f->format == AV_PIX_FMT_D3D11) {
            // декодер ещё не выдал текстуру (первые кадры) — этот кадр копией через память
            if (FramePtr c = StreamDecoder::toCpu(f.get()))
                upload(t, c.get());
        } else {
            upload(t, f.get());
        }
        t.seq = seq;
    }
}

void VideoGrid::drawTile(Tile &t, const QRect &r)
{
    if (!t.stream && !paused_)
        return;
    const bool gpu = t.fmt == kFmtGpu;
    if (!t.fw || (gpu ? !(t.gpuHeld && t.gpuTex) : (!t.tex[0] || t.fmt < 0)))
        return;

    // Пропорции: у доп. потока (352x288, 704x576) они часто искажены — берём пропорции основного
    double dar = t.dar;
    if (t.usingMain && t.dar > 0)
        mainDar_.insert(t.camId, t.dar);
    else if (mainDar_.contains(t.camId))
        dar = mainDar_.value(t.camId);
    QRectF dst = QRectF(r).adjusted(1, 1, -1, -1);
    const double cellAr = dst.width() / std::max(1.0, dst.height());
    if (stretch_) {
        // заполняем плитку целиком
    } else if (dar > cellAr) {
        const double h = dst.width() / dar;
        dst.setTop(dst.top() + (dst.height() - h) / 2);
        dst.setHeight(h);
    } else {
        const double w = dst.height() * dar;
        dst.setLeft(dst.left() + (dst.width() - w) / 2);
        dst.setWidth(w);
    }
    const float W = float(width()), H = float(height());
    const float x0 = float(dst.left()) / W * 2.f - 1.f, x1 = float(dst.right()) / W * 2.f - 1.f;
    const float y0 = 1.f - float(dst.top()) / H * 2.f, y1 = 1.f - float(dst.bottom()) / H * 2.f;
    const GLfloat pos[8] = {x0, y0, x1, y0, x0, y1, x1, y1};
    const GLfloat tex[8] = {0.f, 0.f, t.sx, 0.f, 0.f, 1.f, t.sx, 1.f};

    if (gpu) {
        progRgb_.bind();
        progRgb_.setUniformValue("tRGB", 0);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, GLuint(t.gpuTex));
        progRgb_.enableAttributeArray(0);
        progRgb_.enableAttributeArray(1);
        progRgb_.setAttributeArray(0, GL_FLOAT, pos, 2);
        progRgb_.setAttributeArray(1, GL_FLOAT, tex, 2);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        progRgb_.disableAttributeArray(0);
        progRgb_.disableAttributeArray(1);
        progRgb_.release();
        return;
    }
    const bool nv12 = t.fmt == AV_PIX_FMT_NV12;
    QOpenGLShaderProgram &p = nv12 ? progNv12_ : progYuv_;
    p.bind();
    p.setUniformValue("uM", colorMatrix(t.bt709, t.fullRange));
    p.setUniformValue("uOff", t.fullRange ? QVector3D(0.f, 0.5f, 0.5f)
                                          : QVector3D(16.f / 255.f, 0.5f, 0.5f));
    p.setUniformValue("tY", 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, t.tex[0]);
    if (nv12) {
        p.setUniformValue("tUV", 1);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, t.tex[1]);
    } else {
        p.setUniformValue("tU", 1);
        p.setUniformValue("tV", 2);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, t.tex[1]);
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, t.tex[2]);
    }
    p.enableAttributeArray(0);
    p.enableAttributeArray(1);
    p.setAttributeArray(0, GL_FLOAT, pos, 2);
    p.setAttributeArray(1, GL_FLOAT, tex, 2);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    p.disableAttributeArray(0);
    p.disableAttributeArray(1);
    p.release();
    glActiveTexture(GL_TEXTURE0);
}

void VideoGrid::paintGL()
{
    QPainter painter(this);
    painter.beginNativePainting();
    glClearColor(0.06f, 0.06f, 0.07f, 1.f);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    // Сначала новые кадры → текстуры (видеопроцессор D3D11 для zero-copy), затем одним вызовом открываем GL доступ
    // ко всем текстурам интеропа и рисуем
    for (int i = 0; i < tiles_.size(); ++i)
        if (cellVisible(i))
            prepareTile(tiles_[i], cellRect(i));
    const bool dxLocked = dx_ && dx_->lockUsed();
    for (int i = 0; i < tiles_.size(); ++i)
        if (cellVisible(i) && tiles_[i].archiveStatus.isEmpty() && (!archiveUrl_ || paused_ || tiles_[i].seq) &&
            (dxLocked || tiles_[i].fmt != kFmtGpu))
            drawTile(tiles_[i], cellRect(i));
    if (dx_)
        dx_->unlockUsed();
    for (auto &h : gpuHeld_) // текстуры снова доступны декодерам
        h.first->release(h.second);
    gpuHeld_.clear();
    for (auto &t : tiles_)
        t.gpuHeld = false;
    if (dx_) {
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        if (nowMs - dxCollectMs_ > 2000) {
            dxCollectMs_ = nowMs;
            dx_->collect();
        }
    }
    // Возвращаем состояние GL, на которое рассчитывает QPainter (иначе портится кэш глифов текста)
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, 0);
    painter.endNativePainting();

    painter.setRenderHint(QPainter::TextAntialiasing);
    for (int i = 0; i < tiles_.size(); ++i)
        if (cellVisible(i))
            drawOverlay(painter, i, cellRect(i));
}

// ---------------- Панель при наведении ----------------

static constexpr int kBarH = 28;
static constexpr int kBtn = 24;

bool VideoGrid::barVisible(int i) const
{
    if (i != hoverCell_ || i < 0 || i >= tiles_.size() || tiles_[i].camId.isEmpty() || !allowed(tiles_[i].camId))
        return false;
    const QRect r = cellRect(i);
    return r.height() >= 70 && r.width() >= 120;
}

QVector<QPair<VideoGrid::BarBtn, QRect>> VideoGrid::barButtons(int i) const
{
    QVector<QPair<BarBtn, QRect>> out;
    if (!barVisible(i))
        return out;
    const QRect r = cellRect(i);
    // Справа налево: закрыть, развернуть, тип потока, звук, снимок, запись
    const BarBtn order[] = {BarBtn::Close, BarBtn::Maximize, BarBtn::Stream,
                            BarBtn::Audio, BarBtn::Snapshot, BarBtn::Record};
    int x = r.right() - 3 - kBtn;
    const int y = r.top() + (kBarH - kBtn) / 2;
    const int minX = r.left() + 60; // место под название
    for (BarBtn b : order) {
        if (b == BarBtn::Stream && archiveUrl_)
            continue;
        if (x < minX)
            break;
        out.push_back({b, QRect(x, y, kBtn, kBtn)});
        x -= kBtn + 1;
    }
    return out;
}

VideoGrid::BarBtn VideoGrid::barButtonAt(int i, const QPoint &p) const
{
    for (const auto &b : barButtons(i))
        if (b.second.contains(p))
            return b.first;
    return BarBtn::None;
}

void VideoGrid::streamMenu(QMenu *sm, int c)
{
    const Tile &t = tiles_[c];
    auto add = [&](const QString &text, Force f) {
        QAction *a = sm->addAction(text, [this, c, f] { setForce(c, f); });
        a->setCheckable(true);
        a->setChecked(t.force == f);
    };
    add(tr("Основной поток"), Force::Main);
    add(tr("Дополнительный поток"), Force::Sub);
    add(tr("Автоматически (по размеру плитки)"), Force::Auto);
}

void VideoGrid::barAction(int c, BarBtn b, const QPoint &globalPos)
{
    switch (b) {
    case BarBtn::Record:
        toggleRecording(c);
        break;
    case BarBtn::Snapshot:
        takeSnapshot(c);
        break;
    case BarBtn::Audio:
        toggleAudio(c);
        break;
    case BarBtn::Stream: {
        QMenu m(this);
        streamMenu(&m, c);
        m.exec(globalPos);
        break;
    }
    case BarBtn::Maximize:
        toggleMaximize(c);
        break;
    case BarBtn::Close:
        assignCamera(c, QString());
        break;
    case BarBtn::None:
        break;
    }
}

static QString btnTip(int b, bool on)
{
    switch (b) {
    case 1: return on ? QObject::tr("Остановить запись") : QObject::tr("Начать запись");
    case 2: return QObject::tr("Снимок");
    case 3: return on ? QObject::tr("Выключить звук") : QObject::tr("Включить звук");
    case 4: return QObject::tr("Тип потока");
    case 5: return on ? QObject::tr("Вернуть в сетку") : QObject::tr("Развернуть");
    case 6: return QObject::tr("Закрыть видео");
    default: return QString();
    }
}

void VideoGrid::drawBar(QPainter &p, int i, const QRect &r, const CameraInfo &cam)
{
    const Tile &t = tiles_[i];
    const QRect bar(r.left(), r.top(), r.width(), kBarH);
    QLinearGradient g(bar.topLeft(), bar.bottomLeft());
    g.setColorAt(0, QColor(10, 12, 15, 225));
    g.setColorAt(1, QColor(10, 12, 15, 185));
    p.setPen(Qt::NoPen);
    p.setBrush(g);
    p.drawRect(bar);

    const auto btns = barButtons(i);
    for (const auto &b : btns) {
        bool on = false;
        QString name;
        QColor col(205, 210, 218);
        switch (b.first) {
        case BarBtn::Record:
            name = archiveUrl_ ? "export" : "rec";
            on = bool(t.recStream);
            if (on)
                col = QColor(240, 70, 60);
            break;
        case BarBtn::Snapshot: name = "snapshot"; break;
        case BarBtn::Audio:
            on = t.audio;
            name = on ? "sound" : "mute";
            if (on)
                col = QColor(80, 180, 255);
            break;
        case BarBtn::Stream: name = "stream"; break;
        case BarBtn::Maximize: name = maximized_ == i ? "restore" : "maximize"; break;
        case BarBtn::Close: name = "close"; break;
        default: break;
        }
        if (b.first == hoverBtn_) {
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(255, 255, 255, 40));
            p.drawRoundedRect(b.second, 3, 3);
            if (b.first == BarBtn::Close)
                col = QColor(255, 120, 110);
            else if (!on)
                col = Qt::white;
        }
        Theme::paintIcon(p, name, col, QRectF(b.second).adjusted(4, 4, -4, -4));
    }

    // Текст: точка состояния, название, поток, адрес
    const int textRight = btns.isEmpty() ? r.right() - 6 : btns.last().second.left() - 6;
    const auto st = t.stream ? t.stream->state() : StreamDecoder::State::Connecting;
    const QColor dot = st == StreamDecoder::State::Playing ? QColor(46, 204, 64)
                       : st == StreamDecoder::State::Connecting ? QColor(255, 180, 60)
                                                                : QColor(231, 76, 60);
    p.setBrush(dot);
    p.setPen(Qt::NoPen);
    p.drawEllipse(QPointF(r.left() + 10.5, bar.center().y() + 0.5), 3.4, 3.4);

    QString detail;
    if (t.stream) {
        detail = t.usingMain ? tr("Основной поток") : tr("Доп. поток");
        QStringList parts;
        if (t.stream->kbps() > 0)
            parts << tr("%1 кбит/с (видео)").arg(t.stream->kbps());
        if (t.fw > 0)
            parts << QString("%1*%2").arg(t.fw).arg(t.fh);
        const QString ci = t.stream->codecInfo();
        if (!ci.isEmpty())
            parts << ci.section(' ', 0, 0); // только кодек
        if (!parts.isEmpty())
            detail += "(" + parts.join(", ") + ")";
    }
    QString host;
    if (const DeviceInfo *d = store_->device(cam.deviceId))
        host = d->host;

    QFont f = p.font();
    QFont fb = f;
    fb.setBold(true);
    const QFontMetrics fmb(fb), fm(f);
    int x = r.left() + 19;
    const int avail = textRight - x;
    const QRect tr0(x, bar.top(), std::max(0, avail), kBarH);
    // Название — приоритетно, остальное по мере места
    QString nm = cam.name;
    const int nameW = std::min(fmb.horizontalAdvance(nm), std::max(30, avail * 3 / 5));
    nm = fmb.elidedText(nm, Qt::ElideRight, nameW);
    p.setFont(fb);
    p.setPen(QColor(240, 242, 245));
    p.drawText(tr0, Qt::AlignVCenter | Qt::AlignLeft, nm);
    x += fmb.horizontalAdvance(nm) + 10;
    p.setFont(f);
    p.setPen(QColor(165, 172, 182));
    QString rest = detail;
    if (!host.isEmpty())
        rest += (rest.isEmpty() ? "" : "   ") + host;
    if (textRight - x > 30)
        p.drawText(QRect(x, bar.top(), textRight - x, kBarH), Qt::AlignVCenter | Qt::AlignLeft,
                   fm.elidedText(rest, Qt::ElideRight, textRight - x));
}

// ---------------- Оверлей плитки ----------------

void VideoGrid::drawOverlay(QPainter &p, int i, const QRect &r)
{
    const Tile &t = tiles_[i];
    CameraInfo cam;
    const bool hasCam = !t.camId.isEmpty() && store_->channel(t.camId, &cam);
    const bool denied = hasCam && !allowed(t.camId); // камера есть в виде, но этому пользователю недоступна
    p.setRenderHint(QPainter::Antialiasing, true);

    QFont font = p.font();
    font.setPointSizeF(r.height() < 160 ? 7.5 : (r.height() < 300 ? 8.5 : 9.0));
    p.setFont(font);
    const QFontMetrics fm(font);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();

    if (denied) {
        if (r.height() > 40) {
            const int s = std::min(22, r.height() / 5);
            const QPoint c = r.center() - QPoint(0, r.height() > 110 ? 8 : 0);
            Theme::paintIcon(p, "lock", QColor(85, 90, 100), QRect(c.x() - s / 2, c.y() - s / 2, s, s));
            if (r.height() > 110) {
                p.setPen(QColor(85, 90, 100));
                p.drawText(QRect(r.left(), c.y() + s / 2 + 4, r.width(), fm.height() + 2), Qt::AlignHCenter,
                           tr("Нет доступа"));
            }
        }
    } else if (!hasCam) {
        // Пустая плитка: значок «+» и подсказка
        if (r.height() > 50) {
            const int rad = std::min(16, r.height() / 6);
            const QPoint c = r.center() - QPoint(0, r.height() > 110 ? 8 : 0);
            p.setPen(QPen(QColor(70, 74, 82), 1.5));
            p.setBrush(Qt::NoBrush);
            p.drawEllipse(c, rad, rad);
            p.drawLine(c - QPoint(rad / 2, 0), c + QPoint(rad / 2, 0));
            p.drawLine(c - QPoint(0, rad / 2), c + QPoint(0, rad / 2));
            if (r.height() > 110) {
                p.setPen(QColor(85, 90, 100));
                p.drawText(QRect(r.left(), c.y() + rad + 4, r.width(), fm.height() + 2), Qt::AlignHCenter,
                           tr("Перетащите камеру"));
            }
        }
    } else {
        const bool hasPicture = t.fw > 0 && (!archiveUrl_ || paused_ || t.seq);
        const auto st = t.stream ? t.stream->state() : StreamDecoder::State::Connecting;
        const bool bar = barVisible(i);
        int topY = r.top() + 4;
        int labelH = fm.height() + 6;

        if (bar) {
            drawBar(p, i, r, cam);
            p.setFont(font);
            topY = r.top() + kBarH + 4;
            labelH = 0;
        } else {
            const QColor dot = st == StreamDecoder::State::Playing ? QColor(46, 204, 64)
                               : st == StreamDecoder::State::Connecting ? QColor(255, 180, 60)
                                                                        : QColor(231, 76, 60);
            // Плашка с названием сверху слева (+ значок звука)
            const int extra = t.audio ? 16 : 0;
            const QString elided = fm.elidedText(cam.name, Qt::ElideRight, r.width() - 34 - extra - 70);
            const QRect lr(r.left() + 4, r.top() + 4, fm.horizontalAdvance(elided) + 22 + extra, labelH);
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(0, 0, 0, 140));
            p.drawRoundedRect(lr, 3, 3);
            p.setBrush(dot);
            p.drawEllipse(QPointF(lr.left() + 8.5, lr.center().y() + 0.5), 3.2, 3.2);
            p.setPen(QColor(235, 235, 235));
            p.drawText(lr.adjusted(16, 0, -extra, 0), Qt::AlignVCenter | Qt::AlignLeft, elided);
            if (t.audio) {
                const int s = std::min(14, labelH - 2);
                Theme::paintIcon(p, "sound", QColor(80, 180, 255),
                                 QRectF(lr.right() - s - 3, lr.center().y() - s / 2.0 + 0.5, s, s));
            }
        }

        // Индикатор ручной записи: «● REC 00:01:23» справа сверху
        if (t.recStream) {
            const qint64 started = t.recStream->recordingStartedMs() > 0 ? t.recStream->recordingStartedMs()
                                                                         : t.recStartMs;
            const qint64 sec = std::max<qint64>(0, (now - started) / 1000);
            const QString txt = QString("REC %1:%2:%3")
                                    .arg(sec / 3600, 2, 10, QChar('0'))
                                    .arg((sec / 60) % 60, 2, 10, QChar('0'))
                                    .arg(sec % 60, 2, 10, QChar('0'));
            QFont fb = font;
            fb.setBold(true);
            const QFontMetrics fmb(fb);
            const int h = fmb.height() + 6;
            const QRect rr(r.right() - fmb.horizontalAdvance(txt) - 24, topY, fmb.horizontalAdvance(txt) + 20, h);
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(0, 0, 0, 150));
            p.drawRoundedRect(rr, 3, 3);
            const bool blink = (now / 600) % 2 == 0;
            p.setBrush(blink ? QColor(240, 60, 50) : QColor(120, 30, 25));
            p.drawEllipse(QPointF(rr.left() + 8.5, rr.center().y() + 0.5), 3.6, 3.6);
            p.setFont(fb);
            p.setPen(QColor(255, 120, 110));
            p.drawText(rr.adjusted(15, 0, 0, 0), Qt::AlignVCenter | Qt::AlignLeft, txt);
            p.setFont(font);
            if (r.height() > 140 && r.width() > 220) {
                const QString hint = tr("Ручная запись");
                const QRect hr(rr.left() - fm.horizontalAdvance(hint) - 14, rr.top(),
                               fm.horizontalAdvance(hint) + 10, rr.height());
                p.setPen(Qt::NoPen);
                p.setBrush(QColor(0, 0, 0, 120));
                p.drawRoundedRect(hr, 3, 3);
                p.setPen(QColor(230, 230, 230));
                p.drawText(hr, Qt::AlignCenter, hint);
            }
        } else if (!archiveUrl_ && (store_->remote() ? store_->remote()->recording.contains(t.camId) : RecServer::recordingNow(t.camId))) {
            // Пишет служба записи: красная точка в правом верхнем углу
            p.setPen(QPen(QColor(0, 0, 0, 160), 1.5));
            p.setBrush(QColor(240, 60, 50));
            p.drawEllipse(QPointF(r.right() - 12.5, topY + 8.5), 5.5, 5.5);
        }

        // Неисправный диск регистратора / камеры / службы записи: цветной значок снизу слева
        if (DiskHealth *dh = store_->remote() ? nullptr : DiskHealth::instance()) {
            const DiskHealth::Problem dp = dh->forCamera(t.camId);
            if (dp.level > 0 && r.height() > 50) {
                // Только значок; что с диском — подсказкой при наведении (mouseMoveEvent)
                const QColor col = dp.level >= 2 ? QColor(240, 70, 60) : QColor(245, 185, 50);
                const QRect br = diskBadgeRect(r);
                p.setPen(Qt::NoPen);
                p.setBrush(QColor(0, 0, 0, 160));
                p.drawRoundedRect(br, 3, 3);
                Theme::paintIcon(p, "hdd", col, QRectF(br.left() + 3, br.top() + 2, br.width() - 6, br.height() - 4));
            }
        }

        // Сведения о потоке снизу справа
        if (showInfo_ && t.stream && r.height() > 70) {
            QString info = tr("%1 · %2 · %3 к/с")
                                     .arg(t.usingMain ? tr("осн") : tr("доп"))
                                     .arg(t.stream->statusText())
                                     .arg(t.stream->fps(), 0, 'f', 0);
            if (const int kbps = t.stream->kbps(); kbps > 0)
                info += tr(" · %1 кбит/с").arg(kbps);
            const QString e = fm.elidedText(info, Qt::ElideLeft, r.width() - 16);
            const QRect ir(r.right() - fm.horizontalAdvance(e) - 14, r.bottom() - fm.height() - 9,
                           fm.horizontalAdvance(e) + 10, fm.height() + 5);
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(0, 0, 0, 140));
            p.drawRoundedRect(ir, 3, 3);
            p.setPen(QColor(190, 200, 210));
            p.drawText(ir, Qt::AlignCenter, e);
        }

        if (!t.archiveStatus.isEmpty()) {
            p.setPen(QColor(150, 155, 165));
            p.drawText(r.adjusted(8, (topY - r.top()) + labelH + 4, -8, -8), Qt::AlignCenter | Qt::TextWordWrap,
                       t.archiveStatus);
        } else if (paused_ && archiveUrl_) {
            const int s = std::min(48, std::min(r.width(), r.height()) / 4);
            const QRect pr(r.center().x() - s / 2, r.center().y() - s / 2, s, s);
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(0, 0, 0, 120));
            p.drawEllipse(pr);
            p.setBrush(QColor(235, 235, 235));
            p.drawRect(QRectF(pr.left() + s * 0.34, pr.top() + s * 0.3, s * 0.11, s * 0.4));
            p.drawRect(QRectF(pr.left() + s * 0.55, pr.top() + s * 0.3, s * 0.11, s * 0.4));
        } else if (st != StreamDecoder::State::Playing || !hasPicture) {
            QString msg;
            CameraInfo ci;
            if (!t.stream && !archiveUrl_ && !t.camId.isEmpty() && store_->channel(t.camId, &ci) && ci.mainUrl.isEmpty())
                msg = tr("Нет адреса потока: устройство не определено (ONVIF не ответил).\n"
                         "Изменить устройство → «Определить» или выберите производителя.");
            else if (!t.stream && archiveUrl_)
                msg = tr("Нет записи для выбранного времени");
            else if (!t.stream)
                msg = tr("Подключение…");
            else if (st == StreamDecoder::State::Connecting) {
                const QString s = t.stream->statusText();
                msg = t.stream->failures() > 0 ? s + QChar('\n') + tr("Повторное подключение…")
                                               : tr("Подключение…") + (s.isEmpty() ? QString() : QChar('\n') + s);
            }
            else
                msg = t.stream->statusText();
            if (hasPicture)
                msg = st == StreamDecoder::State::Ended ? tr("Конец записи") : tr("Нет сигнала — переподключение");
            p.setPen(hasPicture ? QColor(255, 180, 60) : QColor(150, 155, 165));
            p.drawText(r.adjusted(8, (topY - r.top()) + labelH + 4, -8, -8), Qt::AlignCenter | Qt::TextWordWrap,
                       msg);
        }

        // Всплывающее сообщение снизу по центру
        if (!t.toast.isEmpty() && now < t.toastUntil && r.height() > 60) {
            const QString e = fm.elidedText(t.toast, Qt::ElideRight, r.width() - 20);
            const int w = fm.horizontalAdvance(e) + 24, h = fm.height() + 10;
            const QRect tr0(r.center().x() - w / 2, r.bottom() - h - (showInfo_ ? fm.height() + 16 : 10), w, h);
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(20, 24, 30, 220));
            p.drawRoundedRect(tr0, h / 2.0, h / 2.0);
            p.setPen(QColor(235, 240, 245));
            p.drawText(tr0, Qt::AlignCenter, e);
        }
    }
    p.setRenderHint(QPainter::Antialiasing, false);

    // Рамки
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(QColor(40, 40, 46), 1));
    p.drawRect(r.adjusted(0, 0, -1, -1));
    if (i == dropCell_) {
        p.setPen(QPen(QColor(80, 200, 120), 3));
        p.drawRect(r.adjusted(1, 1, -2, -2));
    } else if (hasCam && t.recStream) {
        p.setPen(QPen(QColor(220, 60, 50, i == selected_ ? 255 : 170), 2));
        p.drawRect(r.adjusted(1, 1, -2, -2));
    } else if (i == selected_) {
        p.setPen(QPen(QColor(60, 140, 255), 2));
        p.drawRect(r.adjusted(1, 1, -2, -2));
    }
}

// ---------------- Мышь, клавиатура, перетаскивание ----------------

void VideoGrid::mousePressEvent(QMouseEvent *e)
{
    pressPos_ = e->pos();
    pressCell_ = cellAt(e->pos());
    pressBtn_ = (e->button() == Qt::LeftButton && pressCell_ >= 0) ? barButtonAt(pressCell_, e->pos())
                                                                   : BarBtn::None;
    if (pressCell_ >= 0 && pressCell_ != selected_)
        setSelected(pressCell_);
}

void VideoGrid::mouseReleaseEvent(QMouseEvent *e)
{
    if (e->button() == Qt::LeftButton && pressBtn_ != BarBtn::None && pressCell_ >= 0) {
        const BarBtn b = barButtonAt(pressCell_, e->pos());
        const int c = pressCell_;
        pressBtn_ = BarBtn::None;
        if (b != BarBtn::None) {
            const QRect br = [&] {
                for (const auto &x : barButtons(c))
                    if (x.first == b)
                        return x.second;
                return QRect();
            }();
            barAction(c, b, mapToGlobal(br.bottomLeft() + QPoint(0, 2)));
        }
    }
    pressBtn_ = BarBtn::None;
}

void VideoGrid::mouseMoveEvent(QMouseEvent *e)
{
    // Подсветка плитки и кнопок панели
    const int c = cellAt(e->pos());
    const BarBtn b = c >= 0 ? barButtonAt(c, e->pos()) : BarBtn::None;
    if (c != hoverCell_ || b != hoverBtn_) {
        hoverCell_ = c;
        const BarBtn bb = c >= 0 ? barButtonAt(c, e->pos()) : BarBtn::None; // панель могла только что появиться
        if (bb != hoverBtn_) {
            hoverBtn_ = bb;
            if (bb != BarBtn::None) {
                const Tile &t = tiles_[c];
                const bool on = bb == BarBtn::Record   ? bool(t.recStream)
                                : bb == BarBtn::Audio  ? t.audio
                                : bb == BarBtn::Maximize ? maximized_ == c
                                                         : false;
                QToolTip::showText(e->globalPos(),
                                   bb == BarBtn::Record && archiveUrl_ ? tr("Экспорт фрагмента…") : btnTip(int(bb), on),
                                   this);
            } else {
                QToolTip::hideText();
            }
        }
        update();
    }

    // Подсказка у значка диска (левый нижний угол плитки)
    {
        QString tip;
        if (c >= 0 && hoverBtn_ == BarBtn::None && !tiles_[c].camId.isEmpty() && allowed(tiles_[c].camId))
            if (DiskHealth *dh = store_->remote() ? nullptr : DiskHealth::instance()) {
                const DiskHealth::Problem dp = dh->forCamera(tiles_[c].camId);
                const QRect cr = cellRect(c);
                if (dp.level > 0 && cr.height() > 50 && diskBadgeRect(cr).adjusted(-3, -3, 3, 3).contains(e->pos()))
                    tip = dp.tooltip();
            }
        if (!tip.isEmpty()) {
            QToolTip::showText(e->globalPos(), tip, this);
            diskTip_ = true;
        } else if (diskTip_) {
            QToolTip::hideText();
            diskTip_ = false;
        }
    }

    if (!(e->buttons() & Qt::LeftButton) || pressBtn_ != BarBtn::None || pressCell_ < 0 ||
        pressCell_ >= tiles_.size() || tiles_[pressCell_].camId.isEmpty())
        return;
    if ((e->pos() - pressPos_).manhattanLength() < QApplication::startDragDistance())
        return;
    auto *md = new QMimeData;
    md->setData(kMimeCell, QByteArray::number(pressCell_));
    auto *drag = new QDrag(this);
    drag->setMimeData(md);
    drag->exec(Qt::MoveAction);
    pressCell_ = -1;
}

void VideoGrid::leaveEvent(QEvent *e)
{
    hoverCell_ = -1;
    hoverBtn_ = BarBtn::None;
    update();
    QOpenGLWidget::leaveEvent(e);
}

void VideoGrid::mouseDoubleClickEvent(QMouseEvent *e)
{
    const int c = cellAt(e->pos());
    if (c >= 0 && barButtonAt(c, e->pos()) == BarBtn::None)
        toggleMaximize(c);
}

void VideoGrid::keyPressEvent(QKeyEvent *e)
{
    if (e->key() == Qt::Key_Escape && maximized_ >= 0) {
        toggleMaximize(maximized_);
    } else if ((e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter) && selected_ >= 0) {
        toggleMaximize(selected_);
    } else if (e->key() == Qt::Key_Delete && selected_ >= 0) {
        assignCamera(selected_, QString());
    } else {
        QOpenGLWidget::keyPressEvent(e);
    }
}

void VideoGrid::contextMenuEvent(QContextMenuEvent *e)
{
    const int c = cellAt(e->pos());
    if (c < 0)
        return;
    setSelected(c);
    Tile &t = tiles_[c];
    const QColor ic = Theme::kText;
    QMenu menu(this);
    if (!t.camId.isEmpty()) {
        menu.addAction(Theme::icon("close", ic, 16), tr("Закрыть видео"), [this, c] { assignCamera(c, QString()); });
    }
    menu.addAction(Theme::icon("clear", ic, 16), tr("Закрыть все видео"), [this] { clearAll(); });
    if (!t.camId.isEmpty() && allowed(t.camId)) {
        menu.addSeparator();
        menu.addAction(Theme::icon(t.audio ? "mute" : "sound", ic, 16),
                       t.audio ? tr("Выключить звук") : tr("Включить звук"), [this, c] { toggleAudio(c); });
        menu.addAction(Theme::icon(archiveUrl_ ? "export" : "rec", t.recStream ? Theme::kDanger : ic, 16),
                       t.recStream ? tr("Остановить запись")
                                   : (archiveUrl_ ? tr("Экспорт фрагмента…") : tr("Начать запись")),
                       [this, c] { toggleRecording(c); });
        QAction *snap = menu.addAction(Theme::icon("snapshot", ic, 16), tr("Снимок"), [this, c] { takeSnapshot(c); });
        snap->setEnabled(t.fw > 0);
        if (!archiveUrl_ && store_->visible(t.camId, DeviceStore::Right::Archive)) {
            const QString cam = t.camId;
            menu.addAction(Theme::icon("rewind", ic, 16), tr("Архив"), [this, cam] { emit archiveRequested(cam); });
        }
        if (!archiveUrl_) {
            const QString cam = t.camId;
            const int ptz = store_->remote() ? store_->remote()->channels.value(cam)["ptz"].toInt(-1) : PtzClient::known(cam);
            QAction *a = menu.addAction(Theme::icon("move", ic, 16),
                                        ptz == 0 ? tr("PTZ-управление (камера не поддерживает)") : tr("PTZ-управление…"),
                                        [this, cam] { emit ptzRequested(cam); });
            a->setEnabled(ptz != 0);
        }
        menu.addSeparator();
        if (!archiveUrl_) {
            QMenu *sm = menu.addMenu(Theme::icon("stream", ic, 16), tr("Тип потока"));
            streamMenu(sm, c);
        }
        menu.addAction(Theme::icon(maximized_ == c ? "restore" : "maximize", ic, 16),
                       maximized_ == c ? tr("Вернуть в сетку") : tr("Развернуть"), [this, c] { toggleMaximize(c); });
        menu.addAction(Theme::icon("fullscreen", ic, 16), tr("Полный экран"), [this, c] {
            if (maximized_ != c)
                toggleMaximize(c);
            emit fullscreenRequested();
        });
        menu.addSeparator();
        menu.addAction(Theme::icon("refresh", ic, 16), tr("Переподключить"), [this, c] { reconnect(c); });
        const QString camId = t.camId;
        if (!store_->remote())
            menu.addAction(Theme::icon("info", ic, 16), tr("Свойства устройства…"), [this, camId] { emit propertiesRequested(camId); });
        if (editable_)
            menu.addAction(Theme::icon("edit", ic, 16), tr("Переименовать канал (на этом ПК)…"),
                           [this, camId] { emit renameRequested(camId); });
    }
    menu.addSeparator();
    QAction *fill = menu.addAction(tr("Растягивать изображение на плитку"), [this](bool on) {
        setStretch(on);
        emit stretchChanged(on);
    });
    fill->setCheckable(true);
    fill->setChecked(stretch_);
    QAction *info = menu.addAction(Theme::icon("info", ic, 16), tr("Показывать сведения о потоке"),
                                   [this](bool on) { setShowInfo(on); });
    info->setCheckable(true);
    info->setChecked(showInfo_);
    menu.exec(e->globalPos());
}
QVector<QString> VideoGrid::idsFromMime(const QMimeData *md) const
{
    QVector<QString> ids;
    const QStringList items = QString::fromUtf8(md->data(kMimeTree)).split('\n', Qt::SkipEmptyParts);
    auto add = [&ids](const QVector<QString> &list) {
        for (const auto &id : list)
            if (!ids.contains(id))
                ids.push_back(id);
    };
    for (const QString &it : items) {
        if (it.startsWith("ch:"))
            add({it.mid(3)});
        else if (it.startsWith("dev:"))
            add(store_->channelsOfDevice(it.mid(4)));
        else if (it.startsWith("group:"))
            add(store_->channelsInGroup(it.mid(6)));
    }
    return ids;
}

namespace {
// Каналы из списка устройств копируются в плитки: при «перемещении» список удалил бы перетащенные строки
void acceptDrop(QDropEvent *e, bool fromTree)
{
    if (fromTree && (e->possibleActions() & Qt::CopyAction)) {
        e->setDropAction(Qt::CopyAction);
        e->accept();
    } else {
        e->acceptProposedAction();
    }
}
} // namespace

void VideoGrid::dragEnterEvent(QDragEnterEvent *e)
{
    if (e->mimeData()->hasFormat(kMimeTree) || e->mimeData()->hasFormat(kMimeCell))
        acceptDrop(e, e->mimeData()->hasFormat(kMimeTree));
}

void VideoGrid::dragMoveEvent(QDragMoveEvent *e)
{
    const int c = cellAt(e->pos());
    if (c != dropCell_) {
        dropCell_ = c;
        update();
    }
    if (c >= 0)
        acceptDrop(e, e->mimeData()->hasFormat(kMimeTree));
    else
        e->ignore();
}

void VideoGrid::dragLeaveEvent(QDragLeaveEvent *)
{
    dropCell_ = -1;
    update();
}

void VideoGrid::dropEvent(QDropEvent *e)
{
    const int target = cellAt(e->pos());
    dropCell_ = -1;
    if (target < 0) {
        update();
        return;
    }
    const QMimeData *md = e->mimeData();
    if (md->hasFormat(kMimeCell)) {
        const int src = md->data(kMimeCell).toInt();
        if (src >= 0 && src < tiles_.size() && src != target) {
            std::swap(tiles_[src], tiles_[target]); // вместе с потоками и текстурами
            if (selected_ == src)
                selected_ = target;
            updateTileStream(src);
            updateTileStream(target);
            emit cellsChanged();
        }
    } else {
        placeCameras(idsFromMime(md), target);
        setSelected(target);
    }
    acceptDrop(e, md->hasFormat(kMimeTree));
    update();
}

// ---------------- Режим архива ----------------

void VideoGrid::setArchiveMode(std::function<QString(const CameraInfo &, QString *)> urlProvider)
{
    archiveUrl_ = std::move(urlProvider);
}

void VideoGrid::syncArchiveTile(int cell, const QDateTime &time, const QDateTime &recordEnd, const QString &status)
{
    Tile &t = tiles_[cell];
    if (t.archiveStatus != status || (t.archiveEnd.isValid() && t.archiveEnd <= time)) {
        resetTile(t);
        t.archiveStart = QDateTime();
        t.archiveResynced = false;
    }
    t.archiveEnd = recordEnd;
    t.archiveStatus = status;
    const double position = tilePosition(cell);
    if (archiveSpeed_ == 1 && !paused_ && t.stream && t.archiveStart.isValid() && position >= 0 &&
        !t.archiveResynced && qAbs(t.archiveStart.msecsTo(time) - position * 1000) > 2500) {
        resetTile(t);
        t.archiveResynced = true;
    }
    if (!paused_ && !t.stream && status.isEmpty()) {
        updateTileStream(cell);
        t.archiveStart = time;
    } else if (!t.archiveStart.isValid()) {
        t.archiveStart = time;
    }
}

void VideoGrid::setPaused(bool on, bool keepPreview)
{
    if (paused_ == on)
        return;
    paused_ = on;
    if (on) {
        for (auto &t : tiles_) {
            // После сброса потока в плитке остаётся только текстура. Для выбора зоны нужна копия в памяти.
            QImage preview;
            if (keepPreview && archiveUrl_ && t.stream)
                preview = previewImage(t.stream->latestCpu(nullptr), t.dar);
            resetTile(t);
            t.pausedPreview = std::move(preview);
        }
    } else {
        for (auto &t : tiles_) t.pausedPreview = {};
        refreshStreams();
    }
    update();
}

QDateTime VideoGrid::archiveTime() const
{
    // Ускорение зависит от регистратора. Шкалу ведёт выбранный канал с видео.
    QDateTime first;
    for (int i = 0; i < tiles_.size(); ++i) {
        const auto &t = tiles_[i];
        if (!t.stream || !t.archiveStart.isValid() || !cellVisible(i) || tileEnded(i))
            continue;
        const double seconds = tilePosition(i);
        if (seconds < 0)
            continue;
        const auto at = t.archiveStart.addMSecs(qRound64(seconds * 1000));
        if (i == selected_)
            return at;
        if (!first.isValid())
            first = at;
    }
    return first;
}

double VideoGrid::tilePosition(int cell) const
{
    if (cell < 0 || cell >= tiles_.size() || !tiles_[cell].stream)
        return -1;
    return tiles_[cell].stream->position();
}

bool VideoGrid::tileEnded(int cell) const
{
    return cell >= 0 && cell < tiles_.size() && tiles_[cell].stream &&
           tiles_[cell].stream->state() == StreamDecoder::State::Ended;
}
