#include <stdio.h>
#include <string.h>
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/pixdesc.h>
#include <libavutil/time.h>
#include <libavutil/error.h>
#include <libavutil/opt.h>
static void e(const char *where,int r){char b[128];av_strerror(r,b,sizeof b);fprintf(stderr,"%s: %s (%d)\n",where,b,r);}
int main(int argc,char **argv){
 printf("runtime %u %u %u\n",avcodec_version()>>16,avformat_version()>>16,avutil_version()>>16);
 if(argc==1){const char *n[]={"h264","hevc","aac","aac_fixed","aac_latm","h264_dnomf","hevc_dnomf","aac_dnomf","h264_cuvid","hevc_cuvid","h264_qsv","hevc_qsv","libopenh264","pcm_alaw","mjpeg"};for(int i=0;i<15;i++)printf("decoder %s: %s\n",n[i],avcodec_find_decoder_by_name(n[i])?"yes":"no");printf("native AAC encoder: %s; MF AAC encoder: %s\n",avcodec_find_encoder_by_name("aac")?"yes":"no",avcodec_find_encoder_by_name("aac_mf")?"yes":"no");
 const AVInputFormat*f=av_find_input_format("rtsp");const AVClass *cl=f?f->priv_class:NULL;printf("rtsp playback_clock=%s\n",cl&&av_opt_find(&cl,"playback_clock",NULL,0,AV_OPT_SEARCH_FAKE_OBJ)?"yes":"no");return 0;}
 if(argc<3)return 1; AVFormatContext*f=NULL;AVCodecContext*c=NULL;AVPacket*p=av_packet_alloc();AVFrame*fr=av_frame_alloc();const AVCodec*codec=avcodec_find_decoder_by_name(argv[2]);int r=1,idx=-1,count=0,samples=0;int64_t start=av_gettime_relative();
 if(!codec){fprintf(stderr,"missing decoder %s\n",argv[2]);goto end;}
 if((r=avformat_open_input(&f,argv[1],NULL,NULL))<0){e("open input",r);goto end;}
 if((r=avformat_find_stream_info(f,NULL))<0){e("stream info",r);goto end;}
 for(int i=0;i<f->nb_streams;i++)if(f->streams[i]->codecpar->codec_id==codec->id){idx=i;break;}
 if(idx<0){fprintf(stderr,"stream missing\n");r=-1;goto end;}
 c=avcodec_alloc_context3(codec);avcodec_parameters_to_context(c,f->streams[idx]->codecpar);c->pkt_timebase=f->streams[idx]->time_base;
 if((r=avcodec_open2(c,codec,NULL))<0){e("open codec",r);goto end;}
 while(1){int eof=0;do {av_packet_unref(p);if(av_read_frame(f,p)<0){eof=1;break;}}while(p->stream_index!=idx);
  r=avcodec_send_packet(c,eof?NULL:p); if(r<0&&r!=AVERROR_EOF){e("send",r);goto end;}while((r=avcodec_receive_frame(c,fr))>=0){count++;samples+=fr->nb_samples;
   if(count==1)printf("first frame %dx%d format=%d samples=%d pts=%lld\n",fr->width,fr->height,fr->format,fr->nb_samples,(long long)fr->pts);av_frame_unref(fr);}
  if(r!=AVERROR_EOF&&r!=AVERROR(EAGAIN)){e("receive",r);goto end;}if(eof)break;
 }
 printf("PASS %s frames=%d samples=%d elapsed_ms=%lld\n",codec->name,count,samples,(long long)((av_gettime_relative()-start)/1000));r=count>0?0:-1;
end:av_packet_free(&p);av_frame_free(&fr);avcodec_free_context(&c);avformat_close_input(&f);return r==0?0:1;
}
