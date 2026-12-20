#include "webm_container.h"

#include "opus_encoder.h"

#include <cstring>
#include <string>

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/error.h>
}

const uint8_t WebMContainer::s_UUID[] = { 0x8f, 0x1e, 0x5b, 0x2a, 0x4c, 0x73, 0x4d, 0x0e,
                                          0x9a, 0x61, 0x2d, 0xc4, 0x7b, 0x85, 0x30, 0x19 };
const char WebMContainer::s_UUIDHex[] = "8f1e5b2a4c734d0e9a612dc47b853019";

#define LOG_ERR(...) g_Log(logLevelError, "WebM Plugin :: " __VA_ARGS__)

namespace {

class WebMTrack : public IPluginTrackBase, public IPluginTrackWriter
{
public:
    WebMTrack(WebMContainer* p_pContainer, size_t p_Stream)
        : IPluginTrackBase(p_pContainer), m_Stream(p_Stream)
    {
    }

    virtual StatusCode DoWrite(HostBufferRef* p_pBuf) override
    {
        return static_cast<WebMContainer*>(m_pContainer)->Write(m_Stream, p_pBuf);
    }

private:
    size_t m_Stream;
};

} // namespace

StatusCode WebMContainer::s_Register(HostListRef* p_pList)
{
    HostPropertyCollectionRef info;
    if (!info.IsValid())
        return errAlloc;
    info.SetProperty(pIOPropUUID, propTypeUInt8, s_UUID, 16);
    const char* pName = "WebM";
    info.SetProperty(pIOPropName, propTypeString, pName, strlen(pName));
    const uint32_t mediaType = mediaAudio | mediaVideo;
    info.SetProperty(pIOPropMediaType, propTypeUInt32, &mediaType, 1);
    info.SetProperty(pIOPropContainerExt, propTypeString, "webm", 4);
    return p_pList->Append(&info) ? errNone : errFail;
}

WebMContainer::~WebMContainer()
{
    DoClose();
}

StatusCode WebMContainer::Fail(const char* p_pWhat, int p_AvErr)
{
    char err[AV_ERROR_MAX_STRING_SIZE] = { 0 };
    av_strerror(p_AvErr, err, sizeof(err));
    LOG_ERR("%s: %s", p_pWhat, err);
    m_Failed = true;
    return errFail;
}

StatusCode WebMContainer::DoInit(HostPropertyCollectionRef*)
{
    return errNone;
}

bool WebMContainer::EnsureContext()
{
    if (m_pCtx)
        return true;
    const int err = avformat_alloc_output_context2(&m_pCtx, nullptr, "webm", nullptr);
    if (err < 0 || !m_pCtx)
    {
        Fail("cannot create the WebM muxer", err);
        return false;
    }
    return true;
}

StatusCode WebMContainer::DoOpen(HostPropertyCollectionRef* p_pProps)
{
    std::string path;
    if (!p_pProps->GetString(pIOPropPath, path) || path.empty())
        return errNoParam;

    // Resolve adds the tracks before it opens the container.
    if (!EnsureContext())
        return errFail;
    const int err = avio_open(&m_pCtx->pb, path.c_str(), AVIO_FLAG_WRITE);
    if (err < 0)
        return Fail(path.c_str(), err);
    return errNone;
}

StatusCode WebMContainer::DoAddTrack(HostPropertyCollectionRef* p_pProps, HostPropertyCollectionRef* p_pCodecProps,
                                     IPluginTrackBase** p_pTrack)
{
    if (m_HeaderWritten)
        return errInvalidOperation;
    if (!EnsureContext())
        return errFail;

    uint32_t mediaType = 0;
    p_pProps->GetUINT32(pIOPropMediaType, mediaType);
    AVStream* st = avformat_new_stream(m_pCtx, nullptr);
    if (!st)
        return errAlloc;
    AVCodecParameters* par = st->codecpar;

    if (mediaType == mediaVideo)
    {
        HostCodecConfigCommon cfg;
        cfg.Load(p_pProps);
        if (!cfg.GetFrameRateNum() || !cfg.GetFrameRateDen())
            return errNoParam;
        par->codec_type = AVMEDIA_TYPE_VIDEO;
        par->codec_id = AV_CODEC_ID_VP9;
        par->width = cfg.GetWidth();
        par->height = cfg.GetHeight();
        par->format = 0; // AV_PIX_FMT_YUV420P
        par->color_range = cfg.IsFullRange() ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
        par->color_primaries = AVCOL_PRI_BT709;
        par->color_trc = AVCOL_TRC_BT709;
        par->color_space = AVCOL_SPC_BT709;
        double sar = 1.0;
        if (p_pProps->GetDouble(pIOPropPAR, sar) && sar > 0 && sar != 1.0)
            par->sample_aspect_ratio = av_d2q(sar, 10000);
        // the VP9 encoder's pts are frame numbers
        st->time_base = AVRational{ int(cfg.GetFrameRateDen()), int(cfg.GetFrameRateNum()) };
        st->avg_frame_rate = AVRational{ int(cfg.GetFrameRateNum()), int(cfg.GetFrameRateDen()) };
    }
    else if (mediaType == mediaAudio)
    {
        uint32_t rate = 0, channels = 0;
        p_pProps->GetUINT32(pIOPropSamplingRate, rate);
        p_pProps->GetUINT32(pIOPropNumChannels, channels);
        if (!rate || !channels)
            return errNoParam;

        uint32_t fourcc = 0;
        if (p_pCodecProps->GetUINT32(pIOPropFourCC, fourcc) && fourcc != 'Opus')
        {
            LOG_ERR("only the plugin's Opus encoder can write audio into WebM");
            return errUnsupported;
        }
        // Resolve adds tracks before it opens their codecs, so the OpusHead is built here
        // with the same pre-skip the Opus encoder will report.
        if (channels > 2)
            return errUnsupported;
        const int preSkip = OpusAudioEncoder::s_PreSkip();
        if (preSkip < 0)
            return errFail;
        const uint8_t head[19] = { 'O', 'p', 'u', 's', 'H', 'e', 'a', 'd', 1, uint8_t(channels),
                                   uint8_t(preSkip & 0xff), uint8_t(preSkip >> 8),
                                   0x80, 0xbb, 0, 0, 0, 0, 0 };
        par->codec_type = AVMEDIA_TYPE_AUDIO;
        par->codec_id = AV_CODEC_ID_OPUS;
        par->sample_rate = 48000;
        av_channel_layout_default(&par->ch_layout, int(channels));
        par->extradata = static_cast<uint8_t*>(av_mallocz(sizeof(head) + AV_INPUT_BUFFER_PADDING_SIZE));
        if (!par->extradata)
            return errAlloc;
        memcpy(par->extradata, head, sizeof(head));
        par->extradata_size = sizeof(head);
        par->initial_padding = preSkip;
        st->time_base = AVRational{ 1, 48000 };
    }
    else
    {
        return errInvalidParam;
    }

    m_Streams.push_back(st);
    WebMTrack* pTrack = new WebMTrack(this, m_Streams.size() - 1);
    pTrack->Retain(); // one reference for Resolve, one kept until DoClose
    m_Tracks.push_back(pTrack);
    *p_pTrack = pTrack;
    return errNone;
}

bool WebMContainer::WriteHeaderOnce()
{
    if (m_HeaderWritten)
        return true;
    const int err = avformat_write_header(m_pCtx, nullptr);
    if (err < 0)
    {
        Fail("cannot write the WebM header", err);
        return false;
    }
    m_HeaderWritten = true;
    return true;
}

StatusCode WebMContainer::Write(size_t p_Stream, HostBufferRef* p_pBuf)
{
    if (m_Failed || !m_pCtx || !m_pCtx->pb)
        return errFail;
    if (p_pBuf == nullptr)
        return errNone; // per-track flush: everything is written on close
    if (!WriteHeaderOnce())
        return errFail;

    int64_t pts = 0, dts = 0, duration = 0;
    if (!p_pBuf->GetINT64(pIOPropPTS, pts))
        return errNoParam;
    if (!p_pBuf->GetINT64(pIOPropDTS, dts))
        dts = pts;
    p_pBuf->GetINT64(pIOPropDuration, duration);
    uint8_t key = 0;
    p_pBuf->GetUINT8(pIOPropIsKeyFrame, key);

    char* pData = nullptr;
    size_t size = 0;
    if (!p_pBuf->LockBuffer(&pData, &size))
        return errFail;
    AVPacket* pkt = av_packet_alloc();
    int err = pkt ? av_new_packet(pkt, int(size)) : AVERROR(ENOMEM);
    if (err >= 0)
        memcpy(pkt->data, pData, size);
    p_pBuf->UnlockBuffer();
    if (err < 0)
    {
        av_packet_free(&pkt);
        return Fail("out of memory", err);
    }

    AVStream* st = m_Streams[p_Stream];
    pkt->stream_index = st->index;
    pkt->pts = pts;
    pkt->dts = dts;
    pkt->duration = duration;
    if (key || st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
        pkt->flags |= AV_PKT_FLAG_KEY;
    // Stream time bases were set in their codec's units; the muxer may have changed them.
    const AVRational src = (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO)
        ? AVRational{ 1, 48000 } : AVRational{ st->avg_frame_rate.den, st->avg_frame_rate.num };
    av_packet_rescale_ts(pkt, src, st->time_base);
    err = av_interleaved_write_frame(m_pCtx, pkt);
    av_packet_free(&pkt);
    return (err < 0) ? Fail("cannot write a packet", err) : errNone;
}

StatusCode WebMContainer::DoClose()
{
    StatusCode sts = errNone;
    if (m_pCtx)
    {
        if (!m_Failed && m_pCtx->pb && WriteHeaderOnce())
        {
            const int err = av_write_trailer(m_pCtx);
            if (err < 0)
                sts = Fail("cannot finish the WebM file", err);
        }
        avio_closep(&m_pCtx->pb);
        avformat_free_context(m_pCtx);
        m_pCtx = nullptr;
    }
    for (IPluginTrackBase* pTrack : m_Tracks)
        pTrack->Release();
    m_Tracks.clear();
    m_Streams.clear();
    return m_Failed ? errFail : sts;
}
