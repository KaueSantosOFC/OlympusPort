/* libSceVideodec: H.264 access units decoded by FFmpeg into the game's NV12 frame buffers.
 * Structures, sizes and the resource estimate follow shadPS4's videodec (GPL-2.0-or-later);
 * pictures larger than the game's frame buffer are an error code instead of an overflow. */
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#ifdef __SWITCH__
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
#endif

#define ERR_API_FAIL ((int32_t)0x80C10000)
#define ERR_STRUCT_SIZE ((int32_t)0x80C10002)
#define ERR_HANDLE ((int32_t)0x80C10003)
#define ERR_AU_SIZE ((int32_t)0x80C10009)
#define ERR_AU_POINTER ((int32_t)0x80C1000A)
#define ERR_FRAME_BUFFER_SIZE ((int32_t)0x80C1000B)
#define ERR_FRAME_BUFFER_POINTER ((int32_t)0x80C1000C)
#define ERR_ARGUMENT_POINTER ((int32_t)0x80C1000F)

typedef struct {
    uint64_t this_size;
    uint32_t codec_type, profile, max_level;
    int32_t max_frame_width, max_frame_height, max_dpb_frame_count;
    uint64_t videodec_flags;
} ConfigInfo;
typedef struct {
    uint64_t this_size, cpu_memory_size;
    void *cpu_memory;
    uint64_t cpu_gpu_memory_size;
    void *cpu_gpu_memory;
    uint64_t max_frame_buffer_size;
    uint32_t frame_buffer_alignment;
} ResourceInfo;
typedef struct { uint64_t this_size; void *handle; uint64_t version; } Ctrl;
typedef struct { uint64_t this_size; void *frame_buffer; uint64_t frame_buffer_size; } FrameBuffer;
typedef struct {
    uint32_t num_units_in_tick, time_scale;
    uint8_t fixed_frame_rate_flag, aspect_ratio_idc;
    uint16_t sar_width, sar_height;
    uint8_t colour_primaries, transfer_characteristics, matrix_coefficients, video_full_range_flag;
    uint32_t crop_left, crop_right, crop_top, crop_bottom;
} AvcInfo;
typedef struct {
    uint64_t this_size;
    uint32_t is_valid, codec_type, frame_width, frame_pitch, frame_height, is_error_pic;
    uint64_t pts_data, attached_data;
    union { uint8_t reserved[64]; AvcInfo avc; } codec;
} PictureInfo;
typedef struct { uint64_t this_size; void *au_data; uint64_t au_size, pts_data, dts_data, attached_data; } InputData;
_Static_assert(sizeof(ConfigInfo)==40 && sizeof(ResourceInfo)==56 && sizeof(Ctrl)==24 && sizeof(FrameBuffer)==24 &&
               sizeof(PictureInfo)==112 && sizeof(InputData)==48,"Videodec guest layouts");

typedef struct { AVCodecContext *codec; AVPacket *packet; AVFrame *frame, *nv12, *hw_nv12; struct SwsContext *sws; } Decoder;

#ifdef __SWITCH__
/* A250: the console's H.264 engine (NVDEC, FFmpeg's nvtegra hwaccel). The A57 decoded a 1080p cutscene picture in
 * 25-90 ms on core 3 (r11: 17-31 pictures per second against the video's 30), the video behind its sound.
 * One device for the whole run (each cutscene creates its own decoder); sdmc:/switch/gow3/video_sw: software as
 * before. Without the device, or a stream it refuses, the software decoder. */
static AVBufferRef *s_video_hw;
static int s_video_hw_tried, s_video_cpu_copy;
static AVBufferRef *video_hw_device(void) {
    if (s_video_hw_tried) return s_video_hw;
    s_video_hw_tried=1;
    FILE *f=fopen("sdmc:/switch/gow3/video_sw","r");
    if (f) { fclose(f); printf("[VIDEO] H.264 em software (video_sw)\n"); return NULL; }
    f=fopen("sdmc:/switch/gow3/video_cpu_copy","r");
    if (f) { fclose(f); s_video_cpu_copy=1; }
    int r=av_hwdevice_ctx_create(&s_video_hw,AV_HWDEVICE_TYPE_NVTEGRA,NULL,NULL,0);
    if (r<0) { s_video_hw=NULL; printf("[VIDEO] NVDEC indisponivel (%d): H.264 em software\n",r); }
    else printf("[VIDEO] H.264 no NVDEC (hardware do console), quadro convertido %s\n",
                s_video_cpu_copy ? "pela CPU (video_cpu_copy)" : "pelo VIC");
    return s_video_hw;
}
static enum AVPixelFormat video_get_format(AVCodecContext *c, const enum AVPixelFormat *formats) {
    (void)c;
    for (const enum AVPixelFormat *p=formats;*p!=AV_PIX_FMT_NONE;++p)
        if (*p==AV_PIX_FMT_NVTEGRA) return *p;
    printf("[VIDEO] o NVDEC recusou o stream: H.264 em software\n");
    for (const enum AVPixelFormat *p=formats;*p!=AV_PIX_FMT_NONE;++p) {
        const AVPixFmtDescriptor *desc=av_pix_fmt_desc_get(*p);
        if (desc && !(desc->flags&AV_PIX_FMT_FLAG_HWACCEL)) return *p;
    }
    return AV_PIX_FMT_NONE;
}
#include <time.h>
static uint64_t video_now_ns(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC,&ts); return (uint64_t)ts.tv_sec*1000000000ull+(uint64_t)ts.tv_nsec; }
/* A250: every 5 s of a video, the time per call and per picture by stage (the game's player follows the sound's
 * clock and drops the late pictures, FUN_001f1d20: a decoder slower than 30 pictures a second leaves the video
 * behind its sound; its access units carry no pts, -1) */
static struct { uint64_t since, calls, pictures, total_ns, send_ns, receive_ns, picture_ns, download_ns, first_ns; } s_vs;
static void video_stats(void) {
    const uint64_t now=video_now_ns();
    if (!s_vs.first_ns) s_vs.first_ns=s_vs.since=now;
    s_vs.pictures++;
    if (now-s_vs.since<5000000000ull) return;
    const double n=s_vs.calls ? (double)s_vs.calls : 1.0, p=s_vs.pictures ? (double)s_vs.pictures : 1.0;
    printf("[VIDEO] 5 s: %llu chamadas, %llu quadros; por chamada %.1f ms (envio %.1f, recebimento %.1f); "
           "por quadro: conversao %.1f ms, copia %.1f ms; relogio %.2f s\n",
           (unsigned long long)s_vs.calls,(unsigned long long)s_vs.pictures,s_vs.total_ns/1e6/n,s_vs.send_ns/1e6/n,
           s_vs.receive_ns/1e6/n,s_vs.download_ns/1e6/p,(s_vs.picture_ns-s_vs.download_ns)/1e6/p,(now-s_vs.first_ns)/1e9);
    s_vs.since=now;
    s_vs.calls=s_vs.pictures=s_vs.total_ns=s_vs.send_ns=s_vs.receive_ns=s_vs.picture_ns=s_vs.download_ns=0;
}
/* The NVDEC picture (block linear, in its own memory) as NV12 in d->hw_nv12, kept between pictures. Pitch and
 * address aligned to 256: the VIC engine converts it (A250c; the CPU took ~12 ms a 1080p picture on core 3, up
 * to 40 while a level loads beside the cutscene). video_cpu_copy: FFmpeg's buffer, converted by the CPU */
static void video_free_aligned(void *opaque, uint8_t *data) { (void)opaque; free(data); }
static int video_hw_download(Decoder *d) {
    AVFrame *s=d->hw_nv12;
    if (s->buf[0] && (s->width!=d->frame->width || s->height!=d->frame->height)) av_frame_unref(s);
    if (!s->buf[0]) {
        const int w=d->frame->width, h=d->frame->height;
        s->format=AV_PIX_FMT_NV12; s->width=w; s->height=h;
        if (s_video_cpu_copy) {
            if (av_frame_get_buffer(s,0)<0) return -1;
        } else {
            const size_t pitch=((size_t)w+255)&~(size_t)255, rows=((size_t)h+15)&~(size_t)15;
            const size_t size=(pitch*rows*3/2+0xfff)&~(size_t)0xfff;
            uint8_t *mem=aligned_alloc(0x1000,size);
            if (!mem) return -1;
            s->buf[0]=av_buffer_create(mem,size,video_free_aligned,NULL,0);
            if (!s->buf[0]) { free(mem); return -1; }
            s->data[0]=mem; s->data[1]=mem+pitch*rows;
            s->linesize[0]=s->linesize[1]=(int)pitch;
        }
    }
    return av_hwframe_transfer_data(s,d->frame,0);
}
#endif

static uint32_t align(uint32_t value, uint32_t to) { return (value+to-1)&~(to-1); }

static ABI int32_t videodec_query(const ConfigInfo *config, ResourceInfo *out) {
    if (!config || !out) return ERR_ARGUMENT_POINTER;
    if (config->this_size!=sizeof(*config) || out->this_size!=sizeof(*out)) return ERR_STRUCT_SIZE;
    int32_t width=config->max_frame_width, height=config->max_frame_height;
    if (width<=0 || height<=0) { width=config->max_level>=150 ? 3840 : 1920; height=config->max_level>=150 ? 2160 : 1080; }
    uint64_t frame=(uint64_t)align((uint32_t)width,256)*align((uint32_t)height,16)*3/2;
    uint64_t padded=((frame+255)&~UINT64_C(255))+0x4000;
    uint64_t surfaces=(uint64_t)(config->max_dpb_frame_count>0 ? config->max_dpb_frame_count : 8)+2;
    out->cpu_memory=NULL; out->cpu_gpu_memory=NULL;
    out->cpu_memory_size=16u<<20;
    out->cpu_gpu_memory_size=padded*surfaces+(8u<<20);
    out->max_frame_buffer_size=padded;
    out->frame_buffer_alignment=0x100;
    return 0;
}
static ABI int32_t videodec_create(const ConfigInfo *config, const ResourceInfo *resource, Ctrl *out) {
    if (!config || !resource || !out) return ERR_ARGUMENT_POINTER;
    if (config->this_size!=sizeof(*config) || resource->this_size!=sizeof(*resource)) return ERR_STRUCT_SIZE;
#ifdef __SWITCH__
    {   /* sdmc:/switch/gow3/no_video: no decoder (the H.264 pictures cost ~50 MB the console lacks) */
        FILE *f=fopen("sdmc:/switch/gow3/no_video","r");
        if (f) { fclose(f); printf("Videodec: decodificador recusado (no_video)\n"); return ERR_API_FAIL; }
    }
#endif
    const AVCodec *codec=avcodec_find_decoder(AV_CODEC_ID_H264);
    Decoder *d=calloc(1,sizeof(*d));
    if (!codec || !d) { free(d); return ERR_API_FAIL; }
    d->codec=avcodec_alloc_context3(codec);
    d->packet=av_packet_alloc();
    d->frame=av_frame_alloc();
    d->nv12=av_frame_alloc();
    d->hw_nv12=av_frame_alloc();
    if (d->codec) d->codec->flags|=AV_CODEC_FLAG_COPY_OPAQUE; /* attached data follows its picture */
#ifdef __SWITCH__
    /* one decoding thread: frame threads each hold pictures, and the console has no memory to spare */
    if (d->codec) { d->codec->thread_count=1; d->codec->thread_type=0; }
    /* the A57 decodes a 1080p picture in ~10+ ms: the fast flags and no deblocking on pictures nothing refers to
     * (the visible loss is small, A221) */
    if (d->codec) { d->codec->flags2|=AV_CODEC_FLAG2_FAST; d->codec->skip_loop_filter=AVDISCARD_NONREF; }
    {   AVBufferRef *hw=video_hw_device();
        if (d->codec && hw) { d->codec->hw_device_ctx=av_buffer_ref(hw); d->codec->get_format=video_get_format; }
    }
#endif
    if (!d->codec || !d->packet || !d->frame || !d->nv12 || !d->hw_nv12 || avcodec_open2(d->codec,codec,NULL)<0) {
        avcodec_free_context(&d->codec); av_packet_free(&d->packet); av_frame_free(&d->frame); av_frame_free(&d->nv12);
        av_frame_free(&d->hw_nv12);
        free(d); return ERR_API_FAIL;
    }
    out->this_size=sizeof(*out); out->handle=d; out->version=1;
#ifdef __SWITCH__
    memset(&s_vs,0,sizeof(s_vs)); /* a new video */
#endif
    return 0;
}

/* The decoded picture into the game's buffer: luma, then interleaved chroma, both with a pitch
 * of the width aligned to 64 and the height aligned to 16 (the last rows repeated). */
#ifdef __SWITCH__
static int32_t picture_copy(Decoder *d, AVFrame *f, FrameBuffer *buffer, PictureInfo *info);
#endif
static int32_t picture(Decoder *d, FrameBuffer *buffer, PictureInfo *info) {
    AVFrame *f=d->frame;
#ifdef __SWITCH__
    const uint64_t p0=video_now_ns();
    if (f->format==AV_PIX_FMT_NVTEGRA) {
        if (video_hw_download(d)<0) return ERR_API_FAIL;
        f=d->hw_nv12;
    }
    s_vs.download_ns+=video_now_ns()-p0;
    int32_t r=picture_copy(d,f,buffer,info);
    s_vs.picture_ns+=video_now_ns()-p0;
    if (!r) video_stats();
    return r;
}
static int32_t picture_copy(Decoder *d, AVFrame *f, FrameBuffer *buffer, PictureInfo *info) {
#endif
    if (f->format==AV_PIX_FMT_YUV420P || f->format==AV_PIX_FMT_YUVJ420P) {
        /* planar 4:2:0 straight into the game's NV12 (A221: no swscale pass and no second copy) */
        uint32_t width=(uint32_t)f->width, height=(uint32_t)f->height;
        uint32_t pitch=align(width,64), rows=align(height,16);
        if ((uint64_t)pitch*rows*3/2>buffer->frame_buffer_size) return ERR_FRAME_BUFFER_SIZE;
        unsigned char *luma=buffer->frame_buffer, *chroma=luma+(size_t)pitch*rows;
        for (uint32_t y=0;y<rows;++y) {
            uint32_t from=y<height ? y : height-1;
            memcpy(luma+(size_t)y*pitch,f->data[0]+(size_t)from*(size_t)f->linesize[0],width);
        }
        const uint32_t cw=(width+1)/2, ch=(height+1)/2;
        for (uint32_t y=0;y<rows/2;++y) {
            uint32_t c=y<ch ? y : ch-1;
            const unsigned char *u=f->data[1]+(size_t)c*(size_t)f->linesize[1], *v=f->data[2]+(size_t)c*(size_t)f->linesize[2];
            unsigned char *out=chroma+(size_t)y*pitch;
            for (uint32_t x=0;x<cw;++x) { out[2*x]=u[x]; out[2*x+1]=v[x]; }
        }
#ifdef PCRT_VIDEO_WRITTEN
        PCRT_VIDEO_WRITTEN(buffer->frame_buffer,(uint64_t)pitch*rows*3/2);
#endif
        info->is_valid=1; info->codec_type=0;
        info->frame_width=align(width,16); info->frame_pitch=pitch; info->frame_height=rows;
        info->is_error_pic=0;
        info->pts_data=(uint64_t)f->pts;
        info->attached_data=(uint64_t)(uintptr_t)f->opaque;
        memset(&info->codec,0,sizeof(info->codec));
        info->codec.avc.colour_primaries=(uint8_t)f->color_primaries;
        info->codec.avc.crop_right=pitch-width;
        info->codec.avc.crop_bottom=rows-height;
        return 0;
    }
    if (f->format!=AV_PIX_FMT_NV12) {
        av_frame_unref(d->nv12);
        d->nv12->format=AV_PIX_FMT_NV12; d->nv12->width=f->width; d->nv12->height=f->height;
        d->sws=sws_getCachedContext(d->sws,f->width,f->height,(enum AVPixelFormat)f->format,
                                    f->width,f->height,AV_PIX_FMT_NV12,SWS_FAST_BILINEAR,NULL,NULL,NULL);
        if (!d->sws || av_frame_get_buffer(d->nv12,0)<0 ||
            sws_scale(d->sws,(const uint8_t *const *)f->data,f->linesize,0,f->height,d->nv12->data,d->nv12->linesize)<0)
            return ERR_API_FAIL;
        f=d->nv12;
    }
    uint32_t width=(uint32_t)f->width, height=(uint32_t)f->height;
    uint32_t pitch=align(width,64), rows=align(height,16);
    if ((uint64_t)pitch*rows*3/2>buffer->frame_buffer_size) return ERR_FRAME_BUFFER_SIZE;
    unsigned char *luma=buffer->frame_buffer, *chroma=luma+(size_t)pitch*rows;
    for (uint32_t y=0;y<rows;++y) {
        uint32_t from=y<height ? y : height-1;
        memcpy(luma+(size_t)y*pitch,f->data[0]+(size_t)from*(size_t)f->linesize[0],width);
        if (y<rows/2) {
            uint32_t c=y<height/2 ? y : height/2-1;
            memcpy(chroma+(size_t)y*pitch,f->data[1]+(size_t)c*(size_t)f->linesize[1],width);
        }
    }
#ifdef PCRT_VIDEO_WRITTEN
    PCRT_VIDEO_WRITTEN(buffer->frame_buffer,(uint64_t)pitch*rows*3/2);
#endif
    info->is_valid=1; info->codec_type=0;
    info->frame_width=align(width,16); info->frame_pitch=pitch; info->frame_height=rows;
    info->is_error_pic=0;
    info->pts_data=(uint64_t)d->frame->pts;
    info->attached_data=(uint64_t)(uintptr_t)d->frame->opaque;
    memset(&info->codec,0,sizeof(info->codec));
    info->codec.avc.colour_primaries=(uint8_t)d->frame->color_primaries;
    info->codec.avc.crop_right=pitch-width;
    info->codec.avc.crop_bottom=rows-height;
    return 0;
}
static int32_t receive(Decoder *d, FrameBuffer *buffer, PictureInfo *info) {
    av_frame_unref(d->frame);
#ifdef __SWITCH__
    const uint64_t r0=video_now_ns();
    int r=avcodec_receive_frame(d->codec,d->frame);
    s_vs.receive_ns+=video_now_ns()-r0; /* the NVDEC's wait for its picture included */
#else
    int r=avcodec_receive_frame(d->codec,d->frame);
#endif
    if (r==AVERROR(EAGAIN) || r==AVERROR_EOF) return 0;
    return r<0 ? ERR_API_FAIL : picture(d,buffer,info);
}
static int32_t check(Ctrl *ctrl, FrameBuffer *buffer, PictureInfo *info) {
    if (!ctrl || !buffer || !info) return ERR_ARGUMENT_POINTER;
    if (ctrl->this_size!=sizeof(*ctrl) || buffer->this_size!=sizeof(*buffer) || info->this_size!=sizeof(*info)) return ERR_STRUCT_SIZE;
    if (!ctrl->handle) return ERR_HANDLE;
    if (!buffer->frame_buffer) return ERR_FRAME_BUFFER_POINTER;
    info->is_valid=0;
    return 0;
}
#ifdef PCRT_VIDEO_OFFLOAD
/* the Switch: the decoding on another core (pcrt_compat.h, hle_thread.c pcrt_video_offload) */
typedef struct { Ctrl *ctrl; const InputData *input; FrameBuffer *buffer; PictureInfo *info; int32_t result; int flush; } VideoJob;
static int32_t videodec_decode_now(Ctrl *ctrl, const InputData *input, FrameBuffer *buffer, PictureInfo *info);
static int32_t videodec_flush_now(Ctrl *ctrl, FrameBuffer *buffer, PictureInfo *info);
static void video_job(void *arg) {
    VideoJob *j=arg;
    j->result=j->flush ? videodec_flush_now(j->ctrl,j->buffer,j->info) : videodec_decode_now(j->ctrl,j->input,j->buffer,j->info);
}
static ABI int32_t videodec_decode(Ctrl *ctrl, const InputData *input, FrameBuffer *buffer, PictureInfo *info) {
    VideoJob j={ctrl,input,buffer,info,0,0};
    PCRT_VIDEO_OFFLOAD(video_job,&j);
    return j.result;
}
static ABI int32_t videodec_flush(Ctrl *ctrl, FrameBuffer *buffer, PictureInfo *info) {
    VideoJob j={ctrl,NULL,buffer,info,0,1};
    PCRT_VIDEO_OFFLOAD(video_job,&j);
    return j.result;
}
#define videodec_decode videodec_decode_now
#define videodec_flush videodec_flush_now
#define VIDEODEC_STATIC static
#else
#define VIDEODEC_STATIC static ABI
#endif
static int32_t decode_au(Ctrl *ctrl, const InputData *input, FrameBuffer *buffer, PictureInfo *info);
VIDEODEC_STATIC int32_t videodec_decode(Ctrl *ctrl, const InputData *input, FrameBuffer *buffer, PictureInfo *info) {
#ifdef __SWITCH__
    const uint64_t c0=video_now_ns();
    const int32_t result=decode_au(ctrl,input,buffer,info);
    s_vs.calls++;
    s_vs.total_ns+=video_now_ns()-c0;
    return result;
#else
    return decode_au(ctrl,input,buffer,info);
#endif
}
static int32_t decode_au(Ctrl *ctrl, const InputData *input, FrameBuffer *buffer, PictureInfo *info) {
    if (!input) return ERR_ARGUMENT_POINTER;
    int32_t r=check(ctrl,buffer,info);
    if (r) return r;
    if (!input->au_data) return ERR_AU_POINTER;
    if (!input->au_size || input->au_size>INT32_MAX) return ERR_AU_SIZE;
    Decoder *d=ctrl->handle;
    d->packet->data=input->au_data; d->packet->size=(int)input->au_size;
    d->packet->pts=(int64_t)input->pts_data; d->packet->dts=(int64_t)input->dts_data;
    d->packet->opaque=(void *)(uintptr_t)input->attached_data;
#ifdef __SWITCH__
    const uint64_t s0=video_now_ns();
#endif
    int sent=avcodec_send_packet(d->codec,d->packet);
    if (sent==AVERROR_EOF) { avcodec_flush_buffers(d->codec); sent=avcodec_send_packet(d->codec,d->packet); } /* after a flush */
#ifdef __SWITCH__
    s_vs.send_ns+=video_now_ns()-s0;
#endif
    d->packet->data=NULL; d->packet->size=0;
    return sent<0 ? ERR_API_FAIL : receive(d,buffer,info);
}
/* One buffered picture per call; the game calls it until no picture comes back. */
VIDEODEC_STATIC int32_t videodec_flush(Ctrl *ctrl, FrameBuffer *buffer, PictureInfo *info) {
    int32_t r=check(ctrl,buffer,info);
    if (r) return r;
    Decoder *d=ctrl->handle;
    avcodec_send_packet(d->codec,NULL); /* AVERROR_EOF once draining: the rest still comes out */
    return receive(d,buffer,info);
}
static ABI int32_t videodec_reset(Ctrl *ctrl) {
    if (!ctrl) return ERR_ARGUMENT_POINTER;
    if (!ctrl->handle) return ERR_HANDLE;
    avcodec_flush_buffers(((Decoder *)ctrl->handle)->codec);
    return 0;
}
static ABI int32_t videodec_delete(Ctrl *ctrl) {
    if (!ctrl) return ERR_ARGUMENT_POINTER;
    Decoder *d=ctrl->handle;
    if (!d) return ERR_HANDLE;
    avcodec_free_context(&d->codec); av_packet_free(&d->packet); av_frame_free(&d->frame); av_frame_free(&d->nv12);
    av_frame_free(&d->hw_nv12);
    sws_freeContext(d->sws);
    free(d);
    ctrl->handle=NULL;
    return 0;
}

#ifdef PCRT_VIDEO_OFFLOAD
#undef videodec_decode
#undef videodec_flush
#endif
static const RuntimeExport exports[]={
    {"sceVideodecQueryResourceInfo",videodec_query}, {"sceVideodecCreateDecoder",videodec_create},
    {"sceVideodecDecode",videodec_decode}, {"sceVideodecFlush",videodec_flush},
    {"sceVideodecReset",videodec_reset}, {"sceVideodecDeleteDecoder",videodec_delete},
};
uintptr_t runtime_videodec_resolve(const char *name) { return RUNTIME_LOOKUP(exports,name); }
