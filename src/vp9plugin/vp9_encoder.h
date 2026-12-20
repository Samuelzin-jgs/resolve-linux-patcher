#pragma once

#include <vpx/vpx_encoder.h>

#include "sdk/wrapper/plugin_api.h"

using namespace IOPlugin;

struct VP9Settings
{
    int32_t mode = 0;       // 0 constant quality, 1 target bitrate
    int32_t cq = 31;        // 0..63, lower is better
    int32_t bitrate = 8000; // kbit/s
    int32_t speed = 2;      // libvpx cpu-used, 0 slowest/best .. 8 fastest

    void Load(IPropertyProvider* p_pValues);
    StatusCode Render(HostListRef* p_pSettingsList) const;
};

class VP9Encoder : public IPluginCodecRef
{
public:
    static const uint8_t s_UUID[];

    VP9Encoder() = default;
    ~VP9Encoder();

    static StatusCode s_RegisterCodecs(HostListRef* p_pList);
    static StatusCode s_GetEncoderSettings(HostPropertyCollectionRef* p_pValues, HostListRef* p_pSettingsList);

protected:
    virtual void DoFlush() override;
    virtual StatusCode DoInit(HostPropertyCollectionRef* p_pProps) override;
    virtual StatusCode DoOpen(HostBufferRef* p_pBuff) override;
    virtual StatusCode DoProcess(HostBufferRef* p_pBuff) override;

private:
    StatusCode Drain();

    vpx_codec_ctx_t m_Codec;
    bool m_Open = false;
    bool m_Flushed = false;
    HostCodecConfigCommon m_CommonProps;
    VP9Settings m_Settings;
    StatusCode m_Error = errNone;
};
