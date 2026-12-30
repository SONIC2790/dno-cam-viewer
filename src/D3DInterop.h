#pragma once
// Вывод кадров D3D11VA без копии в память (zero-copy), Windows + Desktop GL (NVIDIA, AMD, Intel).
//
// Две половины, чтобы поток интерфейса никогда не брал общую блокировку устройства FFmpeg (её держат все ~100 декодеров;
// захват из интерфейса на 121 камере давал «не отвечает» и рывки):
//  - D3DFrameOut — в потоке декодера: кадр декодера → ID3D11VideoProcessor (NV12 → BGRA, цвет по кадру, уменьшение до
//    размера плитки) → одна из трёх своих текстур; готовая публикуется. Блокировку устройства берёт сам декодер.
//  - D3DInterop — в потоке интерфейса: регистрирует эти текстуры в GL (WGL_NV_DX_interop2) и открывает к ним доступ
//    на время рисования. Нет расширения, ANGLE, другой адаптер, ошибка — failed(): прежний путь (копия через память).
#include <QString>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

struct AVFrame;
class QOpenGLContext;

class D3DFrameOut {
public:
    D3DFrameOut();
    ~D3DFrameOut();
    D3DFrameOut(const D3DFrameOut &) = delete;
    D3DFrameOut &operator=(const D3DFrameOut &) = delete;

    // Поток декодера. Кадр AV_PIX_FMT_D3D11 → текстура не больше outW×outH. false — ошибка (дальше копией).
    bool process(const AVFrame *f, int outW, int outH);
    QString error() const;

    // Поток интерфейса: взять последнюю готовую текстуру (защищена от перезаписи до release)
    struct View {
        void *device = nullptr;  // ID3D11Device
        void *texture = nullptr; // ID3D11Texture2D (acquire берёт ссылку, release отдаёт)
        int slot = -1;
        int w = 0, h = 0;        // размер текстуры
        int fw = 0, fh = 0;      // размер кадра
        double dar = 0;
        bool operator==(const View &o) const { return texture == o.texture && slot == o.slot; }
    };
    bool acquire(View *v);
    void release(const View &v);

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

class D3DInterop {
public:
    D3DInterop() = default;
    ~D3DInterop();
    D3DInterop(const D3DInterop &) = delete;
    D3DInterop &operator=(const D3DInterop &) = delete;

    // В текущем контексте GL. false — путь недоступен (why — причина для журнала).
    bool init(QOpenGLContext *ctx, QString *why);
    bool available() const { return ready_ && !failed_; }
    bool failed() const { return failed_; }
    QString failReason() const { return failReason_; }

    // Текстура GL для текстуры D3D (регистрация при первом обращении). 0 — ошибка.
    unsigned bind(const D3DFrameOut::View &v);
    // Вокруг рисования: доступ GL ко всем текстурам кадра одним вызовом
    bool lockUsed();
    void unlockUsed();
    // Раз в несколько секунд: снять регистрацию текстур, которые давно не рисовались
    void collect();

    void shutdown(); // в контексте GL

private:
    void fail(const QString &why);

    bool ready_ = false;
    bool failed_ = false;
    QString failReason_;
    struct Impl;
    Impl *d_ = nullptr;
};
