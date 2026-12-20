#pragma once

#include <vector>

#include "sdk/wrapper/plugin_api.h"

using namespace IOPlugin;

struct OpusEncoder;

class OpusAudioEncoder : public IPluginCodecRef
{
public:
    static const uint8_t s_UUID[];

    OpusAudioEncoder() = default;
    ~OpusAudioEncoder();

    static StatusCode s_RegisterCodecs(HostListRef* p_pList);
    static int s_PreSkip(); // encoder lookahead = OpusHead pre-skip, -1 on error
    static StatusCode s_GetEncoderSettings(HostPropertyCollectionRef* p_pValues, HostListRef* p_pSettingsList);

protected:
    virtual void DoFlush() override;
    virtual StatusCode DoInit(HostPropertyCollectionRef* p_pProps) override;
    virtual StatusCode DoOpen(HostBufferRef* p_pBuff) override;
    virtual StatusCode DoProcess(HostBufferRef* p_pBuff) override;

private:
    StatusCode EncodeFrame();

    OpusEncoder* m_pEnc = nullptr;
    int m_Channels = 0;
    int m_PreSkip = 0;
    int64_t m_NextPts = 0;          // in 48 kHz samples, before the pre-skip shift
    std::vector<int16_t> m_Pending; // interleaved samples not yet encoded
    std::vector<unsigned char> m_Packet;
    bool m_Flushed = false;
};
