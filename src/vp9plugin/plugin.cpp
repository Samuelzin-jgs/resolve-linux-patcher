// WebM export plugin for DaVinci Resolve Studio (IO Encode Plugin SDK):
// a WebM container with a VP9 video encoder (libvpx) and an Opus audio encoder (libopus).
#include <cstring>

#include "opus_encoder.h"
#include "sdk/wrapper/plugin_api.h"
#include "vp9_encoder.h"
#include "webm_container.h"

using namespace IOPlugin;

static const uint8_t s_PluginUUID[] = { 0xce, 0x6a, 0xe6, 0x48, 0xc3, 0xec, 0x47, 0x51,
                                        0x94, 0xae, 0x68, 0x2b, 0xb3, 0x90, 0x18, 0xfd };

StatusCode g_HandleGetInfo(HostPropertyCollectionRef* p_pProps)
{
    static const char s_Name[] = "resolve-linux-patcher WebM";
    StatusCode err = p_pProps->SetProperty(pIOPropUUID, propTypeUInt8, s_PluginUUID, 16);
    if (err == errNone)
        err = p_pProps->SetProperty(pIOPropName, propTypeString, s_Name, strlen(s_Name));
    return err;
}

StatusCode g_HandleCreateObj(unsigned char* p_pUUID, ObjectRef* p_ppObj)
{
    if (memcmp(p_pUUID, VP9Encoder::s_UUID, 16) == 0)
        *p_ppObj = new VP9Encoder();
    else if (memcmp(p_pUUID, OpusAudioEncoder::s_UUID, 16) == 0)
        *p_ppObj = new OpusAudioEncoder();
    else if (memcmp(p_pUUID, WebMContainer::s_UUID, 16) == 0)
        *p_ppObj = new WebMContainer();
    else
        return errUnsupported;
    return errNone;
}

StatusCode g_HandlePluginStart() { return errNone; }
StatusCode g_HandlePluginTerminate() { return errNone; }

StatusCode g_ListCodecs(HostListRef* p_pList)
{
    const StatusCode err = VP9Encoder::s_RegisterCodecs(p_pList);
    return (err != errNone) ? err : OpusAudioEncoder::s_RegisterCodecs(p_pList);
}

StatusCode g_ListContainers(HostListRef* p_pList) { return WebMContainer::s_Register(p_pList); }

StatusCode g_GetEncoderSettings(unsigned char* p_pUUID, HostPropertyCollectionRef* p_pValues,
                                HostListRef* p_pSettingsList)
{
    if (memcmp(p_pUUID, VP9Encoder::s_UUID, 16) == 0)
        return VP9Encoder::s_GetEncoderSettings(p_pValues, p_pSettingsList);
    if (memcmp(p_pUUID, OpusAudioEncoder::s_UUID, 16) == 0)
        return OpusAudioEncoder::s_GetEncoderSettings(p_pValues, p_pSettingsList);
    return errNoCodec;
}
