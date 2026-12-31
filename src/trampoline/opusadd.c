/*
 * Additive Opus-in-Matroska (MKV / WebM) support for DaVinci Resolve --
 * e9patch trampolines.  Kept apart from aacadd.c so the AAC patch set keeps
 * using its shipped trampoline binary unchanged.
 *
 *   (compiled with e9compile.sh; see aacpatch/additive.py for the e9tool wiring)
 */

#include "stdlib.c"

/* --- MKV / WebM: Opus (A_OPUS) ----------------------------------------- */
/*
 * The Matroska reader has no A_OPUS case at all, but Resolve ships its own
 * Opus decoder class (used by the QuickTime path for the 'opus' fourcc).  These
 * functions give A_OPUS a new codec_type (MKV_OPUS_TYPE) and route it through
 * the MKV pipeline to that native decoder.  Every one returns 0 unless the
 * track is Opus, so the original instruction runs unchanged for every other
 * codec -- the same additive rule as the AAC functions above.
 *
 *   mkv_opus_parse   CodecID parser: accept "A_OPUS", fill the descriptor
 *   mkv_opus_info    getCodecInfo: codec_type 8 -> 'opus' fourcc
 *   mkv_opus_cookie  magic cookie: OpusHead (CodecPrivate) -> dOps (ISO-BMFF)
 *   redirect         dispatch gate `cmp eax,7; ja reject`: let type 8 through
 *   mkv_opus_ctor    decoder dispatch: construct the native Opus decoder
 *   mkv_opus_index   sample index: send type 8 down the per-packet arm
 *   mkv_opus_frames  ...and count each packet's samples from its TOC byte
 */
#define MKV_OPUS_TYPE   8
#define OPUS_FRAME      0           /* 0 = variable: per-packet sample index (like FLAC/MP3) */

static int mkv_variable_type(long rbx, unsigned int type)
{
    /* Opus always; AC-3 only when mkv_ac3_format switched it to variable
       mode (frames-per-packet 0) -- otherwise stock fixed-mode behaviour. */
    return type == 8 || (type == 3 && *(const int *)(rbx + 0x4c) == 0);
}

/* libc++ std::string at r12+0x78 (the track's CodecID). */
static int mkv_codecid_eq(long r12, const char *s, long n)
{
    const unsigned char f = *(const unsigned char *)(r12 + 0x78);
    const char *p;
    long len, i;
    if (f & 1) { len = *(const long *)(r12 + 0x80);
                 p = *(const char **)(r12 + 0x88); }
    else       { len = f >> 1; p = (const char *)(r12 + 0x79); }
    if (len != n || !p) return 0;
    for (i = 0; i < n; i++) if (p[i] != s[i]) return 0;
    return 1;
}

/*
 * Validate an OpusHead (RFC 7845 5.1) from untrusted CodecPrivate.  Returns the
 * header length actually needed (19, or 21+channels for mapping families 1 and
 * 255), or 0 if malformed.  Bounds are checked before every read.
 */
static long opus_head_len(const unsigned char *p, long n)
{
    static const char magic[8] = { 'O','p','u','s','H','e','a','d' };
    long i, need;
    if (!p || n < 19) return 0;
    for (i = 0; i < 8; i++) if (p[i] != (unsigned char)magic[i]) return 0;
    if ((p[8] >> 4) != 0) return 0;            /* major version must be 0 */
    if (p[9] == 0) return 0;                   /* channel count */
    if (p[18] == 0) return p[9] <= 2 ? 19 : 0; /* family 0: mono/stereo only */
    if (p[18] != 1 && p[18] != 255) return 0;  /* the decoder's own limit */
    need = 21 + (long)p[9];
    return n >= need ? need : 0;
}

static long mkv_opus_head(long r12, const unsigned char **out)
{
    const unsigned char *cp = *(const unsigned char **)(r12 + 0x90);
    const unsigned char *ce = *(const unsigned char **)(r12 + 0x98);
    if (!cp || !ce || ce < cp) return 0;
    *out = cp;
    return opus_head_len(cp, ce - cp);
}

/*
 * At the `jne skip` after the A_FLAC compare -- the 6-character CodecID arm,
 * which is where "A_OPUS" lands and is dropped.  Fill the track descriptor at
 * [rsp+0x30] the way the AAC/FLAC arms do and join the shared finalize.
 * Layout (from the ASC/FLAC parsers): +0 track, +8 codec_type, +0xc channels,
 * +0x10 bits (0x20 = float), +0x14 rate, +0x18 is_float, +0x1c channel layout,
 * +0x24 frames per packet, +0x28 flag (1 for compressed codecs).
 */
void *mkv_opus_parse(long r12, long rsp, void *finalize)
{
    const unsigned char *h = (void *)0;
    unsigned char *d = (unsigned char *)(rsp + 0x30);
    int ch;
    long i;

    if (!mkv_codecid_eq(r12, "A_OPUS", 6)) return (void *)0;
    if (!mkv_opus_head(r12, &h)) return (void *)0;   /* malformed: still drop */
    ch = h[9];

    for (i = 8; i < 0x2a; i++) d[i] = 0;
    *(long *)(d + 0x00) = r12;
    *(int  *)(d + 0x08) = MKV_OPUS_TYPE;
    *(int  *)(d + 0x0c) = ch;
    *(int  *)(d + 0x10) = 0x20;
    *(int  *)(d + 0x14) = 48000;                 /* Opus always decodes at 48k */
    d[0x18]             = 1;
    *(int  *)(d + 0x1c) = ch == 1 ? 1 : ch == 2 ? 2 : -1;
    *(int  *)(d + 0x24) = OPUS_FRAME;
    d[0x28]             = 1;
    return finalize;
}

/* getCodecInfo, at `mov eax,[rdi+0x30]` before the codec_type jump table. */
void *mkv_opus_info(long rdi, long rsi, void *cont)
{
    if (*(const int *)(rdi + 0x30) != MKV_OPUS_TYPE) return (void *)0;
    *(unsigned int *)(rsi + 8) = 0x6f707573u;    /* 'opus' */
    return cont;
}

/*
 * Magic cookie, at the non-AAC tail (rbx = out vector<u8>, rsi/rdx = the raw
 * CodecPrivate).  The native decoder wants an ISO-BMFF 'dOps' body (big-endian,
 * no magic), which is what the QuickTime path hands it; Matroska carries an
 * OpusHead (little-endian, "OpusHead" magic).  Same fields, so convert.
 * InputSampleRate is written as 48000 because the decoder checks it against the
 * track rate, which is 48000 for Opus by definition.
 */
typedef void (*vec_assign_t)(long vec, const unsigned char *b,
                             const unsigned char *e, long n);

void *mkv_opus_cookie(long rax, long rbx, long rsi, long rdx,
                      long assign, void *done)
{
    const unsigned char *h = (const unsigned char *)rsi;
    unsigned char dops[11 + 2 + 255];
    long hl, n = 11, i;

    if ((unsigned int)rax != MKV_OPUS_TYPE) return (void *)0;
    if (!h || (unsigned long)rdx < (unsigned long)rsi) return done;
    hl = opus_head_len(h, rdx - rsi);
    if (!hl) return done;                         /* empty cookie: defaults */

    dops[0]  = 0;                                 /* version */
    dops[1]  = h[9];                              /* OutputChannelCount */
    dops[2]  = h[11]; dops[3] = h[10];            /* PreSkip, BE */
    dops[4]  = 0x00; dops[5] = 0x00;              /* InputSampleRate = 48000 */
    dops[6]  = 0xbb; dops[7] = 0x80;
    dops[8]  = h[17]; dops[9] = h[16];            /* OutputGain, BE */
    dops[10] = h[18];                             /* ChannelMappingFamily */
    if (h[18] != 0) {
        dops[11] = h[19];                         /* StreamCount */
        dops[12] = h[20];                         /* CoupledCount */
        for (i = 0; i < h[9]; i++) dops[13 + i] = h[21 + i];
        n = 13 + h[9];
    }
    ((vec_assign_t)assign)(rbx, dops, dops + n, n);
    return done;
}

/*
 * Decoder dispatch, at `cmp eax,3` (the AAC arm already sits on `cmp eax,2`).
 * For Opus: `new` the native decoder and construct it on the packet source at
 * [rsp+0x20], exactly as the QuickTime 'opus' arm does, then join the shared
 * post-construction path with r13 = decoder.
 */
typedef void *(*op_new_t)(unsigned long);
typedef void  (*opus_ctor_t)(void *self, void *src);

void *mkv_opus_ctor(long rax, long rsp, long *r13, long op_new, long size,
                    long ctor, void *cont)
{
    void *src, *obj;
    if ((unsigned int)rax != MKV_OPUS_TYPE) return (void *)0;
    src = *(void **)(rsp + 0x20);
    obj = ((op_new_t)op_new)((unsigned long)size);
    ((opus_ctor_t)ctor)(obj, src);
    *r13 = (long)obj;
    return cont;
}

/*
 * Sample index, at `cmp eax,7; ja <unknown>`.  Opus packets carry a variable
 * number of samples (2.5..120 ms), so a fixed frames-per-packet is wrong for
 * anything but the common 20 ms.  Route Opus to the arm MP3/FLAC use, which
 * reads every packet's bytes; mkv_opus_frames below then counts its samples.
 * The original stores r14 to [rsp+0x30] between here and that arm, so do the
 * same before jumping.
 */
void *mkv_opus_index(long rax, long rbx, long rsp, long r14, void *target)
{
    if (!mkv_variable_type(rbx, (unsigned int)rax)) return (void *)0;
    *(long *)(rsp + 0x30) = r14;
    return target;
}

/*
 * Samples in one Opus packet (RFC 6716 3.1): frame size from the TOC config,
 * frame count from the TOC code (code 3: low 6 bits of the next byte).
 * Returns 0 for an empty or malformed packet.
 */
static int opus_packet_samples(const unsigned char *p, long n)
{
    static const short silk[4] = { 480, 960, 1920, 2880 };
    static const short celt[4] = { 120, 240, 480, 960 };
    int cfg, fs, frames;
    if (!p || n < 1) return 0;
    cfg = p[0] >> 3;
    if (cfg < 12)      fs = silk[cfg & 3];
    else if (cfg < 16) fs = (cfg & 1) ? 960 : 480;
    else               fs = celt[cfg & 3];
    switch (p[0] & 3) {
    case 0:  frames = 1; break;
    case 1:
    case 2:  frames = 2; break;
    default: if (n < 2) return 0; frames = p[1] & 0x3f; break;
    }
    if (frames * fs > 5760) return 0;          /* > 120 ms: invalid */
    return frames * fs;
}

/*
 * At the per-packet sample count after the read (`mov eax,[rbx+0x30]`, where
 * FLAC and MP3 branch to their own frame parsers).  The packet bytes are at
 * [rsp+0x20], its length at [rsp+0x70].  Store the count where those parsers
 * do ([rsp+0xc]), set r14/r13 as the original path would, and join it.
 */
/*
 * Samples in one A_AC3 block: 1536 per syncframe, walking the syncframes by
 * their size (ATSC A/52 Table 5.18, in 16-bit words).  0 if malformed.
 */
static int ac3_packet_samples(const unsigned char *p, long n)
{
    static const unsigned short w48[19] = { 64, 80, 96, 112, 128, 160, 192,
        224, 256, 320, 384, 448, 512, 640, 768, 896, 1024, 1152, 1280 };
    static const unsigned short w44[19] = { 69, 87, 104, 121, 139, 174, 208,
        243, 278, 348, 417, 487, 557, 696, 835, 975, 1114, 1253, 1393 };
    static const unsigned short w32[19] = { 96, 120, 144, 168, 192, 240, 288,
        336, 384, 480, 576, 672, 768, 960, 1152, 1344, 1536, 1728, 1920 };
    long i = 0, sz;
    int frames = 0, fscod, code;
    if (!p) return 0;
    while (n - i >= 5 && frames < 64) {
        if (p[i] != 0x0b || p[i + 1] != 0x77) break;
        fscod = p[i + 4] >> 6; code = p[i + 4] & 0x3f;
        if (fscod == 3 || code > 37) break;
        sz = 2L * (fscod == 0 ? w48[code >> 1]
                 : fscod == 1 ? w44[code >> 1] + (code & 1) : w32[code >> 1]);
        frames++;
        if (sz > n - i) break;            /* truncated last frame: count it */
        i += sz;
    }
    return frames * 1536;
}

/* Samples in one MPEG audio frame from its header; 0 if not a header. */
static int mpa_packet_samples(const unsigned char *p, long n)
{
    int ver, layer;
    if (!p || n < 4 || p[0] != 0xff || (p[1] & 0xe0) != 0xe0) return 0;
    ver = (p[1] >> 3) & 3;                /* 3 = MPEG-1, 2 = 2, 0 = 2.5 */
    layer = (p[1] >> 1) & 3;              /* 3 = I, 2 = II, 1 = III */
    if (ver == 1 || layer == 0) return 0;
    if (layer == 3) return 384;
    if (layer == 2 || ver == 3) return 1152;
    return 576;                           /* Layer III, MPEG-2/2.5 */
}

void *mkv_opus_frames(long rbx, long rsp, long *r13, long *r14, void *cont)
{
    unsigned int type = *(const unsigned int *)(rbx + 0x30);
    const unsigned char *pk = *(const unsigned char **)(rsp + 0x20);
    long len = *(const long *)(rsp + 0x70);
    long key = *(const long *)(rsp + 0x30);
    int n;
    if (type == 2) {
        /* MP3: take over the stock count only when there is a CodecDelay
           shift to fix up (a negative first key), else leave it alone. */
        if (key >= 0 || *(const int *)(rbx + 0x4c) != 0) return (void *)0;
        n = mpa_packet_samples(pk, len);
        if (!n) return (void *)0;
    } else {
        if (!mkv_variable_type(rbx, type)) return (void *)0;
        n = type == 8 ? opus_packet_samples(pk, len)
                      : ac3_packet_samples(pk, len);
    }
    /* FFmpeg-backed codecs (AC-3, MP3) mishandle a negative first key (the
       0.5 s seek pre-roll then swallows the clip start): key the first packet
       at 0 and drop the delay from its length, so every later packet keeps
       its exact CodecDelay-corrected place.  Opus keeps the negative key. */
    if (type != 8 && key < 0) {
        n += (int)key;
        if (n < 1) n = 1;
        key = 0;
        *(long *)(rsp + 0x30) = 0;
    }
    *(int *)(rsp + 0x0c) = n;
    *r14 = key;
    *r13 = rsp + 0x40;
    return cont;
}

/*
 * Display name, at `mov eax,[r15+r13+8]` before the codec_type switch that
 * fills the track's codec-name std::string at [rbx+0x38] ("AAC", "FLAC", ...;
 * type 8 has no arm and the UI shows "DUMMY").  Mirror what the arms do: the
 * binary's assign at `assign` is the LONG-mode (heap) path only, so call it
 * only when the destination is already long; otherwise write the libc++
 * short form in place (size<<1 in byte 0, chars from byte 1, NUL).
 */
typedef void (*str_assign_t)(long str, const char *s, long n);

void *mkv_opus_name(long r15, long r13, long rbx, long assign, void *cont)
{
    static const char name[] = { 'O', 'p', 'u', 's', 0 };
    unsigned char *str = (unsigned char *)(rbx + 0x38);
    int i;
    if (*(const int *)(r15 + r13 + 8) != MKV_OPUS_TYPE) return (void *)0;
    if (str[0] & 1) {
        ((str_assign_t)assign)((long)str, name, 4);
    } else {
        str[0] = 4 << 1;
        for (i = 0; i < 5; i++) str[1 + i] = (unsigned char)name[i];
    }
    return cont;
}

/*
 * Codec delay.  Matroska block timestamps include the encoder's priming
 * samples, and the track's CodecDelay element (ns) says how much to subtract
 * (Opus: == PreSkip; AC-3 and MP3 encoders write it too).  Resolve parses
 * CodecDelay into the track (+0xd8) but never applies it, so these tracks land
 * that much late: Opus 6.5 ms, AC-3 5.3 ms, MP3 ~23 ms with ffmpeg/libopus.
 * (AAC is already compensated elsewhere and is left alone.)
 * Placed right after each block's start position (in samples, r14) is
 * computed: shift it back by CodecDelay.  The index keys are signed, so the
 * first packet simply starts before 0 and sample 0 falls inside it -- what an
 * MP4 edit list does.  Only for variable-frame tracks (per-packet index):
 * Opus, MP3, and AC-3 once mkv_ac3_format has switched it.  rbx = the MKV
 * track source; [rbx+0x28] = track, [rbx+0x3c] = sample rate.
 */
void mkv_opus_delay(long rbx, long *r14)
{
    unsigned int type = *(const unsigned int *)(rbx + 0x30);
    unsigned long ns, sr;
    long track, d = 0;
    const unsigned char *h = (void *)0;

    if (type != 2 && !mkv_variable_type(rbx, type)) return;
    if (*(const int *)(rbx + 0x4c) != 0) return;      /* fixed mode: leave */
    track = *(const long *)(rbx + 0x28);
    if (!track) return;
    ns = *(const unsigned long *)(track + 0xd8);
    sr = *(const unsigned int *)(rbx + 0x3c);
    if (ns && ns < 10000000000UL && sr && sr <= 768000)
        d = (long)((ns * sr + 500000000UL) / 1000000000UL);
    else if (type == 8 && mkv_opus_head(track, &h))
        d = (long)(h[10] | (h[11] << 8));             /* Opus PreSkip */
    *r14 -= d;
    /* The FFmpeg-backed path (MP3, AC-3) mis-handles a negative first key:
       its 0.5 s seek pre-roll then swallows the start of the clip.  That is
       undone per packet in mkv_opus_frames (first packet keyed at 0, made
       shorter by the delay).  Resolve's native Opus decoder handles the
       negative key (an edit list, in effect) and keeps it. */
}

/* --- MKV: AC-3 sample format (A_AC3) ----------------------------------- */
/*
 * Stock Resolve 21.2.1 decodes A_AC3 in Matroska to noise.  Every other
 * compressed MKV codec's header parser (ASC/AAC, MP3, FLAC) marks the track
 * descriptor as 32-bit float (+0x10 = 0x20, +0x18 is_float = 1), which is what
 * the FFmpeg decoder behind IOAudioFFMPEGCodec delivers.  The AC-3 parser
 * fills channels/bits/rate/frames but never sets is_float, so the float
 * samples are consumed as integers.  Placed at the shared finalize, which the
 * AC-3 arm falls into right after its parser: for codec_type 3 only, mark the
 * descriptor float32 like the others.  Returns nothing; the finalize runs.
 */
#define MKV_AC3_TYPE 3

void mkv_ac3_format(long rsp)
{
    unsigned char *d = (unsigned char *)(rsp + 0x30);
    if (*(const int *)(d + 0x08) != MKV_AC3_TYPE) return;
    *(int *)(d + 0x10) = 0x20;
    d[0x18] = 1;
    /* Variable-frame mode (frames-per-packet 0), like MP3/FLAC/Opus.  In the
       fixed mode the start-of-file pre-roll lands before packet 0 and the
       first 0.5 s of audio is thrown away.  mkv_opus_index/_frames route
       type 3 through the per-packet index when this field is 0. */
    *(int *)(d + 0x24) = 0;
}

/* --- MP4/MOV: AC-3 sample format -------------------------------------- */
/*
 * The QuickTime sample-entry parser gives '.mp3' (and AAC) tracks 32-bit float
 * output -- bits [trk+0x230] = 32, float flag bit 0 of [trk+0x21c] -- because
 * the FFmpeg decoders behind them deliver float.  Resolve 21.2's 'ac-3' arm
 * sets neither, so AC-3 in MP4/MOV opens as 16-bit integer and
 * IOAudioFFMPEGCodec refuses every FLTP frame ("Failed to decode the audio
 * samples").  Placed inside that arm (it runs for 'ac-3' only): do what the
 * '.mp3' arm does.  Doing it on the track, not just on the decoder's format
 * request, keeps the reader's buffers sized for the same 4-byte samples.
 */
void qt_ac3_track(long rbx)
{
    unsigned int *flags = (unsigned int *)(rbx + 0x21c);
    *(unsigned int *)(rbx + 0x230) = 0x20;
    *flags = (*flags & ~3u) | 1u;
}

/* --- QuickTime: MPEG-1/2 Layer I/II ('.mp1', '.mp2') -------------------- */
/*
 * The sample-entry fourcc switch has no '.mp2'/'.mp1' case, so such tracks fall
 * into the default arm and are read as raw Linear PCM (noise / decode errors).
 * Rename them to '.mp3' at the top of the switch: the '.mp3' arm and the
 * FFmpeg MP3 decoder it leads to handle every MPEG audio layer (the frame
 * header selects the layer), as MP2-in-MP4 ('mp4a' 0x6B) already shows.
 */
void qt_mpa_fourcc(long *rax)
{
    unsigned int f = (unsigned int)*rax;
    if (f == 0x2e6d7032u || f == 0x2e6d7031u)   /* '.mp2', '.mp1' */
        *rax = 0x2e6d7033;                       /* '.mp3' */
}

/* --- MKV: MPEG-1/2 Layer I/II audio (A_MPEG/L2, A_MPEG/L1) -------------- */
/*
 * The CodecID parser knows "A_MPEG/L3" only; L2/L1 fail its compare and the
 * track is dropped.  At that compare's `jne drop`, send them to the MP3 arm
 * (codec_type 2): its frame probe and the FFmpeg MP3 decoder read every MPEG
 * audio layer from the frame header.
 */
void *mkv_mpa_undrop(long r12, void *mp3_arm)
{
    if (mkv_codecid_eq(r12, "A_MPEG/L2", 9) || mkv_codecid_eq(r12, "A_MPEG/L1", 9))
        return mp3_arm;
    return (void *)0;
}

/* --- MKV: MPEG-2 video (V_MPEG2) ---------------------------------------- */
/*
 * The video CodecID -> decoder-key mapper has no V_MPEG2 case and returns
 * NULL ("unsupported"), though the codec registry has MPEG-2 under 'm2v1'
 * (MPEG-2 in MOV).  At its fallback string compares (rsi = track), answer "m2v1" and
 * leave through the function's epilogue.
 */
void *mkv_mpeg2_video(long rsi, long *rax, long key, void *ret)
{
    if (!mkv_codecid_eq(rsi, "V_MPEG2", 7)) return (void *)0;
    *rax = key;
    return ret;
}

/*
 * The codec registry is searched by (container type, fourcc), and MPEG-2
 * ('m2v1') is registered for the QuickTime type (0x2000) only, not for the
 * Matroska reader's (0x200e): even with V_MPEG2 mapped, every lookup fails
 * and the track is dropped (error 9).  At the Matroska video decoder's three
 * lookups, search MPEG-2 under the QuickTime type; its FFmpeg MPEG-2 decoder
 * takes the elementary stream as MKV stores it.
 */
#define QT_REGISTRY_TYPE 0x2000

void mkv_mpeg2_regtype(long fourcc, long *rsi, long key)
{
    if (fourcc == key) *rsi = QT_REGISTRY_TYPE;
}

/* The same, where the fourcc pointer is spilled at [rsp+0x10]. */
void mkv_mpeg2_regtype_sp(long rsp, long *rsi, long key)
{
    mkv_mpeg2_regtype(*(const long *)(rsp + 0x10), rsi, key);
}

/* Clip Attributes: al is the "Enable Deinterlacing" checkbox's visible flag;
 * Resolve 21 clears it for the whole project. Always show it. */
void deint_checkbox_show(long *rax)
{
    *rax = (*rax & ~0xffL) | 1;
}

/* Dialog open: al is the project-wide "Resolve deinterlaces" mode, stored as the
 * flag that skips loading the clip's value into the checkbox; with it set, OK
 * only writes a toggled box. Clear it: the box loads, and visibility (!al) is 1. */
void deint_checkbox_load(long *rax)
{
    *rax &= ~0xffL;
}

/* Clip's effective Enable Deinterlacing: in this mode Resolve returns "field
 * type is interlaced" and ignores the clip's flag. al = 0 -> use the flag. */
void deint_use_clip_flag(long *rax)
{
    *rax &= ~0xffL;
}

/* --- H.266/VVC, LCEVC and MPEG-H 3D Audio in MP4 (--dtv) ----------------- */
/*
 * Resolve has no notion of these codecs, but its FFmpeg-backed decoders take any
 * codec their fourcc -> AVCodecID maps list.  The functions below add the rows
 * and registrations; librlp_dtv.so (src/dtvdec) does the decoding.
 */
#define FCC_VVC1 0x76766331u
#define FCC_MHM1 0x6d686d31u
struct fcc_row { unsigned int fourcc, codec_id; };
#define DTV_LIB "$ORIGIN/../libs/dtv/lib/librlp_dtv.so"
typedef void (*fcc_insert_t)(void *map, const void *table, long count);

/* The FFmpeg video map, once at startup: load the library and, only if it took
 * over the avcodec_* calls, rebuild the map with 'vvc1'. */
__attribute__((force_align_arg_pointer))
void dtv_video_map(void *map, const struct fcc_row *table, long count,
                   void *insert, void **dlopen_slot, void **dlsym_slot)
{
    struct fcc_row rows[160];
    long i;
    void *h = ((void *(*)(const char *, int))*dlopen_slot)
              (DTV_LIB, 2 /* RTLD_NOW */);
    int (*init)(void) = h ? ((int (*(*)(void *, const char *))(void))*dlsym_slot)
                            (h, "rlp_dtv_init") : 0;
    if (!init || !init() || count >= 160) return;
    for (i = 0; i < count; i++) rows[i] = table[i];
    rows[count].fourcc = FCC_VVC1;
    rows[count].codec_id = 196;                        /* AV_CODEC_ID_VVC */
    ((fcc_insert_t)insert)(map, rows, count + 1);
}

/* The FFmpeg audio map: build5's rows plus MPEG-H (AV_CODEC_ID_MPEGH_3D_AUDIO). */
__attribute__((force_align_arg_pointer))
void dtv_audio_map(void *map, void *insert)
{
    static const struct fcc_row rows[] = {
        { 0x616c6163u, 0x15010u }, { 0x666c6163u, 0x1500cu },
        { 0x2e6d7033u, 0x15001u }, { 0x61632d33u, 0x15003u },
        { 0x61616320u, 0x15002u }, { FCC_MHM1, 86107 },
    };
    ((fcc_insert_t)insert)(map, rows, sizeof(rows) / sizeof(rows[0]));
}

/* The decoder registry: 'vvc1' -> the FFmpeg decoder's factory. */
__attribute__((force_align_arg_pointer))
void dtv_factory(void *reg, void *factory, void *add)
{
    ((void (*)(void *, unsigned, void *, unsigned))add)(reg, FCC_VVC1, factory, 0x10);
}

/* The codec descriptions: what 'vp09' in MP4 gets just before this site. */
__attribute__((force_align_arg_pointer))
void dtv_describe(void *reg, void *op_new, long size, void *str_ctor,
                  void *info_ctor, void *add, void *str_dtor)
{
    long key[16], name[16];                            /* BtString: 0x38 bytes */
    void *info = ((void *(*)(long))op_new)(size);
    ((void (*)(void *, const char *))str_ctor)(key, "vvc1");
    ((void (*)(void *, const char *))str_ctor)(name, "H.266");
    ((void (*)(void *, void *, void *, unsigned, unsigned, unsigned,
               long, long, long, long, long))info_ctor)
        (info, key, name, 0x2000, FCC_VVC1, 0x10, 0xd, 2, 1, 0, 0);
    ((void (*)(void *, void *))add)(reg, info);
    ((void (*)(void *))str_dtor)(name);
    ((void (*)(void *))str_dtor)(key);
}

/* "Is this a video codec we read from MP4?" -- answer yes for 'vvc1'. */
void *dtv_accept(long fourcc, long *rax, void *ret)
{
    if ((unsigned int)fourcc != FCC_VVC1) return (void *)0;
    *rax = 1;
    return ret;
}

/* Audio sample entry: float samples like '.mp3' (qt_ac3_track), and stereo --
 * MPEG-H leaves the entry's channel count at 0; dtv_audio_channels finds it. */
void *dtv_audio_entry(long rbx, long rax, long *rdx, void *join)
{
    unsigned int f = (unsigned int)rax;
    if (f != FCC_MHM1) return (void *)0;
    *(unsigned int *)(rbx + 0x218) = f;
    *(unsigned int *)(rbx + 0x22c) = 2;
    *(unsigned int *)(rbx + 0x224) = 1024;      /* samples per packet; 1 = PCM */
    qt_ac3_track(rbx);
    *rdx = f;
    return join;
}

/* Asked for the channel count of audio track `index`: MPEG-H has it only in the
 * stream, so read the first packet with Resolve's own reader (`ctor`). */
__attribute__((force_align_arg_pointer))
void dtv_audio_channels(char *entry, void *movie, long index,
                        void (*ctor)(void *, void *, int),
                        void **dlopen_slot, void **dlsym_slot)
{
    void *h, *src[32] = { 0 };
    int n, (*fn)(void *);
    if (*(unsigned int *)(entry + 0x218) != FCC_MHM1 ||
        *(unsigned int *)(entry + 0x22c) != 2) return;      /* found before */
    *(unsigned int *)(entry + 0x22c) = 3;                   /* `ctor` asks too */
    ctor(src, movie, (int)index);
    h = ((void *(*)(const char *, int))*dlopen_slot)(DTV_LIB, 2);
    fn = h ? ((void *(*)(void *, const char *))*dlsym_slot)(h, "rlp_dtv_channels") : 0;
    n = fn ? fn(src) : 2;
    *(unsigned int *)(entry + 0x22c) = n;
    /* Resolve's format enum (5.1, 5.1.4, 7.1.4): unset, each channel becomes a mono track. */
    if (n == 6 || n == 10 || n == 12)
        *(unsigned int *)(entry + 0x23c) = n == 6 ? 3 : n == 10 ? 0xc : 0xe;
    (*(void (***)(void *))src)[0](src);
}

/* About to send audio packet `index` (loop variable at rsp+0x68) of the reader at
 * this+8 to the codec at this+0x78. */
__attribute__((force_align_arg_pointer))
void dtv_audio_packet(char *self, char *rsp, void **dlopen_slot, void **dlsym_slot)
{
    void *h, (*fn)(void *, void *, long);
    if (*(unsigned int *)(self + 0x30) != FCC_MHM1) return;
    h = ((void *(*)(const char *, int))*dlopen_slot)(DTV_LIB, 2);
    fn = h ? ((void *(*)(void *, const char *))*dlsym_slot)(h, "rlp_dtv_audio") : 0;
    if (fn) fn(*(void **)(self + 0x78), *(void **)(self + 8), *(long *)(rsp + 0x68));
}

/* MP4 stts: Resolve adds count * delta (at rsp+8) to the start of the next run
 * in 32 bits, so past 2^32 ticks every frame is off the grid: Media Offline.
 * Add the half it drops. */
void stts_run_start(unsigned long *start, unsigned int count, const char *rsp)
{
    unsigned long n = (unsigned long)count * *(const unsigned int *)(rsp + 8);
    *start += n >> 32 << 32;
}

/* MP4 opened: is this codec in the set of those with inter-coded pictures? */
void *dtv_inter(char *reader, void *yes)
{
    return *(unsigned int *)(reader + 0x29c) == FCC_VVC1 ? yes : (void *)0;
}

/* MP4 opened: let librlp_dtv find the clip's real format (rlp_dtv_config). */
__attribute__((force_align_arg_pointer))
void dtv_config(void *reader, void *read_sample, void *set_config, void *pool,
                void *pool_free, void **dlopen_slot, void **dlsym_slot, char *file)
{
    void *h, (*fn)(void *, void *, void *, void *, void *);
    char *entry = *(char **)((char *)reader + 0x18);
    if (!entry || *(unsigned int *)(entry + 8) != FCC_VVC1) return;
    h = ((void *(*)(const char *, int))*dlopen_slot)(DTV_LIB, 2);
    fn = h ? ((void *(*)(void *, const char *))*dlsym_slot)(h, "rlp_dtv_config") : 0;
    if (!fn) return;
    fn(reader, read_sample, set_config, pool, pool_free);
    /* `file` copied the sample entry's size before this; frame buffers use it. */
    *(int *)(file + 0x270) = *(short *)(entry + 0x210);
    *(int *)(file + 0x274) = *(short *)(entry + 0x212);
}

/* Clip format from the codec configuration: what 'vpcC' gets just after this
 * site, from the values rlp_dtv_config left at the end of the box. */
__attribute__((force_align_arg_pointer))
void dtv_info(void *clip, const unsigned char **config, long tag,
              void *info_ctor, void *apply, void *info_dtor)
{
    long info[32];
    char *i = (char *)info;
    const unsigned char *t = config[1] - 24;
    if ((unsigned int)tag != 0x76766343u || t <= config[0] ||
        *(const long *)t != 0x0031767464504c52L /* "RLPdtv1" */) return;
    ((void (*)(void *))info_ctor)(i);
    *(unsigned short *)(i + 0x10) = *(const unsigned short *)(t + 8);
    *(unsigned short *)(i + 0x12) = *(const unsigned short *)(t + 10);
    i[0x48] = t[12];
    *(unsigned short *)(i + 0x50) = *(const unsigned short *)(t + 14);
    i[0x6c] = t[16]; i[0x6d] = t[17]; i[0x6e] = t[18];
    ((void (*)(void *, void *))apply)(clip, i);
    ((void (*)(void *))info_dtor)(i);
}

/* --- SVG (--svg) ---------------------------------------------------------- */
/*
 * Resolve reads WebP stills with alpha, so .svg is one more extension of that
 * format, and the reader gets a lossless WebP drawn from the SVG.
 */
#define SVG_SIZE 3840                                  /* longest side, pixels */
#define SVG_STR_(x) #x
#define SVG_STR(x) SVG_STR_(x)

/* The extension table was just loaded into `map` from these rows: add "svg", with
 * the format of "webp". */
struct ext_row { const unsigned int *ext; long len; unsigned int format; };

__attribute__((force_align_arg_pointer))
void svg_format(void *map, const struct ext_row *rows, long count, void *insert)
{
    static const unsigned int svg[] = { 's', 'v', 'g' };
    struct ext_row row = { svg, 3, 0 };
    const unsigned int *e;
    long i;
    for (i = 0; i < count && !row.format; i++) {
        e = rows[i].ext;
        if (rows[i].len == 4 && e[0] == 'w' && e[1] == 'e' && e[2] == 'b' && e[3] == 'p')
            row.format = rows[i].format;
    }
    if (row.format) ((void (*)(void *, void *, void *))insert)(map, &row, &row);
}

/* "Is this a media file?": `name` is a libc++ std::string. */
void svg_media(const unsigned char **name)
{
    static const unsigned char webp[24] = { 5 << 1, '.', 'w', 'e', 'b', 'p' };
    const unsigned char *f = *name;
    long n = *f & 1 ? *(const long *)(f + 8) : *f >> 1;
    const char *s = *f & 1 ? *(const char **)(f + 16) : (const char *)f + 1;
    if (n >= 4 && s[n - 4] == '.' && (s[n - 3] | 32) == 's' &&
        (s[n - 2] | 32) == 'v' && (s[n - 1] | 32) == 'g') *name = webp;
}

typedef void *(*dlsym_t)(void *, const char *);
#define FN(ret, name, ...) ((ret (*)(__VA_ARGS__))sym(0 /* RTLD_DEFAULT */, name))

/* Draw with librsvg's rsvg-convert, as a PNG, into the QImage at `img`.  A child
 * process: the system's librsvg needs a newer GLib than the one Resolve loads. */
static void svg_rsvg(dlsym_t sym, const void *svg, long size, void *img)
{
    char *argv[] = { "env", "-u", "LD_LIBRARY_PATH", "-u", "LD_PRELOAD",
                     "rsvg-convert", "-a", "-w", SVG_STR(SVG_SIZE), "-h",
                     SVG_STR(SVG_SIZE), 0 };
    long act[32];                                  /* posix_spawn_file_actions_t */
    int pid = 0, st, in = FN(int, "memfd_create", const char *, unsigned)("svg", 1),
        out = FN(int, "memfd_create", const char *, unsigned)("png", 1);
    long n;
    void *png;
    if (in >= 0 && out >= 0 &&
        FN(long, "write", int, const void *, long)(in, svg, size) == size) {
        FN(long, "lseek", int, long, int)(in, 0, 0);
        FN(int, "posix_spawn_file_actions_init", void *)(act);
        FN(int, "posix_spawn_file_actions_adddup2", void *, int, int)(act, in, 0);
        FN(int, "posix_spawn_file_actions_adddup2", void *, int, int)(act, out, 1);
        if (!FN(int, "posix_spawnp", int *, const char *, void *, void *, char **,
                char **)(&pid, "env", act, 0, argv, *(char ***)sym(0, "environ")))
            while (FN(int, "waitpid", int, int *, int)(pid, &st, 0) < 0 &&
                   *FN(int *, "__errno_location", void)() == 4 /* EINTR */) ;
        FN(int, "posix_spawn_file_actions_destroy", void *)(act);
        n = FN(long, "lseek", int, long, int)(out, 0, 2);
        png = n > 0 ? FN(void *, "mmap", void *, long, int, int, int, long)
                        (0, n, 1, 2, out, 0) : (void *)-1;
        if (png != (void *)-1) {
            FN(void, "_ZN6QImageD1Ev", void *)(img);
            FN(void, "_ZN6QImage8fromDataEPKhiPKc", void *, void *, int, const char *)
                (img, png, n, "PNG");
            FN(int, "munmap", void *, long)(png, n);
        }
    }
    if (in >= 0) FN(int, "close", int)(in);
    if (out >= 0) FN(int, "close", int)(out);
}

/* No rsvg-convert: Resolve's own Qt, which only knows SVG Tiny (no clip paths,
 * masks or filters). */
static void svg_qt(dlsym_t sym, const void *svg, long size, void *img)
{
    int *bytes[1];                                     /* QByteArray: refcount first */
    long r[8], painter[4], w, h, m;
    FN(void, "_ZN10QByteArrayC1EPKci", void *, const void *, int)(bytes, svg, size);
    FN(void, "_ZN12QSvgRendererC1ERK10QByteArrayP7QObject", void *, void *, void *)
        (r, bytes, 0);
    m = FN(long, "_ZNK12QSvgRenderer11defaultSizeEv", void *)(r);
    w = (int)m; h = m >> 32;
    if (FN(char, "_ZNK12QSvgRenderer7isValidEv", void *)(r) && w > 0 && h > 0) {
        m = w > h ? w : h;
        w = w * SVG_SIZE / m; h = h * SVG_SIZE / m;
        FN(void, "_ZN6QImageD1Ev", void *)(img);
        FN(void, "_ZN6QImageC1EiiNS_6FormatE", void *, int, int, int)
            (img, w ? w : 1, h ? h : 1, 5 /* Format_ARGB32 */);
        FN(void, "_ZN6QImage4fillEj", void *, unsigned)(img, 0);
        FN(void, "_ZN8QPainterC1EP12QPaintDevice", void *, void *)(painter, img);
        FN(void, "_ZN12QSvgRenderer6renderEP8QPainter", void *, void *)(r, painter);
        FN(void, "_ZN8QPainterD1Ev", void *)(painter);
    }
    FN(void, "_ZN12QSvgRendererD1Ev", void *)(r);
    if (!--*bytes[0])
        FN(void, "_ZN10QArrayData10deallocateEPS_mm", void *, long, long)(bytes[0], 1, 8);
}

/* QImage -> lossless WebP in `out` (WebPMemoryWriter: data, size).  The advanced API
 * for its level 0: the simple call takes 3 s on a detailed drawing, this 0.2 s. */
static void svg_webp(dlsym_t sym, void *img, long *out)
{
    long config[32], pic[64];                      /* WebPConfig 116, WebPPicture 256 bytes */
    int stride = FN(int, "_ZNK6QImage12bytesPerLineEv", void *)(img);
    /* its float argument, unset here, is the quality the preset replaces */
    FN(int, "WebPConfigInitInternal", void *, int, int)(config, 0, 0x0200);
    FN(int, "WebPConfigLosslessPreset", void *, int)(config, 0);
    FN(int, "WebPPictureInitInternal", void *, int)(pic, 0x0200);
    ((int *)pic)[0] = 1;                                                /* use_argb */
    ((int *)pic)[2] = FN(int, "_ZNK6QImage5widthEv", void *)(img);
    ((int *)pic)[3] = FN(int, "_ZNK6QImage6heightEv", void *)(img);
    pic[12] = (long)sym(0, "WebPMemoryWrite");
    pic[13] = (long)out;                                          /* writer, custom_ptr */
    FN(void, "WebPMemoryWriterInit", void *)(out);
    if (!FN(int, "WebPPictureImportBGRA", void *, const void *, int)
            (pic, FN(void *, "_ZNK6QImage9constBitsEv", void *)(img), stride) ||
        !FN(int, "WebPEncode", void *, void *)(config, pic))
        out[1] = 0;
    FN(void, "WebPPictureFree", void *)(pic);
}

/* The WebP reader is about to parse the {pointer, size} at `data`; the vector that
 * owns the file is just before it.  Not RIFF: put a drawing of the SVG there. */
__attribute__((force_align_arg_pointer))
void svg_draw(long *data, void *(**op_new)(long), void **dlsym_slot,
              void (**op_delete)(void *, long))
{
    dlsym_t sym = (dlsym_t)*dlsym_slot;
    long *v = data - 3;                                /* v[0..2] vector, v[3..4] data */
    const unsigned char *s = (const unsigned char *)v[3];
    unsigned char *p;
    long webp[4] = { 0 }, img[8], i, n;
    if (v[4] < 5 || (s[0] == 'R' && s[1] == 'I' && s[2] == 'F' && s[3] == 'F')) return;
    FN(void, "_ZN6QImageC1Ev", void *)(img);
    svg_rsvg(sym, s, v[4], img);
    if (FN(char, "_ZNK6QImage6isNullEv", void *)(img)) svg_qt(sym, s, v[4], img);
    if (!FN(char, "_ZNK6QImage6isNullEv", void *)(img)) svg_webp(sym, img, webp);
    n = webp[1];
    if (n) {
        p = (*op_new)(n);
        for (i = 0; i < n; i++) p[i] = ((unsigned char *)webp[0])[i];
        (*op_delete)((void *)v[0], v[2] - v[0]);
        v[0] = v[3] = (long)p;
        v[1] = v[2] = (long)p + n;
        v[4] = n;
    }
    if (webp[0]) FN(void, "WebPFree", void *)((void *)webp[0]);
    FN(void, "_ZN6QImageD1Ev", void *)(img);
}
