#include "vp9_encoder.h"

#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <vpx/vp8cx.h>

#include "webm_container.h"

const uint8_t VP9Encoder::s_UUID[] = { 0x53, 0xc9, 0x9b, 0xfc, 0xdf, 0xa5, 0x45, 0x8a,
                                       0xa2, 0x0d, 0x93, 0x66, 0xfe, 0x1d, 0xd3, 0x8b };

#define LOG_ERR(...) g_Log(logLevelError, "VP9 Plugin :: " __VA_ARGS__)

static StatusCode s_Append(HostListRef* p_pList, HostUIConfigEntryRef& p_Item, const char* p_pWhat)
{
    if (!p_Item.IsSuccess() || !p_pList->Append(&p_Item))
    {
        LOG_ERR("Failed to add the %s UI entry", p_pWhat);
        return errFail;
    }
    return errNone;
}

void VP9Settings::Load(IPropertyProvider* p_pValues)
{
    uint8_t reset = 0;
    p_pValues->GetUINT8("vp9_reset", reset);
    if (reset)
    {
        *this = VP9Settings();
        return;
    }
    p_pValues->GetINT32("vp9_mode", mode);
    p_pValues->GetINT32("vp9_cq", cq);
    p_pValues->GetINT32("vp9_bitrate", bitrate);
    p_pValues->GetINT32("vp9_speed", speed);
}

StatusCode VP9Settings::Render(HostListRef* p_pList) const
{
    StatusCode err;
    {
        HostUIConfigEntryRef item("vp9_mode");
        item.MakeComboBox("Rate Control", { "Constant Quality", "Target Bit Rate" }, { 0, 1 }, mode);
        item.SetTriggersUpdate(true);
        if ((err = s_Append(p_pList, item, "rate control")) != errNone) return err;
    }
    {
        HostUIConfigEntryRef item("vp9_cq");
        item.MakeSlider("Quality (CRF)", "lower is better", cq, 0, 63, 31);
        item.SetHidden(mode != 0);
        if ((err = s_Append(p_pList, item, "quality")) != errNone) return err;
    }
    {
        HostUIConfigEntryRef item("vp9_bitrate");
        item.MakeSlider("Bit Rate", "Kb/s", bitrate, 100, 100000, 8000, 100);
        item.SetHidden(mode != 1);
        if ((err = s_Append(p_pList, item, "bit rate")) != errNone) return err;
    }
    {
        HostUIConfigEntryRef item("vp9_speed");
        item.MakeComboBox("Speed", { "0 (slowest, best)", "1", "2", "3", "4", "5", "6", "7", "8 (fastest)" },
                          { 0, 1, 2, 3, 4, 5, 6, 7, 8 }, speed);
        if ((err = s_Append(p_pList, item, "speed")) != errNone) return err;
    }
    {
        HostUIConfigEntryRef item("vp9_reset");
        item.MakeButton("Reset");
        item.SetTriggersUpdate(true);
        if ((err = s_Append(p_pList, item, "reset")) != errNone) return err;
    }
    return errNone;
}

StatusCode VP9Encoder::s_GetEncoderSettings(HostPropertyCollectionRef* p_pValues, HostListRef* p_pSettingsList)
{
    VP9Settings settings;
    settings.Load(p_pValues);
    return settings.Render(p_pSettingsList);
}

StatusCode VP9Encoder::s_RegisterCodecs(HostListRef* p_pList)
{
    HostPropertyCollectionRef info;
    if (!info.IsValid())
        return errAlloc;

    info.SetProperty(pIOPropUUID, propTypeUInt8, s_UUID, 16);
    const char* pName = "VP9";
    info.SetProperty(pIOPropName, propTypeString, pName, strlen(pName));
    info.SetProperty(pIOPropGroup, propTypeString, pName, strlen(pName));

    uint32_t val = 'vp09';
    info.SetProperty(pIOPropFourCC, propTypeUInt32, &val, 1);
    val = mediaVideo;
    info.SetProperty(pIOPropMediaType, propTypeUInt32, &val, 1);
    val = dirEncode;
    info.SetProperty(pIOPropCodecDirection, propTypeUInt32, &val, 1);
    val = clrYUVp;
    info.SetProperty(pIOPropColorModel, propTypeUInt32, &val, 1);
    const uint8_t sub = 2; // 4:2:0
    info.SetProperty(pIOPropHSubsampling, propTypeUInt8, &sub, 1);
    info.SetProperty(pIOPropVSubsampling, propTypeUInt8, &sub, 1);
    val = 8;
    info.SetProperty(pIOPropBitDepth, propTypeUInt32, &val, 1);
    info.SetProperty(pIOPropBitsPerSample, propTypeUInt32, &val, 1);

    const uint8_t ranges[] = { 0, 1 }; // video range by default, full range optional
    info.SetProperty(pIOPropDataRange, propTypeUInt8, ranges, 2);
    const uint32_t reorder = 0; // no B-frames: libvpx emits frames in display order
    info.SetProperty(pIOPropTemporalReordering, propTypeUInt32, &reorder, 1);
    const uint8_t fields = fieldProgressive;
    info.SetProperty(pIOPropFieldOrder, propTypeUInt8, &fields, 1);

    // Resolve's own MP4/MOV writers leave the vpcC box empty and its MKV writer refuses
    // plugin codecs, so VP9 goes only into the plugin's WebM container.
    info.SetProperty(pIOPropContainerList, propTypeString, WebMContainer::s_UUIDHex, strlen(WebMContainer::s_UUIDHex));

    return p_pList->Append(&info) ? errNone : errFail;
}

VP9Encoder::~VP9Encoder()
{
    if (m_Open)
        vpx_codec_destroy(&m_Codec);
}

StatusCode VP9Encoder::DoInit(HostPropertyCollectionRef* p_pProps)
{
    uint32_t val = clrYUVp;
    p_pProps->SetProperty(pIOPropColorModel, propTypeUInt32, &val, 1);
    const uint8_t sub = 2;
    p_pProps->SetProperty(pIOPropHSubsampling, propTypeUInt8, &sub, 1);
    p_pProps->SetProperty(pIOPropVSubsampling, propTypeUInt8, &sub, 1);
    return errNone;
}

StatusCode VP9Encoder::DoOpen(HostBufferRef* p_pBuff)
{
    m_CommonProps.Load(p_pBuff);
    m_Settings.Load(p_pBuff);

    const unsigned w = m_CommonProps.GetWidth(), h = m_CommonProps.GetHeight();
    const unsigned fpsNum = m_CommonProps.GetFrameRateNum(), fpsDen = m_CommonProps.GetFrameRateDen();
    if (!w || !h || !fpsNum || !fpsDen)
    {
        LOG_ERR("Invalid stream parameters %ux%u @ %u/%u", w, h, fpsNum, fpsDen);
        return errNoParam;
    }

    vpx_codec_iface_t* iface = vpx_codec_vp9_cx();
    vpx_codec_enc_cfg_t cfg;
    if (vpx_codec_enc_config_default(iface, &cfg, 0) != VPX_CODEC_OK)
        return errFail;

    cfg.g_w = w;
    cfg.g_h = h;
    cfg.g_timebase.num = fpsDen; // pts are frame numbers
    cfg.g_timebase.den = fpsNum;
    cfg.g_threads = std::min(16u, std::max(1u, std::thread::hardware_concurrency()));
    cfg.g_lag_in_frames = 25;
    cfg.kf_max_dist = std::max(1u, 10 * fpsNum / fpsDen); // a keyframe at least every 10 s
    if (m_Settings.mode == 1)
    {
        cfg.rc_end_usage = VPX_VBR;
        cfg.rc_target_bitrate = m_Settings.bitrate;
    }
    else
    {
        cfg.rc_end_usage = VPX_Q;
        cfg.rc_min_quantizer = 0;
        cfg.rc_max_quantizer = 63;
    }

    if (vpx_codec_enc_init(&m_Codec, iface, &cfg, 0) != VPX_CODEC_OK)
    {
        LOG_ERR("vpx_codec_enc_init failed: %s", vpx_codec_error(&m_Codec));
        return errFail;
    }
    m_Open = true;

    int tiles = 0; // log2 tile columns: one per 256 px of width, at most 64
    while (tiles < 6 && (256u << (tiles + 1)) <= w)
        ++tiles;
    vpx_codec_control(&m_Codec, VP8E_SET_CPUUSED, m_Settings.speed);
    vpx_codec_control(&m_Codec, VP9E_SET_ROW_MT, 1);
    vpx_codec_control(&m_Codec, VP9E_SET_TILE_COLUMNS, tiles);
    vpx_codec_control(&m_Codec, VP8E_SET_ENABLEAUTOALTREF, 1); // libvpx packs ARFs into superframes
    vpx_codec_control(&m_Codec, VP9E_SET_COLOR_RANGE, m_CommonProps.IsFullRange() ? 1 : 0);
    if (m_Settings.mode == 0)
        vpx_codec_control(&m_Codec, VP8E_SET_CQ_LEVEL, m_Settings.cq);

    return errNone;
}

StatusCode VP9Encoder::Drain()
{
    bool sent = false;
    vpx_codec_iter_t iter = NULL;
    const vpx_codec_cx_pkt_t* pkt;
    while ((pkt = vpx_codec_get_cx_data(&m_Codec, &iter)) != NULL)
    {
        if (pkt->kind != VPX_CODEC_CX_FRAME_PKT)
            continue;

        HostBufferRef out(false);
        char* pOut = NULL;
        size_t outSize = 0;
        if (!out.IsValid() || !out.Resize(pkt->data.frame.sz) || !out.LockBuffer(&pOut, &outSize))
            return errAlloc;
        memcpy(pOut, pkt->data.frame.buf, pkt->data.frame.sz);
        out.UnlockBuffer();

        int64_t ts = pkt->data.frame.pts;
        out.SetProperty(pIOPropPTS, propTypeInt64, &ts, 1);
        out.SetProperty(pIOPropDTS, propTypeInt64, &ts, 1);
        const uint8_t key = (pkt->data.frame.flags & VPX_FRAME_IS_KEY) ? 1 : 0;
        out.SetProperty(pIOPropIsKeyFrame, propTypeUInt8, &key, 1);

        StatusCode err = m_pCallback->SendOutput(&out);
        if (err != errNone)
            return err;
        sent = true;
    }
    return sent ? errNone : errMoreData;
}

StatusCode VP9Encoder::DoProcess(HostBufferRef* p_pBuff)
{
    if (m_Error != errNone)
        return m_Error;
    if (!m_Open)
        return errFail;

    if (p_pBuff == NULL || !p_pBuff->IsValid())
    {
        // flushing: one call per pending packet until the encoder runs dry
        if (vpx_codec_encode(&m_Codec, NULL, 0, 1, 0, VPX_DL_GOOD_QUALITY) != VPX_CODEC_OK)
            return m_Error = errFail;
        return Drain();
    }

    uint32_t w = 0, h = 0;
    int64_t pts = 0;
    if (!p_pBuff->GetUINT32(pIOPropWidth, w) || !p_pBuff->GetUINT32(pIOPropHeight, h) ||
        !p_pBuff->GetINT64(pIOPropPTS, pts))
    {
        LOG_ERR("Frame without width/height/pts");
        return errNoParam;
    }

    char* pBuf = NULL;
    size_t size = 0;
    if (!p_pBuff->LockBuffer(&pBuf, &size) || pBuf == NULL)
    {
        LOG_ERR("Failed to lock the frame buffer");
        return errFail;
    }

    // Planar 4:2:0, 8 bit, planes back to back with no row padding.
    const size_t cw = (w + 1) / 2, ch = (h + 1) / 2;
    if (size < size_t(w) * h + 2 * cw * ch)
    {
        LOG_ERR("Unexpected frame size %zu for %ux%u planar 4:2:0", size, w, h);
        p_pBuff->UnlockBuffer();
        return m_Error = errUnsupported;
    }
    vpx_image_t img;
    vpx_img_wrap(&img, VPX_IMG_FMT_I420, w, h, 1, reinterpret_cast<unsigned char*>(pBuf));
    img.planes[VPX_PLANE_Y] = reinterpret_cast<unsigned char*>(pBuf);
    img.planes[VPX_PLANE_U] = img.planes[VPX_PLANE_Y] + size_t(w) * h;
    img.planes[VPX_PLANE_V] = img.planes[VPX_PLANE_U] + cw * ch;
    img.stride[VPX_PLANE_Y] = w;
    img.stride[VPX_PLANE_U] = img.stride[VPX_PLANE_V] = cw;
    img.range = m_CommonProps.IsFullRange() ? VPX_CR_FULL_RANGE : VPX_CR_STUDIO_RANGE;

    const vpx_codec_err_t res = vpx_codec_encode(&m_Codec, &img, pts, 1, 0, VPX_DL_GOOD_QUALITY);
    p_pBuff->UnlockBuffer();
    if (res != VPX_CODEC_OK)
    {
        LOG_ERR("vpx_codec_encode failed: %s", vpx_codec_error(&m_Codec));
        return m_Error = errFail;
    }
    return Drain();
}

void VP9Encoder::DoFlush()
{
    if (m_Error != errNone || !m_Open || m_Flushed)
        return;
    while (DoProcess(NULL) == errNone)
    {
    }
    m_Flushed = true;
}
