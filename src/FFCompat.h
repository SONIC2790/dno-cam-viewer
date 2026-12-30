#pragma once
// Совместимость с разными версиями FFmpeg: 4.4 (Rosa и другие дистрибутивы Linux) … 8.x (сборка для Windows).
// Главное отличие — раскладка каналов звука: с FFmpeg 5.1 AVChannelLayout (ch_layout),
// раньше — channels + channel_layout (битовая маска).

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/pixdesc.h>
#include <libavutil/hwcontext.h>
#include <cstring>
#include <libswresample/swresample.h>
}

#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 28, 100) // FFmpeg 5.1
#define FF_HAS_CH_LAYOUT 1
#else
#define FF_HAS_CH_LAYOUT 0
#endif

namespace ff {
inline const AVCodec *nativePreviewDecoder(AVCodecID id) {
    const char *name = id==AV_CODEC_ID_H264?"h264":id==AV_CODEC_ID_HEVC?"hevc":id==AV_CODEC_ID_AAC?"aac":nullptr;
    return name?avcodec_find_decoder_by_name(name):avcodec_find_decoder(id);
}
inline bool isPreviewVideo(AVCodecID id) { return id==AV_CODEC_ID_H264||id==AV_CODEC_ID_HEVC; }
inline AVPixelFormat cpuFormat(AVCodecContext *, const AVPixelFormat *formats) {
    for (auto *p=formats;*p!=AV_PIX_FMT_NONE;++p) {
        const auto *d=av_pix_fmt_desc_get(*p);
        if(d && !(d->flags&AV_PIX_FMT_FLAG_HWACCEL)) return *p;
    }
    return AV_PIX_FMT_NONE;
}
inline AVCodecContext *openPreviewDecoder(const AVCodecParameters *par, AVRational tb, bool hardware=false,int threads=2) {
    const char *names[8]={};int n=0;
    if(par->codec_id==AV_CODEC_ID_H264) {
        if(hardware){names[n++]="h264_cuvid";names[n++]="h264_qsv";
#ifdef __linux__
            names[n++]="h264_v4l2m2m";
#endif
        }
        names[n++]="h264";names[n++]="h264_dnomf";names[n++]="libopenh264";
        if(!hardware){names[n++]="h264_cuvid";names[n++]="h264_qsv";
#ifdef __linux__
            names[n++]="h264_v4l2m2m";
#endif
        }
    } else if(par->codec_id==AV_CODEC_ID_HEVC) {
        if(hardware){names[n++]="hevc_cuvid";names[n++]="hevc_qsv";
#ifdef __linux__
            names[n++]="hevc_v4l2m2m";
#endif
        }
        names[n++]="hevc";names[n++]="hevc_dnomf";
        if(!hardware){names[n++]="hevc_cuvid";names[n++]="hevc_qsv";
#ifdef __linux__
            names[n++]="hevc_v4l2m2m";
#endif
        }
    } else if(par->codec_id==AV_CODEC_ID_AAC) { names[n++]="aac";names[n++]="aac_dnomf"; }
    else n=1;
    for(int i=0;i<n;++i){
        const auto *c=names[i]?avcodec_find_decoder_by_name(names[i]):avcodec_find_decoder(par->codec_id);
        if(!c)continue;
#ifdef __linux__
        if(names[i]&&std::strstr(names[i],"_cuvid")){
            static const bool cudaAvailable=[](){ AVBufferRef *dev=nullptr; int r=av_hwdevice_ctx_create(&dev,AV_HWDEVICE_TYPE_CUDA,nullptr,nullptr,0);av_buffer_unref(&dev);return r>=0;}();
            if(!cudaAvailable)continue;
        }
#endif
        if(names[i]&&std::strstr(names[i],"_qsv")){
            static const bool qsvAvailable=[](){ AVBufferRef *dev=nullptr; int r=av_hwdevice_ctx_create(&dev,AV_HWDEVICE_TYPE_QSV,nullptr,nullptr,0);av_buffer_unref(&dev);return r>=0;}();
            if(!qsvAvailable)continue;
        }
        auto *ctx=avcodec_alloc_context3(c);if(!ctx)continue;
        if(avcodec_parameters_to_context(ctx,par)>=0){
            ctx->pkt_timebase=tb;ctx->thread_count=threads;
            if(par->codec_type==AVMEDIA_TYPE_VIDEO)ctx->get_format=cpuFormat;
            if(avcodec_open2(ctx,c,nullptr)>=0)return ctx;
        }
        avcodec_free_context(&ctx);
    }
    return nullptr;
}


inline int channels(const AVCodecContext *c)
{
#if FF_HAS_CH_LAYOUT
    return c->ch_layout.nb_channels;
#else
    return c->channels;
#endif
}

inline int channels(const AVFrame *f)
{
#if FF_HAS_CH_LAYOUT
    return f->ch_layout.nb_channels;
#else
    return f->channels;
#endif
}

// Стандартная раскладка на n каналов (1 — моно, 2 — стерео)
inline void setDefaultLayout(AVCodecContext *c, int n)
{
#if FF_HAS_CH_LAYOUT
    av_channel_layout_uninit(&c->ch_layout);
    av_channel_layout_default(&c->ch_layout, n);
#else
    c->channels = n;
    c->channel_layout = uint64_t(av_get_default_channel_layout(n));
#endif
}

// Раскладка кадра = раскладка кодера
inline void copyLayout(AVFrame *f, const AVCodecContext *c)
{
#if FF_HAS_CH_LAYOUT
    av_channel_layout_copy(&f->ch_layout, &c->ch_layout);
#else
    f->channels = c->channels;
    f->channel_layout = c->channel_layout;
#endif
}

#if !FF_HAS_CH_LAYOUT
inline int64_t maskOr(uint64_t mask, int n) { return mask ? int64_t(mask) : av_get_default_channel_layout(n > 0 ? n : 1); }
#endif

// Пересэмплер «как пришло» → outCh каналов outFmt/outRate. Уже инициализирован; nullptr — ошибка.
inline SwrContext *makeSwr(int outCh, AVSampleFormat outFmt, int outRate, const AVFrame *in)
{
    SwrContext *s = nullptr;
#if FF_HAS_CH_LAYOUT
    AVChannelLayout ol;
    av_channel_layout_default(&ol, outCh);
    swr_alloc_set_opts2(&s, &ol, outFmt, outRate, &in->ch_layout, AVSampleFormat(in->format), in->sample_rate, 0,
                        nullptr);
    av_channel_layout_uninit(&ol);
#else
    s = swr_alloc_set_opts(nullptr, av_get_default_channel_layout(outCh), outFmt, outRate,
                           maskOr(in->channel_layout, in->channels), AVSampleFormat(in->format), in->sample_rate, 0,
                           nullptr);
#endif
    if (s && swr_init(s) < 0)
        swr_free(&s);
    return s;
}

// То же для пары кодеков (декодер → кодер)
inline SwrContext *makeSwr(const AVCodecContext *out, const AVCodecContext *in)
{
    SwrContext *s = nullptr;
#if FF_HAS_CH_LAYOUT
    swr_alloc_set_opts2(&s, &out->ch_layout, out->sample_fmt, out->sample_rate, &in->ch_layout, in->sample_fmt,
                        in->sample_rate, 0, nullptr);
#else
    s = swr_alloc_set_opts(nullptr, maskOr(out->channel_layout, out->channels), out->sample_fmt, out->sample_rate,
                           maskOr(in->channel_layout, in->channels), in->sample_fmt, in->sample_rate, 0, nullptr);
#endif
    if (s && swr_init(s) < 0)
        swr_free(&s);
    return s;
}

} // namespace ff
