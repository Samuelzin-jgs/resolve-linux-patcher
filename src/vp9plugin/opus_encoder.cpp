#include "opus_encoder.h"

#include <cstring>

#include <opus.h>

#include "webm_container.h"

const uint8_t OpusAudioEncoder::s_UUID[] = { 0x2b, 0x7d, 0x91, 0xe4, 0x06, 0x5a, 0x4f, 0x3c,
                                             0xb8, 0x12, 0x6e, 0xa9, 0xd0, 0x47, 0x3f, 0x5e };

#define LOG_ERR(...) g_Log(logLevelError, "Opus Plugin :: " __VA_ARGS__)

static const int s_FrameSize = 960; // 20 ms at 48 kHz

static int32_t s_BitRate(IPropertyProvider* p_pValues)
{
    int32_t kbps = 160;
    p_pValues->GetINT32("opus_bitrate", kbps);
    return kbps;
}

StatusCode OpusAudioEncoder::s_RegisterCodecs(HostListRef* p_pList)
{
    HostPropertyCollectionRef info;
    if (!info.IsValid())
        return errAlloc;
    info.SetProperty(pIOPropUUID, propTypeUInt8, s_UUID, 16);
    const char* pName = "Opus";
    info.SetProperty(pIOPropName, propTypeString, pName, strlen(pName));
    uint32_t val = 'Opus';
    info.SetProperty(pIOPropFourCC, propTypeUInt32, &val, 1);
    val = mediaAudio;
    info.SetProperty(pIOPropMediaType, propTypeUInt32, &val, 1);
    val = dirEncode;
    info.SetProperty(pIOPropCodecDirection, propTypeUInt32, &val, 1);
    val = 16;
    info.SetProperty(pIOPropBitDepth, propTypeUInt32, &val, 1);
    info.SetProperty(pIOPropBitsPerSample, propTypeUInt32, &val, 1);
    val = 48000;
    info.SetProperty(pIOPropSamplingRate, propTypeUInt32, &val, 1);
    info.SetProperty(pIOPropContainerList, propTypeString, WebMContainer::s_UUIDHex, strlen(WebMContainer::s_UUIDHex));
    return p_pList->Append(&info) ? errNone : errFail;
}

StatusCode OpusAudioEncoder::s_GetEncoderSettings(HostPropertyCollectionRef* p_pValues, HostListRef* p_pSettingsList)
{
    HostUIConfigEntryRef item("opus_bitrate");
    item.MakeSlider("Bit Rate", "Kb/s", s_BitRate(p_pValues), 32, 510, 160);
    if (!item.IsSuccess() || !p_pSettingsList->Append(&item))
        return errFail;
    return errNone;
}

int OpusAudioEncoder::s_PreSkip()
{
    int err = 0, lookahead = -1;
    OpusEncoder* pEnc = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &err);
    if (err != OPUS_OK || !pEnc)
        return -1;
    opus_encoder_ctl(pEnc, OPUS_GET_LOOKAHEAD(&lookahead));
    opus_encoder_destroy(pEnc);
    return lookahead;
}

OpusAudioEncoder::~OpusAudioEncoder()
{
    if (m_pEnc)
        opus_encoder_destroy(m_pEnc);
}

StatusCode OpusAudioEncoder::DoInit(HostPropertyCollectionRef*)
{
    return errNone;
}

StatusCode OpusAudioEncoder::DoOpen(HostBufferRef* p_pBuff)
{
    uint32_t rate = 0, channels = 0, bits = 0;
    p_pBuff->GetUINT32(pIOPropSamplingRate, rate);
    p_pBuff->GetUINT32(pIOPropNumChannels, channels);
    p_pBuff->GetUINT32(pIOPropBitDepth, bits);
    // shortcut: mono/stereo only (Opus mapping family 0); 5.1/7.1 would need the multistream encoder.
    if (rate != 48000 || bits != 16 || channels < 1 || channels > 2)
    {
        static const char s_Msg[] = "Opus export supports 48 kHz mono or stereo audio";
        LOG_ERR("%s (got %u Hz, %u channels, %u bit)", s_Msg, rate, channels, bits);
        p_pBuff->SetProperty(pIOCustomErrorString, propTypeString, s_Msg, strlen(s_Msg));
        return errUnsupported;
    }

    int err = 0;
    m_Channels = int(channels);
    m_pEnc = opus_encoder_create(48000, m_Channels, OPUS_APPLICATION_AUDIO, &err);
    if (err != OPUS_OK || !m_pEnc)
    {
        LOG_ERR("opus_encoder_create: %s", opus_strerror(err));
        return errFail;
    }
    const int32_t kbps = s_BitRate(p_pBuff);
    opus_encoder_ctl(m_pEnc, OPUS_SET_BITRATE(kbps * 1000));
    opus_encoder_ctl(m_pEnc, OPUS_SET_COMPLEXITY(10));
    opus_encoder_ctl(m_pEnc, OPUS_GET_LOOKAHEAD(&m_PreSkip));
    m_NextPts = -m_PreSkip;
    m_Packet.resize(4000);

    const uint64_t bitRate = uint64_t(kbps) * 1000;
    p_pBuff->SetProperty(pIOPropBitRate, propTypeUInt32, &bitRate, 1);

    if (m_PreSkip != s_PreSkip())
    {
        LOG_ERR("unexpected Opus lookahead %d", m_PreSkip);
        return errFail;
    }
    return errNone;
}

StatusCode OpusAudioEncoder::EncodeFrame()
{
    const int bytes = opus_encode(m_pEnc, m_Pending.data(), s_FrameSize, m_Packet.data(), int(m_Packet.size()));
    if (bytes < 0)
    {
        LOG_ERR("opus_encode: %s", opus_strerror(bytes));
        return errFail;
    }
    m_Pending.erase(m_Pending.begin(), m_Pending.begin() + s_FrameSize * m_Channels);

    HostBufferRef out(false);
    char* pOut = nullptr;
    size_t outSize = 0;
    if (!out.IsValid() || !out.Resize(bytes) || !out.LockBuffer(&pOut, &outSize))
        return errAlloc;
    memcpy(pOut, m_Packet.data(), bytes);
    out.UnlockBuffer();

    int64_t pts = m_NextPts;
    out.SetProperty(pIOPropPTS, propTypeInt64, &pts, 1);
    out.SetProperty(pIOPropDTS, propTypeInt64, &pts, 1);
    int64_t duration = s_FrameSize;
    out.SetProperty(pIOPropDuration, propTypeInt64, &duration, 1);
    m_NextPts += s_FrameSize;
    return m_pCallback->SendOutput(&out);
}

StatusCode OpusAudioEncoder::DoProcess(HostBufferRef* p_pBuff)
{
    if (!m_pEnc)
        return errFail;
    if (p_pBuff == nullptr || !p_pBuff->IsValid())
        return errMoreData;

    char* pBuf = nullptr;
    size_t size = 0;
    if (!p_pBuff->LockBuffer(&pBuf, &size))
        return errFail;
    const int16_t* pSamples = reinterpret_cast<const int16_t*>(pBuf);
    m_Pending.insert(m_Pending.end(), pSamples, pSamples + size / sizeof(int16_t));
    p_pBuff->UnlockBuffer();

    while (m_Pending.size() >= size_t(s_FrameSize * m_Channels))
    {
        const StatusCode err = EncodeFrame();
        if (err != errNone)
            return err;
    }
    return errNone;
}

void OpusAudioEncoder::DoFlush()
{
    if (!m_pEnc || m_Flushed)
        return;
    m_Flushed = true;
    // Pad with silence until the encoder's lookahead has pushed the last real sample out;
    // the few ms of trailing silence this leaves are harmless.
    size_t owed = m_Pending.size() / m_Channels + m_PreSkip;
    while (owed > 0)
    {
        m_Pending.resize(size_t(s_FrameSize) * m_Channels, 0);
        if (EncodeFrame() != errNone)
            return;
        owed = (owed > size_t(s_FrameSize)) ? owed - s_FrameSize : 0;
    }
}
