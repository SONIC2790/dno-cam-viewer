#include "D3DInterop.h"

#include <QDateTime>
#include <QOpenGLContext>

#ifdef _WIN32

#include <windows.h>
#include <d3d11.h>
#include <GL/gl.h>

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/pixfmt.h>
}

#include <algorithm>
#include <map>
#include <vector>

namespace {
constexpr GLenum kWglAccessReadOnly = 0x0000; // WGL_ACCESS_READ_ONLY_NV
constexpr int kSlots = 3;                     // опубликованная + рисуемая интерфейсом + пишущаяся декодером

using PfnOpen = HANDLE(WINAPI *)(void *dxDevice);
using PfnClose = BOOL(WINAPI *)(HANDLE hDevice);
using PfnRegister = HANDLE(WINAPI *)(HANDLE hDevice, void *dxObject, GLuint name, GLenum type, GLenum access);
using PfnUnregister = BOOL(WINAPI *)(HANDLE hDevice, HANDLE hObject);
using PfnLock = BOOL(WINAPI *)(HANDLE hDevice, GLint count, HANDLE *hObjects);

template <class T> void safeRelease(T *&p)
{
    if (p) {
        p->Release();
        p = nullptr;
    }
}

QString hrText(const char *what, HRESULT hr)
{
    return QStringLiteral("%1 0x%2").arg(QString::fromUtf8(what)).arg(quint32(hr), 8, 16, QChar('0'));
}
} // namespace

// ======================= D3DFrameOut — поток декодера =======================

struct D3DFrameOut::Impl {
    mutable std::mutex m; // слоты: декодер ↔ интерфейс (без захвата устройства)
    QString err;

    AVBufferRef *devRef = nullptr;
    AVD3D11VADeviceContext *hw = nullptr;
    ID3D11Device *dev = nullptr;
    ID3D11VideoDevice *vdev = nullptr;
    ID3D11VideoContext *vctx = nullptr;

    struct Slot {
        ID3D11Texture2D *tex = nullptr;
        ID3D11VideoProcessorOutputView *ov = nullptr;
        int uses = 0; // интерфейс рисует (acquire без release)
    };
    Slot ring[kSlots];
    int gen = 1;        // меняется при пересоздании текстур — старые release игнорируются
    int published = -1;
    int w = 0, h = 0, fw = 0, fh = 0;
    double dar = 0;

    ID3D11VideoProcessorEnumerator *en = nullptr;
    ID3D11VideoProcessor *vp = nullptr;
    int inW = 0, inH = 0;
    ID3D11Texture2D *viewArray = nullptr;
    std::vector<ID3D11VideoProcessorInputView *> views;

    void dropViews()
    {
        for (auto *&v : views)
            safeRelease(v);
        views.clear();
        viewArray = nullptr;
    }
    void dropProcessor()
    {
        dropViews();
        for (Slot &s : ring)
            safeRelease(s.ov);
        safeRelease(vp);
        safeRelease(en);
        inW = inH = 0;
    }
    // под m
    void dropTextures()
    {
        for (Slot &s : ring) {
            safeRelease(s.ov);
            safeRelease(s.tex); // интерфейс держит свою ссылку на зарегистрированную текстуру
            s.uses = 0;
        }
        published = -1;
        ++gen;
        w = h = 0;
    }
};

D3DFrameOut::D3DFrameOut() : d_(new Impl) {}

D3DFrameOut::~D3DFrameOut()
{
    if (d_->hw && d_->hw->lock)
        d_->hw->lock(d_->hw->lock_ctx);
    d_->dropProcessor();
    {
        std::lock_guard<std::mutex> lk(d_->m);
        d_->dropTextures();
    }
    if (d_->hw && d_->hw->unlock)
        d_->hw->unlock(d_->hw->lock_ctx);
    safeRelease(d_->vctx);
    safeRelease(d_->vdev);
    safeRelease(d_->dev);
    av_buffer_unref(&d_->devRef);
}

QString D3DFrameOut::error() const
{
    std::lock_guard<std::mutex> lk(d_->m);
    return d_->err;
}

bool D3DFrameOut::process(const AVFrame *f, int outW, int outH)
{
    Impl &d = *d_;
    if (!f || f->format != AV_PIX_FMT_D3D11 || !f->hw_frames_ctx || !f->data[0])
        return false;
    auto *fc = reinterpret_cast<AVHWFramesContext *>(f->hw_frames_ctx->data);
    auto *hw = static_cast<AVD3D11VADeviceContext *>(fc->device_ctx->hwctx);
    auto failWith = [&](const QString &e) {
        std::lock_guard<std::mutex> lk(d.m);
        d.err = e;
        return false;
    };
    if (!d.dev) {
        if (!hw->device || !hw->video_device || !hw->video_context)
            return failWith(QStringLiteral("у устройства D3D11VA нет видеоустройства"));
        d.hw = hw;
        d.devRef = av_buffer_ref(fc->device_ref);
        d.dev = hw->device;
        d.dev->AddRef();
        d.vdev = hw->video_device;
        d.vdev->AddRef();
        d.vctx = hw->video_context;
        d.vctx->AddRef();
    } else if (hw->device != d.dev) {
        return failWith(QStringLiteral("сменилось устройство D3D11"));
    }

    const int inW = f->width, inH = f->height;
    if (inW < 2 || inH < 2)
        return true;
    outW = std::max(2, std::min(outW, inW)) & ~1;
    outH = std::max(2, std::min(outH, inH)) & ~1;
    const double sar = (f->sample_aspect_ratio.num > 0 && f->sample_aspect_ratio.den > 0)
                           ? double(f->sample_aspect_ratio.num) / f->sample_aspect_ratio.den
                           : 1.0;

    auto *src = reinterpret_cast<ID3D11Texture2D *>(f->data[0]);
    const int idx = int(reinterpret_cast<intptr_t>(f->data[1]));
    if (idx < 0 || idx > 256)
        return true;

    hw->lock(hw->lock_ctx);
    QString e;
    do {
        // Свои текстуры — при смене размера плитки
        if (d.w != outW || d.h != outH || !d.ring[0].tex) {
            d.dropProcessor(); // виды вывода привязаны к текстурам
            std::lock_guard<std::mutex> lk(d.m);
            d.dropTextures();
            D3D11_TEXTURE2D_DESC td = {};
            td.Width = UINT(outW);
            td.Height = UINT(outH);
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            for (auto &s : d.ring) {
                const HRESULT hr = d.dev->CreateTexture2D(&td, nullptr, &s.tex);
                if (FAILED(hr)) {
                    e = hrText("CreateTexture2D", hr);
                    break;
                }
            }
            if (!e.isEmpty()) {
                d.dropTextures();
                break;
            }
            d.w = outW;
            d.h = outH;
        }
        // Видеопроцессор под пару «размер кадра → размер текстуры»
        if (!d.vp || d.inW != inW || d.inH != inH) {
            d.dropProcessor();
            D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd = {};
            cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
            cd.InputWidth = UINT(inW);
            cd.InputHeight = UINT(inH);
            cd.OutputWidth = UINT(outW);
            cd.OutputHeight = UINT(outH);
            cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
            HRESULT hr = d.vdev->CreateVideoProcessorEnumerator(&cd, &d.en);
            if (SUCCEEDED(hr))
                hr = d.vdev->CreateVideoProcessor(d.en, 0, &d.vp);
            for (int k = 0; SUCCEEDED(hr) && k < kSlots; ++k) {
                D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC od = {};
                od.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
                hr = d.vdev->CreateVideoProcessorOutputView(d.ring[k].tex, d.en, &od, &d.ring[k].ov);
            }
            if (FAILED(hr)) {
                d.dropProcessor();
                e = hrText("видеопроцессор D3D11", hr);
                break;
            }
            d.inW = inW;
            d.inH = inH;
            d.vctx->VideoProcessorSetStreamFrameFormat(d.vp, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
            d.vctx->VideoProcessorSetStreamAutoProcessingMode(d.vp, 0, FALSE);
            RECT srcR = {0, 0, inW, inH};
            d.vctx->VideoProcessorSetStreamSourceRect(d.vp, 0, TRUE, &srcR);
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE ocs = {};
            ocs.RGB_Range = 0; // 0–255
            d.vctx->VideoProcessorSetOutputColorSpace(d.vp, &ocs);
        }
        RECT dstR = {0, 0, outW, outH};
        d.vctx->VideoProcessorSetStreamDestRect(d.vp, 0, TRUE, &dstR);
        d.vctx->VideoProcessorSetOutputTargetRect(d.vp, TRUE, &dstR);
        const bool full = f->color_range == AVCOL_RANGE_JPEG;
        const bool bt709 = f->colorspace == AVCOL_SPC_BT709 || (f->colorspace == AVCOL_SPC_UNSPECIFIED && inH >= 720);
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE ics = {};
        ics.YCbCr_Matrix = bt709 ? 1 : 0;
        ics.Nominal_Range = full ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255 : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        d.vctx->VideoProcessorSetStreamColorSpace(d.vp, 0, &ics);

        if (d.viewArray != src) {
            d.dropViews();
            d.viewArray = src;
        }
        if (int(d.views.size()) <= idx)
            d.views.resize(size_t(idx) + 1, nullptr);
        if (!d.views[size_t(idx)]) {
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC id = {};
            id.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            id.Texture2D.ArraySlice = UINT(idx);
            const HRESULT hr = d.vdev->CreateVideoProcessorInputView(src, d.en, &id, &d.views[size_t(idx)]);
            if (FAILED(hr)) {
                e = hrText("вход видеопроцессора", hr);
                break;
            }
        }
        // Свободный слот: не опубликованный и не рисуемый интерфейсом
        int k = -1;
        {
            std::lock_guard<std::mutex> lk(d.m);
            for (int i = 0; i < kSlots; ++i)
                if (i != d.published && d.ring[i].uses == 0) {
                    k = i;
                    break;
                }
        }
        if (k < 0)
            break; // все заняты — кадр пропускаем (интерфейс держит два разных)
        D3D11_VIDEO_PROCESSOR_STREAM st = {};
        st.Enable = TRUE;
        st.pInputSurface = d.views[size_t(idx)];
        const HRESULT hr = d.vctx->VideoProcessorBlt(d.vp, d.ring[k].ov, 0, 1, &st);
        if (FAILED(hr)) {
            e = hrText("VideoProcessorBlt", hr);
            break;
        }
        std::lock_guard<std::mutex> lk(d.m);
        d.published = k;
        d.fw = inW;
        d.fh = inH;
        d.dar = double(inW) * sar / inH;
    } while (false);
    hw->unlock(hw->lock_ctx);
    if (!e.isEmpty())
        return failWith(e);
    return true;
}

bool D3DFrameOut::acquire(View *v)
{
    std::lock_guard<std::mutex> lk(d_->m);
    const int s = d_->published;
    if (s < 0 || !d_->ring[s].tex)
        return false;
    ++d_->ring[s].uses;
    d_->ring[s].tex->AddRef(); // декодер может пересоздать текстуры, пока интерфейс её регистрирует
    v->device = d_->dev;
    v->texture = d_->ring[s].tex;
    v->slot = d_->gen * kSlots + s;
    v->w = d_->w;
    v->h = d_->h;
    v->fw = d_->fw;
    v->fh = d_->fh;
    v->dar = d_->dar;
    return true;
}

void D3DFrameOut::release(const View &v)
{
    {
        std::lock_guard<std::mutex> lk(d_->m);
        if (v.slot >= 0 && v.slot / kSlots == d_->gen) {
            int &u = d_->ring[v.slot % kSlots].uses;
            if (u > 0)
                --u;
        }
    }
    if (v.texture)
        static_cast<ID3D11Texture2D *>(v.texture)->Release();
}

// ======================= D3DInterop — поток интерфейса =======================

struct D3DInterop::Impl {
    PfnOpen open = nullptr;
    PfnClose close = nullptr;
    PfnRegister reg = nullptr;
    PfnUnregister unreg = nullptr;
    PfnLock lock = nullptr;
    PfnLock unlock = nullptr;
    void(WINAPI *glGenTextures)(GLsizei, GLuint *) = nullptr;
    void(WINAPI *glDeleteTextures)(GLsizei, const GLuint *) = nullptr;
    void(WINAPI *glBindTexture)(GLenum, GLuint) = nullptr;
    void(WINAPI *glTexParameteri)(GLenum, GLenum, GLint) = nullptr;

    // Устройства пула декодеров (StreamDecoder раздаёт несколько) — у каждого своё подключение к GL
    struct Dev {
        ID3D11Device *dev = nullptr;
        HANDLE h = nullptr;
        std::vector<HANDLE> locked; // текстуры этого кадра
    };
    std::map<void *, Dev> devs;

    struct Entry {
        ID3D11Texture2D *tex = nullptr; // своя ссылка: декодер мог уже пересоздать текстуры
        GLuint gl = 0;
        HANDLE reg = nullptr;
        HANDLE hDev = nullptr;
        qint64 lastUseMs = 0;
        quint64 frame = 0; // кадр, в котором добавлена в список блокировки
    };
    std::map<void *, Entry> entries;
    quint64 frame = 1;

    void drop(Entry &e)
    {
        if (e.reg && e.hDev)
            unreg(e.hDev, e.reg);
        if (e.gl)
            glDeleteTextures(1, &e.gl);
        safeRelease(e.tex);
        e.reg = nullptr;
        e.gl = 0;
    }
};

D3DInterop::~D3DInterop()
{
    if (d_) {
        for (auto &kv : d_->entries)
            safeRelease(kv.second.tex); // без контекста GL — только ссылки D3D
        for (auto &kv : d_->devs) {
            if (kv.second.h && d_->close)
                d_->close(kv.second.h);
            safeRelease(kv.second.dev);
        }
        delete d_;
    }
}

bool D3DInterop::init(QOpenGLContext *ctx, QString *why)
{
    auto no = [&](const QString &w) {
        if (why)
            *why = w;
        failed_ = true;
        failReason_ = w;
        return false;
    };
    // По умолчанию выключено: на стене узкое место — сессии аппаратного декодера, а не копии кадров; с пулом
    // устройств декодера захват текстур GL на нескольких устройствах у AMD вешал перерисовку (16.11.2026).
    if (!qEnvironmentVariableIsSet("CAMVIEWER_ZEROCOPY") || qEnvironmentVariableIsSet("CAMVIEWER_NO_ZEROCOPY"))
        return no(QStringLiteral("выключено (включить — CAMVIEWER_ZEROCOPY=1)"));
    if (!ctx || ctx->isOpenGLES())
        return no(QStringLiteral("не Desktop GL (ANGLE)"));
    d_ = new Impl;
    d_->open = reinterpret_cast<PfnOpen>(ctx->getProcAddress("wglDXOpenDeviceNV"));
    d_->close = reinterpret_cast<PfnClose>(ctx->getProcAddress("wglDXCloseDeviceNV"));
    d_->reg = reinterpret_cast<PfnRegister>(ctx->getProcAddress("wglDXRegisterObjectNV"));
    d_->unreg = reinterpret_cast<PfnUnregister>(ctx->getProcAddress("wglDXUnregisterObjectNV"));
    d_->lock = reinterpret_cast<PfnLock>(ctx->getProcAddress("wglDXLockObjectsNV"));
    d_->unlock = reinterpret_cast<PfnLock>(ctx->getProcAddress("wglDXUnlockObjectsNV"));
    if (!d_->open || !d_->close || !d_->reg || !d_->unreg || !d_->lock || !d_->unlock)
        return no(QStringLiteral("нет WGL_NV_DX_interop"));
    HMODULE gl = GetModuleHandleW(L"opengl32.dll");
    d_->glGenTextures = reinterpret_cast<decltype(d_->glGenTextures)>(GetProcAddress(gl, "glGenTextures"));
    d_->glDeleteTextures = reinterpret_cast<decltype(d_->glDeleteTextures)>(GetProcAddress(gl, "glDeleteTextures"));
    d_->glBindTexture = reinterpret_cast<decltype(d_->glBindTexture)>(GetProcAddress(gl, "glBindTexture"));
    d_->glTexParameteri = reinterpret_cast<decltype(d_->glTexParameteri)>(GetProcAddress(gl, "glTexParameteri"));
    if (!d_->glGenTextures || !d_->glDeleteTextures || !d_->glBindTexture || !d_->glTexParameteri)
        return no(QStringLiteral("нет opengl32"));
    ready_ = true;
    return true;
}

void D3DInterop::fail(const QString &why)
{
    if (!failed_) {
        failed_ = true;
        failReason_ = why;
    }
}

unsigned D3DInterop::bind(const D3DFrameOut::View &v)
{
    if (!available() || !v.device || !v.texture)
        return 0;
    Impl::Dev &dv = d_->devs[v.device];
    if (!dv.h) {
        dv.h = d_->open(v.device);
        if (!dv.h) {
            fail(QStringLiteral("wglDXOpenDeviceNV: ошибка %1 (GL на другой видеокарте?)").arg(GetLastError()));
            d_->devs.erase(v.device);
            return 0;
        }
        dv.dev = static_cast<ID3D11Device *>(v.device);
        dv.dev->AddRef();
    }
    Impl::Entry &e = d_->entries[v.texture];
    if (!e.reg) {
        e.tex = static_cast<ID3D11Texture2D *>(v.texture);
        e.tex->AddRef();
        e.hDev = dv.h;
        d_->glGenTextures(1, &e.gl);
        e.reg = d_->reg(dv.h, e.tex, e.gl, GL_TEXTURE_2D, kWglAccessReadOnly);
        if (!e.reg) {
            fail(QStringLiteral("wglDXRegisterObjectNV: ошибка %1").arg(GetLastError()));
            d_->drop(e);
            d_->entries.erase(v.texture);
            return 0;
        }
        d_->glBindTexture(GL_TEXTURE_2D, e.gl);
        d_->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        d_->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        d_->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, 0x812F /*GL_CLAMP_TO_EDGE*/);
        d_->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, 0x812F);
        d_->glBindTexture(GL_TEXTURE_2D, 0);
    }
    e.lastUseMs = QDateTime::currentMSecsSinceEpoch();
    if (e.frame != d_->frame) {
        e.frame = d_->frame;
        dv.locked.push_back(e.reg);
    }
    return e.gl;
}

bool D3DInterop::lockUsed()
{
    if (!d_)
        return true;
    for (auto &kv : d_->devs) {
        Impl::Dev &dv = kv.second;
        if (dv.locked.empty())
            continue;
        if (!d_->lock(dv.h, GLint(dv.locked.size()), dv.locked.data())) {
            fail(QStringLiteral("wglDXLockObjectsNV: ошибка %1").arg(GetLastError()));
            dv.locked.clear();
            unlockUsed(); // уже захваченные других устройств
            return false;
        }
    }
    return true;
}

void D3DInterop::unlockUsed()
{
    if (!d_)
        return;
    for (auto &kv : d_->devs) {
        Impl::Dev &dv = kv.second;
        if (!dv.locked.empty())
            d_->unlock(dv.h, GLint(dv.locked.size()), dv.locked.data());
        dv.locked.clear();
    }
    ++d_->frame;
}

void D3DInterop::collect()
{
    if (!d_)
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (auto it = d_->entries.begin(); it != d_->entries.end();) {
        if (now - it->second.lastUseMs > 3000) {
            d_->drop(it->second);
            it = d_->entries.erase(it);
        } else {
            ++it;
        }
    }
}

void D3DInterop::shutdown()
{
    if (!d_)
        return;
    unlockUsed();
    for (auto &kv : d_->entries)
        d_->drop(kv.second);
    d_->entries.clear();
    for (auto &kv : d_->devs) {
        if (kv.second.h)
            d_->close(kv.second.h);
        safeRelease(kv.second.dev);
    }
    d_->devs.clear();
    ready_ = false;
}

#else // не Windows: путь недоступен

struct D3DFrameOut::Impl {};
D3DFrameOut::D3DFrameOut() = default;
D3DFrameOut::~D3DFrameOut() = default;
bool D3DFrameOut::process(const AVFrame *, int, int) { return false; }
QString D3DFrameOut::error() const { return QStringLiteral("только Windows"); }
bool D3DFrameOut::acquire(View *) { return false; }
void D3DFrameOut::release(const View &) {}

struct D3DInterop::Impl {};
D3DInterop::~D3DInterop() = default;
bool D3DInterop::init(QOpenGLContext *, QString *why)
{
    if (why)
        *why = QStringLiteral("только Windows");
    failed_ = true;
    return false;
}
void D3DInterop::fail(const QString &why) { failed_ = true; failReason_ = why; }
unsigned D3DInterop::bind(const D3DFrameOut::View &) { return 0; }
bool D3DInterop::lockUsed() { return true; }
void D3DInterop::unlockUsed() {}
void D3DInterop::collect() {}
void D3DInterop::shutdown() {}

#endif
