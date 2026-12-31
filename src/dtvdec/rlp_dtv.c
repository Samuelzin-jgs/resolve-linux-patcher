/*
 * H.266/VVC (with LCEVC enhancement) and MPEG-H 3D Audio decoding for Resolve.
 *
 * Resolve decodes through its bundled FFmpeg 6.0, which has neither codec.  This
 * library carries a private static FFmpeg 9 and takes over Resolve's avcodec_*
 * calls -- by rewriting the main program's PLT slots -- for contexts of these two
 * codecs only; every other context goes to the bundled library untouched.
 * It is loaded by the dtv_codecs trampoline (src/trampoline/opusadd.c).
 *
 *   RLP_LCEVC=vulkan|cpu|off   LCEVC pipeline (default: vulkan, else cpu)
 *   RLP_DTV_LOG=<file>         trace
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <LCEVC/lcevc_dec.h>
#include <libavcodec/avcodec.h>
#include <libavutil/cpu.h>
#include <libavutil/imgutils.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>

/* --- FFmpeg 6.0 side: only what Resolve touches ------------------------- */
/* Offsets of the bundled libavcodec 60.3 / libavutil 58.2 public structs. */
#define F(p, off, t) (*(t *)((char *)(p) + (off)))
enum {
    C_CODEC_TYPE = 0x0c, C_CODEC = 0x10, C_CODEC_ID = 0x1c, C_EXTRADATA = 0x58,
    C_EXTRADATA_SIZE = 0x60, C_WIDTH = 0x74, C_HEIGHT = 0x78, C_CODED_W = 0x7c,
    C_CODED_H = 0x80, C_PIX_FMT = 0x88, C_PRIMARIES = 0x144, C_TRC = 0x148,
    C_SPACE = 0x14c, C_RANGE = 0x150, C_RATE = 0x160, C_CHANNELS = 0x164,
    C_SAMPLE_FMT = 0x168,
    C_GET_BUFFER2 = 0x198, C_THREADS = 0x27c, C_CH_LAYOUT = 0x390,

    P_PTS = 0x08, P_DTS = 0x10, P_DATA = 0x18, P_SIZE = 0x20, P_FLAGS = 0x28,

    A_DATA = 0x00, A_LINESIZE = 0x40, A_EXTENDED = 0x60, A_WIDTH = 0x68,
    A_HEIGHT = 0x6c, A_NB_SAMPLES = 0x70, A_FORMAT = 0x74, A_KEY = 0x78,
    A_PTS = 0x88, A_PKT_DTS = 0x90, A_CHANNELS = 0x17c,
    A_CH_LAYOUT = 0x1c0,
};
enum { ID_VVC = 196, ID_MPEGH = 86107 };      /* AV_CODEC_ID_* in 6.0 */

static struct {
    const void *(*find_decoder)(int);
    void *(*alloc_context3)(const void *);
    int (*open2)(void *, const void *, void *);
    int (*close)(void *);
    void (*free_context)(void **);
    int (*send_packet)(void *, const void *);
    int (*receive_frame)(void *, void *);
    void (*flush_buffers)(void *);
    int (*default_get_buffer2)(void *, void *, int);
    void (*frame_unref)(void *);
    int (*frame_get_buffer)(void *, int);
    int (*channel_layout_from_mask)(void *, uint64_t);
} real;

/* AVCodec as Resolve sees it: it only passes the pointer back to us. */
struct codec60 { const char *name, *long_name; int type, id; char rest[256]; };
static const struct codec60 fake_vvc   = { "vvc", "VVC + LCEVC", 0, ID_VVC, "" };
static const struct codec60 fake_mpegh = { "mpegh", "MPEG-H 3D Audio", 1, ID_MPEGH, "" };

#define QUEUE 6     /* pictures in flight: keeps the GPU fed while VVC decodes */

struct dec {
    struct dec *next;
    void *c60;
    AVCodecContext *ctx;
    AVPacket *pkt;
    AVFrame *frame;
    /* LCEVC: enhanced pictures in flight, oldest first */
    LCEVC_DecoderHandle lc;
    int lc_state;               /* 0 not tried, 1 ready, -1 unavailable */
    uint64_t lc_ts;
    AVFrame *q[QUEUE];          /* output pictures; enhanced[] says who owns them */
    char enhanced[QUEUE];
    int nq;
    AVBufferPool *pool;
    size_t pool_size;
    int cpu;                    /* probing: do not start a Vulkan device */
    int out_w, out_h;           /* the size Resolve was told; 0 = as decoded */
    /* MPEG-H: Resolve's packet reader, and where we are in it */
    void *src;
    int64_t want, feed, last;   /* packet asked for, to feed, last delivered */
    int held;                   /* d->frame is for a later packet */
    int channels;
};
static struct dec *decs;
static pthread_mutex_t decs_lock = PTHREAD_MUTEX_INITIALIZER;

static FILE *logf_;
#define LOG(...) do { if (logf_) { fprintf(logf_, __VA_ARGS__); fflush(logf_); } } while (0)

static struct dec *find(void *c60, int unlink)
{
    struct dec **p, *d;
    pthread_mutex_lock(&decs_lock);
    for (p = &decs; (d = *p) && d->c60 != c60; p = &d->next) ;
    if (d && unlink) *p = d->next;
    pthread_mutex_unlock(&decs_lock);
    return d;
}

/* --- LCEVC ----------------------------------------------------------------- */
static LCEVC_ColorFormat lc_format(int fmt)
{
    return fmt == AV_PIX_FMT_YUV420P ? LCEVC_I420_8
         : fmt == AV_PIX_FMT_YUV420P10 ? LCEVC_I420_10_LE : LCEVC_ColorFormat_Unknown;
}

static int lc_try(struct dec *d, const char *pipeline)
{
    LCEVC_AccelContextHandle none = { 0 };
    if (LCEVC_CreateDecoder(&d->lc, none) != LCEVC_Success) return -1;
    if (LCEVC_ConfigureDecoderString(d->lc, "pipeline", pipeline) == LCEVC_Success) {
        LCEVC_ConfigureDecoderInt(d->lc, "log_level", LCEVC_LogError);
        /* The default of one frame context makes the GPU wait for the CPU. */
        LCEVC_ConfigureDecoderInt(d->lc, "vulkan_contexts", 4);
        if (LCEVC_InitializeDecoder(d->lc) == LCEVC_Success) return 1;
    }
    LCEVC_DestroyDecoder(d->lc);
    d->lc.hdl = 0;
    return -1;
}

static void lc_open(struct dec *d)
{
    const char *want = getenv("RLP_LCEVC");
    int cpu = d->cpu || (want && !strcmp(want, "cpu"));
    d->lc_state = cpu ? -1 : lc_try(d, "vulkan");
    if (d->lc_state < 0) { cpu = 1; d->lc_state = lc_try(d, "cpu"); }
    LOG("lcevc %s -> %d\n", cpu ? "cpu" : "vulkan", d->lc_state);
}

static int lc_picture(struct dec *d, AVFrame *f, LCEVC_PictureHandle *pic)
{
    LCEVC_PictureDesc desc;
    LCEVC_PicturePlaneDesc planes[3] = { 0 };
    if (LCEVC_DefaultPictureDesc(&desc, lc_format(f->format), f->width, f->height)) return -1;
    for (int i = 0; i < 3; i++) {
        planes[i].firstSample = f->data[i];
        planes[i].rowByteStride = f->linesize[i];
    }
    return LCEVC_AllocPictureExternal(d->lc, &desc, NULL, planes, pic) ? -1 : 0;
}

static void lc_reap_bases(struct dec *d)
{
    LCEVC_PictureHandle p;
    while (LCEVC_ReceiveDecoderBase(d->lc, &p) == LCEVC_Success) {
        AVFrame *base = NULL;
        LCEVC_GetPictureUserData(d->lc, p, (void **)&base);
        LCEVC_FreePicture(d->lc, p);
        av_frame_free(&base);
    }
}

static AVFrame *new_picture(struct dec *d, int fmt, int w, int h)
{
    AVFrame *f = av_frame_alloc();
    int size = av_image_get_buffer_size(fmt, FFALIGN(w, 64), h, 64);
    if (!f || size < 0) goto fail;
    if (!d->pool || d->pool_size != (size_t)size) {
        av_buffer_pool_uninit(&d->pool);
        d->pool = av_buffer_pool_init(size, NULL);
        d->pool_size = size;
    }
    if (!d->pool || !(f->buf[0] = av_buffer_pool_get(d->pool))) goto fail;
    f->format = fmt; f->width = w; f->height = h;
    if (av_image_fill_arrays(f->data, f->linesize, f->buf[0]->data, fmt,
                             FFALIGN(w, 64), h, 64) < 0) goto fail;
    f->extended_data = f->data;
    return f;
fail:
    av_frame_free(&f);
    return NULL;
}

/* Hand d->frame and its enhancement to LCEVC; the result is the queued picture. */
static AVFrame *lc_submit(struct dec *d)
{
    AVFrame *in = d->frame, *base = NULL, *out = NULL;
    const AVFrameSideData *sd = av_frame_get_side_data(in, AV_FRAME_DATA_LCEVC);
    LCEVC_PictureHandle pb, po;
    LCEVC_PictureDesc desc;
    uint64_t ts = d->lc_ts;

    if (!sd || lc_format(in->format) == LCEVC_ColorFormat_Unknown) return NULL;
    if (!d->lc_state) lc_open(d);
    if (d->lc_state < 0) return NULL;
    d->lc_ts++;
    if (LCEVC_SendDecoderEnhancementData(d->lc, ts, sd->data, sd->size)) return NULL;
    if (!(base = av_frame_clone(in)) || lc_picture(d, base, &pb) < 0) goto skip;
    LCEVC_SetPictureUserData(d->lc, pb, base);
    if (LCEVC_SendDecoderBase(d->lc, ts, pb, -1, base)) {
        LCEVC_FreePicture(d->lc, pb);
        goto skip;
    }
    base = NULL;                                    /* lc_reap_bases frees it */
    if (LCEVC_PeekDecoderPictureDesc(d->lc, ts, &desc) ||
        desc.colorFormat != lc_format(in->format) ||
        !(out = new_picture(d, in->format, desc.width, desc.height)) ||
        lc_picture(d, out, &po) < 0) goto skip;
    if (LCEVC_SendDecoderPicture(d->lc, po)) {
        LCEVC_FreePicture(d->lc, po);
        goto skip;
    }
    av_frame_copy_props(out, in);
    return out;
skip:
    LOG("lcevc: frame %lu passed through\n", (unsigned long)ts);
    LCEVC_SkipDecoder(d->lc, ts);
    av_frame_free(&base);
    av_frame_free(&out);
    return NULL;
}

/* Wait for the oldest enhanced picture (they come back in order). */
static int lc_wait(struct dec *d)
{
    LCEVC_PictureHandle p;
    LCEVC_DecodeInformation info;
    LCEVC_ReturnCode res;
    int tries = 0;
    while ((res = LCEVC_ReceiveDecoderPicture(d->lc, &p, &info)) == LCEVC_Again && tries++ < 20000) {
        lc_reap_bases(d);
        usleep(100);
    }
    if (res == LCEVC_Success) LCEVC_FreePicture(d->lc, p);
    lc_reap_bases(d);
    return res == LCEVC_Success ? 0 : AVERROR_EXTERNAL;
}

static void queue_clear(struct dec *d)
{
    int busy = 0;
    for (int i = 0; i < d->nq; i++) busy |= d->enhanced[i];
    /* The pictures in flight are ours: LCEVC must let go before they are freed. */
    if (busy) {
        LCEVC_FlushDecoder(d->lc);
        LCEVC_SynchronizeDecoder(d->lc, true);
        LCEVC_PictureHandle p;
        LCEVC_DecodeInformation info;
        while (LCEVC_ReceiveDecoderPicture(d->lc, &p, &info) == LCEVC_Success)
            LCEVC_FreePicture(d->lc, p);
        lc_reap_bases(d);
    }
    while (d->nq) av_frame_free(&d->q[--d->nq]);
}

/* Next output picture in d->frame: decode ahead, take the oldest. */
static int video_receive(struct dec *d)
{
    int ret = 0;
    while (d->nq < QUEUE && (ret = avcodec_receive_frame(d->ctx, d->frame)) >= 0) {
        AVFrame *out = lc_submit(d);
        d->enhanced[d->nq] = !!out;
        if (!out && !(out = av_frame_clone(d->frame))) return AVERROR(ENOMEM);
        d->q[d->nq++] = out;
        av_frame_unref(d->frame);
    }
    if (!d->nq || (d->nq < QUEUE && ret == AVERROR(EAGAIN))) return ret;
    AVFrame *out = d->q[0];
    ret = d->enhanced[0] ? lc_wait(d) : 0;
    memmove(d->q, d->q + 1, --d->nq * sizeof(d->q[0]));
    memmove(d->enhanced, d->enhanced + 1, d->nq);
    av_frame_move_ref(d->frame, out);
    av_frame_free(&out);
    return ret;
}

static void dec_free(struct dec *d)
{
    if (!d) return;
    queue_clear(d);
    if (d->lc_state > 0) LCEVC_DestroyDecoder(d->lc);
    av_buffer_pool_uninit(&d->pool);
    avcodec_free_context(&d->ctx);
    av_packet_free(&d->pkt);
    av_frame_free(&d->frame);
    free(d);
}

static const void *w_find_decoder(int id)
{
    return id == ID_VVC ? (const void *)&fake_vvc
         : id == ID_MPEGH ? (const void *)&fake_mpegh : real.find_decoder(id);
}

static void *w_alloc_context3(const void *codec)
{
    if (codec != &fake_vvc && codec != &fake_mpegh)
        return real.alloc_context3(codec);
    void *c = real.alloc_context3(NULL);
    if (c) {
        F(c, C_CODEC_TYPE, int) = ((const struct codec60 *)codec)->type;
        F(c, C_CODEC_ID, int)   = ((const struct codec60 *)codec)->id;
    }
    return c;
}

/* What rlp_dtv_config found out, appended to the vvcC box: Resolve hands that
 * back as extradata, and reads the clip's format from it (dtv_info). */
struct trailer {
    char magic[8];
    uint16_t width, height, bits, chroma;
    uint8_t primaries, trc, matrix, pad[5];
};
#define TRAILER_MAGIC "RLPdtv1"

static const struct trailer *trailer_of(const uint8_t *x, int n)
{
    const struct trailer *t = (const void *)(x + n - (int)sizeof(*t));
    return x && n > (int)sizeof(*t) && !memcmp(t->magic, TRAILER_MAGIC, 8) ? t : NULL;
}

/* Resolve's 2.0, 5.1, 5.1.4 and 7.1.4; the masks libmpeghdec's CICP table has. */
static uint64_t layout_mask(int channels)
{
    return channels == 6 ? AV_CH_LAYOUT_5POINT1
         : channels == 10 ? AV_CH_LAYOUT_5POINT1POINT4
         : channels == 12 ? AV_CH_LAYOUT_7POINT1POINT4 : AV_CH_LAYOUT_STEREO;
}

static int dec_open(struct dec *d, int video, const uint8_t *x, int n)
{
    AVDictionary *opts = NULL;
    const AVCodec *codec = avcodec_find_decoder_by_name(video ? "vvc" : "libmpeghdec");
    if (!codec || !(d->ctx = avcodec_alloc_context3(codec)) ||
        !(d->pkt = av_packet_alloc()) || !(d->frame = av_frame_alloc()))
        return AVERROR(ENOMEM);

    struct trailer t;
    if (video && trailer_of(x, n)) {
        memcpy(&t, trailer_of(x, n), sizeof(t));
        d->out_w = t.width; d->out_h = t.height;
        n -= sizeof(t);
    }
    if (video && n > 4 && x && !AV_RB32(x)) { x += 4; n -= 4; }  /* vvcC version/flags */
    if (n > 0 && x) {
        if (!(d->ctx->extradata = av_mallocz(n + AV_INPUT_BUFFER_PADDING_SIZE)))
            return AVERROR(ENOMEM);
        memcpy(d->ctx->extradata, x, n);
        d->ctx->extradata_size = n;
    }
    if (video) {
        const char *th = getenv("RLP_DTV_THREADS");
        d->ctx->thread_count = th ? atoi(th) : 4;    /* more only adds lock contention */
        /* The VVC decoder keeps one set of tables (45 MB) per CPU, not per thread,
         * and Resolve opens a decoder for each place it reads. */
        av_cpu_force_count(d->ctx->thread_count);
        /* Enhancement comes out as side data; lc_submit applies it. */
        d->ctx->export_side_data |= AV_CODEC_EXPORT_DATA_ENHANCEMENTS;
        const char *lc = getenv("RLP_LCEVC");
        if (lc && !strcmp(lc, "off")) d->lc_state = -1;
    } else {
        /* The container leaves the channel count to the bitstream; the decoder
         * renders any MPEG-H scene to the layout it is asked for. */
        d->ctx->sample_rate = 48000;
        av_channel_layout_from_mask(&d->ctx->ch_layout, layout_mask(d->channels));
        d->ctx->pkt_timebase = (AVRational){ 1, 48000 };
    }
    int ret = avcodec_open2(d->ctx, codec, &opts);
    av_dict_free(&opts);
    return ret;
}

static void export_audio(struct dec *d)
{
    void *c = d->c60;
    F(c, C_RATE, int) = 48000;
    F(c, C_CHANNELS, int) = d->channels;              /* Resolve sizes by this one */
    F(c, C_SAMPLE_FMT, int) = AV_SAMPLE_FMT_FLT;      /* same values in 6.0 */
    real.channel_layout_from_mask((char *)c + C_CH_LAYOUT, layout_mask(d->channels));
}

static int w_open2(void *c, const void *codec, void *opts)
{
    if (codec != &fake_vvc && codec != &fake_mpegh)
        return real.open2(c, codec, opts);
    struct dec *d = calloc(1, sizeof(*d));
    if (!d) return AVERROR(ENOMEM);
    d->c60 = c;
    d->channels = 2;
    int video = codec == &fake_vvc, ret = dec_open(d, video, F(c, C_EXTRADATA, uint8_t *),
                                                    F(c, C_EXTRADATA_SIZE, int));
    LOG("open %s %dx%d extradata %d (%02x) -> %d\n", video ? "vvc" : "mpegh",
        F(c, C_WIDTH, int), F(c, C_HEIGHT, int), F(c, C_EXTRADATA_SIZE, int),
        F(c, C_EXTRADATA_SIZE, int) ? F(c, C_EXTRADATA, uint8_t *)[0] : 0, ret);
    if (ret < 0) { dec_free(d); return ret; }
    if (!video) export_audio(d);
    pthread_mutex_lock(&decs_lock);
    d->next = decs; decs = d;
    pthread_mutex_unlock(&decs_lock);
    return 0;
}

static int w_close(void *c)
{
    struct dec *d = find(c, 1);
    if (d) { dec_free(d); return 0; }
    return real.close(c);
}

static void w_free_context(void **c)
{
    if (c && *c) dec_free(find(*c, 1));
    real.free_context(c);
}

static int w_send_packet(void *c, const void *p)
{
    struct dec *d = find(c, 0);
    if (!d) return real.send_packet(c, p);
    if (d->src) return 0;                       /* audio_pull reads the packets */
    const uint8_t *data = p ? F(p, P_DATA, uint8_t *) : NULL;
    int size = p ? F(p, P_SIZE, int) : 0, ret;
    if (!data || size <= 0)
        return avcodec_send_packet(d->ctx, NULL);
    if ((ret = av_new_packet(d->pkt, size)) < 0) return ret;
    memcpy(d->pkt->data, data, size);
    d->pkt->pts   = F(p, P_PTS, int64_t);
    d->pkt->dts   = F(p, P_DTS, int64_t);
    d->pkt->flags = F(p, P_FLAGS, int);
    ret = avcodec_send_packet(d->ctx, d->pkt);
    LOG("send %p %d bytes pts %ld head %02x%02x%02x%02x%02x%02x -> %d\n", c, size,
        (long)d->pkt->pts, data[0], data[1], data[2], data[3], data[4], data[5], ret);
    av_packet_unref(d->pkt);
    /* An error here takes the whole clip offline: drop the damaged packet. */
    return ret == AVERROR_INVALIDDATA ? 0 : ret;
}

/* Bilinear resize of d->frame to the size Resolve allocates for: a picture that
 * arrives without its enhancement must not be smaller than the others. */
static int fit_output(struct dec *d)
{
    AVFrame *in = d->frame, *out;
    int wide = in->format == AV_PIX_FMT_YUV420P10;
    if (!d->out_w || (in->width == d->out_w && in->height == d->out_h)) return 0;
    if (!wide && in->format != AV_PIX_FMT_YUV420P) return AVERROR_PATCHWELCOME;
    if (!(out = new_picture(d, in->format, d->out_w, d->out_h))) return AVERROR(ENOMEM);
    for (int p = 0; p < 3; p++) {
        int sh = p > 0, iw = (in->width + sh) >> sh, ih = (in->height + sh) >> sh;
        int ow = (d->out_w + sh) >> sh, oh = (d->out_h + sh) >> sh;
        for (int y = 0; y < oh; y++) {
            int fy = av_clip((int)(((2 * y + 1LL) * ih << 7) / oh) - 128, 0, (ih - 1) << 8);
            const uint8_t *a = in->data[p] + (fy >> 8) * in->linesize[p];
            const uint8_t *b = fy >> 8 < ih - 1 ? a + in->linesize[p] : a;
            uint8_t *o = out->data[p] + y * out->linesize[p];
            for (int x = 0; x < ow; x++) {
                int fx = av_clip((int)(((2 * x + 1LL) * iw << 7) / ow) - 128, 0, (iw - 1) << 8);
                int i = fx >> 8, j = FFMIN(i + 1, iw - 1), u = fx & 255, v = fy & 255;
#define PX(q, k) (wide ? ((const uint16_t *)(q))[k] : (q)[k])
                int s = ((PX(a, i) * (256 - u) + PX(a, j) * u) * (256 - v) +
                         (PX(b, i) * (256 - u) + PX(b, j) * u) * v + 32768) >> 16;
                if (wide) ((uint16_t *)o)[x] = s; else o[x] = s;
            }
        }
    }
    LOG("resized %dx%d to %dx%d\n", in->width, in->height, d->out_w, d->out_h);
    av_frame_copy_props(out, in);
    av_frame_unref(in);
    av_frame_move_ref(in, out);
    av_frame_free(&out);
    return 0;
}

static int give_video(struct dec *d, void *f60)
{
    void *c = d->c60;
    AVFrame *f = d->frame;
    int ret;
    F(c, C_WIDTH, int)     = F(c, C_CODED_W, int) = f->width;
    F(c, C_HEIGHT, int)    = F(c, C_CODED_H, int) = f->height;
    F(c, C_PIX_FMT, int)   = f->format;       /* 420p/420p10: same in 6.0 */
    F(c, C_PRIMARIES, int) = d->ctx->color_primaries;
    F(c, C_TRC, int)       = d->ctx->color_trc;
    F(c, C_SPACE, int)     = d->ctx->colorspace;
    F(c, C_RANGE, int)     = d->ctx->color_range;
    F(f60, A_WIDTH, int)   = f->width;
    F(f60, A_HEIGHT, int)  = f->height;
    F(f60, A_FORMAT, int)  = f->format;
    /* Resolve's own allocator, when it has set one for this size. */
    int (*gb)(void *, void *, int) = F(c, C_GET_BUFFER2, void *);
    ret = gb && gb != real.default_get_buffer2 ? gb(c, f60, 0) : real.frame_get_buffer(f60, 0);
    if (ret < 0) return ret;
    F(f60, A_EXTENDED, void *) = f60;
    av_image_copy(&F(f60, A_DATA, uint8_t *), &F(f60, A_LINESIZE, int),
                  (const uint8_t **)f->data, f->linesize, f->format, f->width, f->height);
    F(f60, A_KEY, int) = !!(f->flags & AV_FRAME_FLAG_KEY);
    return 0;
}

/* `f` NULL: silence. Interleaved: Resolve reads only data[0..7] of planar ones. */
static int give_audio(struct dec *d, AVFrame *f, void *f60)
{
    int ret, ch = d->channels, n = f ? f->nb_samples : 1024;
    if (f && f->ch_layout.nb_channels != ch) return AVERROR_BUG;
    F(f60, A_FORMAT, int)     = AV_SAMPLE_FMT_FLT;
    F(f60, A_NB_SAMPLES, int) = n;
    F(f60, A_CHANNELS, int)   = ch;
    real.channel_layout_from_mask((char *)f60 + A_CH_LAYOUT, layout_mask(ch));
    if ((ret = real.frame_get_buffer(f60, 0)) < 0) return ret;
    const int32_t *in = f ? (const int32_t *)f->data[0] : NULL;
    float *out = F(f60, A_DATA, float *);
    for (int i = 0; i < n * ch; i++) out[i] = in ? in[i] * (1.0f / 2147483648.0f) : 0;
    return 0;
}

/* --- MPEG-H packets -------------------------------------------------------
 * Resolve expects packet n to decode to block n, starting anywhere. MPEG-H gives
 * a block one packet late and starts only at a packet with a configuration
 * (about one a second), so we read the packets we need ourselves.
 */
enum { MAX_PREROLL = 400 };

static uint32_t mhas_value(const uint8_t *p, int n, int *bit, int a, int b, int c)
{
    uint32_t v = 0;
    for (const int *w = (const int[]){ a, b, c, 0 }; *w; w++) {
        uint32_t x = 0;
        for (int i = 0; i < *w; i++, ++*bit)
            x = x << 1 | (*bit < n * 8 ? p[*bit >> 3] >> (7 - (*bit & 7)) & 1 : 0);
        v += x;
        if (x != (1u << *w) - 1) break;
    }
    return v;
}

/* Channels to render this MHAS packet's configuration (PACTYP_MPEGH3DACFG) to:
 * its reference layout, or stereo for one Resolve has no format for.
 * 0: the packet carries none. */
static int mhas_channels(const uint8_t *p, int n)
{
    int64_t bit = 0;
    while (bit < n * 8LL) {
        int at = bit, type = mhas_value(p, n, &at, 3, 8, 8);
        mhas_value(p, n, &at, 2, 8, 32);
        int64_t length = mhas_value(p, n, &at, 11, 24, 24);
        if (type == 1) {
            at += 8;                                    /* profile and level */
            if (mhas_value(p, n, &at, 5, 0, 0) == 31) at += 24;     /* rate */
            at += 5;                    /* frame length, reserved, delay flag */
            if (mhas_value(p, n, &at, 2, 0, 0)) return 2;
            switch (mhas_value(p, n, &at, 6, 0, 0)) {   /* CICP layout */
            case 6:  return 6;
            case 16: return 10;
            case 19: return 12;
            default: return 2;
            }
        }
        bit = at + length * 8;
    }
    return 0;
}

static int read_packet(struct dec *d, int64_t i)
{
    void **vt = *(void ***)d->src, *info[3] = { 0 };
    size_t (*size)(void *, int64_t) = vt[0x30 / 8];
    char (*read)(void *, int64_t, void *, int, void *) = vt[0x28 / 8];
    size_t n = i < 0 ? 0 : size(d->src, i);
    if (!n || n > 1 << 20) return AVERROR_EOF;
    int ret = av_new_packet(d->pkt, n);
    if (ret < 0) return ret;
    ret = read(d->src, i, d->pkt->data, 1, info) ? 0 : AVERROR(EIO);
    free(info[0]);
    if (ret < 0) av_packet_unref(d->pkt);
    d->pkt->pts = d->pkt->dts = i * 1024;
    return ret;
}

/* Block d->want in d->frame; 0 when there is none (silence). */
static int audio_pull(struct dec *d)
{
    if (d->want != d->last + 1) {
        /* The first blocks after a start are not exact yet: skip the nearest. */
        int64_t i = d->want - 2, stop = FFMAX(0, d->want - MAX_PREROLL);
        while (--i > stop) {
            int ok = read_packet(d, i) >= 0 && mhas_channels(d->pkt->data, d->pkt->size);
            av_packet_unref(d->pkt);
            if (ok) break;
        }
        avcodec_flush_buffers(d->ctx);
        av_frame_unref(d->frame);
        d->held = 0;
        d->feed = FFMAX(i, 0);
        LOG("audio seek to %ld from %ld\n", (long)d->want, (long)d->feed);
    }
    d->last = d->want;
    for (int tries = 0; tries < 2 * MAX_PREROLL; tries++) {
        int ret = d->held ? 0 : avcodec_receive_frame(d->ctx, d->frame);
        if (ret >= 0) {
            int64_t at = (d->frame->pts + 512) >> 10;
            d->held = at > d->want;
            if (at >= d->want) return at == d->want;
            av_frame_unref(d->frame);
        } else if (ret != AVERROR(EAGAIN)) {
            return 0;
        } else if (read_packet(d, d->feed) < 0) {
            avcodec_send_packet(d->ctx, NULL);
        } else {
            d->feed++;
            avcodec_send_packet(d->ctx, d->pkt);    /* a damaged one is skipped */
            av_packet_unref(d->pkt);
        }
    }
    return 0;
}

/* Channels of the MPEG-H track `src` reads, from its first packet.
 * shortcut: a later change of layout is rendered to this one. */
__attribute__((visibility("default")))
int rlp_dtv_channels(void *src)
{
    struct dec d = { .src = src, .pkt = av_packet_alloc() };
    int ch = d.pkt && read_packet(&d, 0) >= 0 ? mhas_channels(d.pkt->data, d.pkt->size) : 0;
    LOG("first MPEG-H packet: %d bytes, %d channels\n", d.pkt ? d.pkt->size : -1, ch);
    av_packet_free(&d.pkt);
    return ch ? ch : 2;
}

/* Called before Resolve sends audio packet `index` of `src` to context `c`. */
__attribute__((visibility("default")))
void rlp_dtv_audio(void *c, void *src, int64_t index)
{
    struct dec *d = find(c, 0);
    if (!d) return;
    if (!d->src) {
        d->last = -2;
        d->src = src;
        int ch = rlp_dtv_channels(src);
        if (ch != d->channels) {                /* opened as stereo: start over */
            avcodec_free_context(&d->ctx);
            av_packet_free(&d->pkt);
            av_frame_free(&d->frame);
            d->channels = ch;
            int ret = dec_open(d, 0, NULL, 0);
            LOG("mpegh with %d channels -> %d\n", ch, ret);
            export_audio(d);
        }
    }
    d->src = src;
    d->want = index;
}

static int w_receive_frame(void *c, void *f60)
{
    struct dec *d = find(c, 0);
    if (!d) return real.receive_frame(c, f60);
    real.frame_unref(f60);
    int video = d->ctx->codec_type == AVMEDIA_TYPE_VIDEO;
    if (d->src) {
        int got = audio_pull(d), res = give_audio(d, got ? d->frame : NULL, f60);
        if (got) av_frame_unref(d->frame);
        else LOG("audio %ld: silence\n", (long)d->want);
        return res;
    }
    int ret = video ? video_receive(d) : avcodec_receive_frame(d->ctx, d->frame);
    if (ret < 0) return ret;
    if (video && (ret = fit_output(d)) < 0) return ret;
    ret = video ? give_video(d, f60) : give_audio(d, d->frame, f60);
    if (ret >= 0) {
        F(f60, A_PTS, int64_t)     = d->frame->pts;
        F(f60, A_PKT_DTS, int64_t) = d->frame->pkt_dts;
    }
    LOG("frame %p pts %ld %dx%d fmt %d ns %d -> %d\n", c, (long)d->frame->pts,
        d->frame->width, d->frame->height, d->frame->format, d->frame->nb_samples, ret);
    av_frame_unref(d->frame);
    if (ret < 0) real.frame_unref(f60);
    return ret;
}

static void w_flush_buffers(void *c)
{
    struct dec *d = find(c, 0);
    if (!d) { real.flush_buffers(c); return; }
    if (d->src) return;                         /* audio_pull does its own */
    queue_clear(d);
    avcodec_flush_buffers(d->ctx);
}

/* --- clip format ---------------------------------------------------------- */
/*
 * The MP4 header gives the size of the base picture; LCEVC's own size is only in
 * the pictures. Decode the first one and store what comes out in the vvcC box.
 * `read_sample`, `set_config`, `pool` and `pool_free` are Resolve's.
 */
__attribute__((visibility("default")))
void rlp_dtv_config(char *reader,
                    void *(*read_sample)(void **out, void *reader, int index, int off, size_t *size),
                    void (*set_config)(void *track, void *vec, unsigned tag),
                    void *(*pool)(void), void (*pool_free)(void *pool, void *p))
{
    static struct { uint64_t key; struct trailer t; } cache[16];
    static int ncache;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    enum { VVC1 = 0x76766331, VVCC = 0x76766343 };
    char *track = reader + 8, *entry = F(track, 0x10, char *);
    if (!entry || F(entry, 8, int) != VVC1 || F(entry, 0x318, int) != VVCC) return;
    uint8_t **vec = (uint8_t **)(entry + 0x320);
    int n = vec[1] - vec[0];
    void *sample = NULL;
    size_t size = 0;
    if (n <= 0 || trailer_of(vec[0], n)) return;
    read_sample(&sample, reader, 0, 0, &size);
    if (!sample) return;

    uint64_t key = size;
    for (size_t i = 0; i < size; i++) key = (key ^ ((uint8_t *)sample)[i]) * 0x100000001b3ULL;
    struct trailer t = { .magic = "" };
    pthread_mutex_lock(&lock);
    for (int i = 0; i < FFMIN(ncache, 16); i++)
        if (cache[i].key == key) t = cache[i].t;
    if (!t.magic[0]) {
        struct dec *d = calloc(1, sizeof(*d));
        if (d) {
            d->cpu = 1;
            if (dec_open(d, 1, vec[0], n) >= 0 && av_new_packet(d->pkt, size) >= 0) {
                memcpy(d->pkt->data, sample, size);
                if (avcodec_send_packet(d->ctx, d->pkt) >= 0 &&
                    avcodec_send_packet(d->ctx, NULL) >= 0 && video_receive(d) >= 0) {
                    t = (struct trailer){ TRAILER_MAGIC, d->frame->width, d->frame->height,
                        d->frame->format == AV_PIX_FMT_YUV420P ? 8 : 10, 420,
                        d->ctx->color_primaries, d->ctx->color_trc, d->ctx->colorspace, { 0 } };
                    cache[ncache % 16].key = key;
                    cache[ncache++ % 16].t = t;
                }
            }
            dec_free(d);
        }
    }
    pthread_mutex_unlock(&lock);
    pool_free(pool(), sample);
    LOG("config: first picture %zu bytes -> %dx%d %d bits\n", size, t.width, t.height, t.bits);
    uint8_t *x = t.magic[0] ? malloc(n + sizeof(t)) : NULL;
    if (!x) return;
    memcpy(x, vec[0], n);
    memcpy(x + n, &t, sizeof(t));
    uint8_t *v[3] = { x, x + n + sizeof(t), x + n + sizeof(t) };
    set_config(track, v, VVCC);
    F(entry, 0x210, uint16_t) = t.width;        /* sample entry's size */
    F(entry, 0x212, uint16_t) = t.height;
    free(x);
}

/* --- PLT slots of the main program --------------------------------------- */
static const struct { const char *name; void *fn; void **real; } hooks[] = {
    { "avcodec_find_decoder",   w_find_decoder,   (void **)&real.find_decoder },
    { "avcodec_alloc_context3", w_alloc_context3, (void **)&real.alloc_context3 },
    { "avcodec_open2",          w_open2,          (void **)&real.open2 },
    { "avcodec_close",          w_close,          (void **)&real.close },
    { "avcodec_free_context",   w_free_context,   (void **)&real.free_context },
    { "avcodec_send_packet",    w_send_packet,    (void **)&real.send_packet },
    { "avcodec_receive_frame",  w_receive_frame,  (void **)&real.receive_frame },
    { "avcodec_flush_buffers",  w_flush_buffers,  (void **)&real.flush_buffers },
};
#define NHOOKS (sizeof(hooks) / sizeof(hooks[0]))

static int main_program(struct dl_phdr_info *info, size_t size, void *out)
{
    (void)size;
    *(struct dl_phdr_info *)out = *info;
    return 1;                                   /* the first object is main */
}

/* Resolve's decoders keep using FFmpeg 6 unless every slot is found. */
__attribute__((visibility("default"))) int rlp_dtv_init(void)
{
    static int done;
    struct dl_phdr_info m = { 0 };
    const ElfW(Dyn) *dyn = NULL;
    const ElfW(Sym) *sym = NULL;
    const ElfW(Rela) *rel = NULL;
    const char *str = NULL, *lp = getenv("RLP_DTV_LOG");
    size_t nrel = 0;
    void **slot[NHOOKS] = { 0 };

    if (done) return done;
    if (lp && *lp) logf_ = fopen(lp, "a");
    dl_iterate_phdr(main_program, &m);
    for (int i = 0; i < m.dlpi_phnum; i++)
        if (m.dlpi_phdr[i].p_type == PT_DYNAMIC)
            dyn = (void *)(m.dlpi_addr + m.dlpi_phdr[i].p_vaddr);
    for (; dyn && dyn->d_tag != DT_NULL; dyn++) {
        if (dyn->d_tag == DT_SYMTAB)   sym = (void *)dyn->d_un.d_ptr;
        if (dyn->d_tag == DT_STRTAB)   str = (void *)dyn->d_un.d_ptr;
        if (dyn->d_tag == DT_JMPREL)   rel = (void *)dyn->d_un.d_ptr;
        if (dyn->d_tag == DT_PLTRELSZ) nrel = dyn->d_un.d_val / sizeof(*rel);
    }
    if (!sym || !str || !rel) return 0;
    void *c60 = dlopen("libavcodec.so.60", RTLD_NOW | RTLD_NOLOAD);
    void *u58 = dlopen("libavutil.so.58", RTLD_NOW | RTLD_NOLOAD);
    if (!c60 || !u58) return 0;
    /* The offsets above are only valid for the libraries they were read from. */
    unsigned (*ver)(void) = dlsym(c60, "avcodec_version");
    if (!ver || ver() >> 8 != (60 << 8 | 3)) { LOG("unexpected libavcodec\n"); return 0; }
    real.frame_unref = dlsym(u58, "av_frame_unref");
    real.frame_get_buffer = dlsym(u58, "av_frame_get_buffer");
    real.channel_layout_from_mask = dlsym(u58, "av_channel_layout_from_mask");
    real.default_get_buffer2 = dlsym(c60, "avcodec_default_get_buffer2");
    if (!real.default_get_buffer2 || !real.frame_unref || !real.frame_get_buffer || !real.channel_layout_from_mask) return 0;
    for (size_t k = 0; k < NHOOKS; k++)
        if (!(*hooks[k].real = dlsym(c60, hooks[k].name))) return 0;
    for (size_t i = 0; i < nrel; i++) {
        const char *n = str + sym[ELF64_R_SYM(rel[i].r_info)].st_name;
        if (strncmp(n, "avcodec_", 8)) continue;
        for (size_t k = 0; k < NHOOKS; k++)
            if (!strcmp(n, hooks[k].name)) slot[k] = (void **)(m.dlpi_addr + rel[i].r_offset);
    }
    for (size_t k = 0; k < NHOOKS; k++)
        if (!slot[k]) { LOG("no slot for %s\n", hooks[k].name); return 0; }
    for (size_t k = 0; k < NHOOKS; k++)
        __atomic_store_n(slot[k], hooks[k].fn, __ATOMIC_RELEASE);
    LOG("active\n");
    return done = 1;
}
