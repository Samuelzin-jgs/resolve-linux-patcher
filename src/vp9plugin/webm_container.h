#pragma once

#include <vector>

#include "sdk/wrapper/plugin_api.h"

using namespace IOPlugin;

struct AVFormatContext;
struct AVStream;

// WebM writer for the plugin's VP9 and Opus streams, muxed by the libavformat
// that resolve-linux-patcher installs next to Resolve.
class WebMContainer : public IPluginContainerRef
{
public:
    static const uint8_t s_UUID[];
    static const char s_UUIDHex[]; // lowercase hex, as codecs list it in pIOPropContainerList

    static StatusCode s_Register(HostListRef* p_pList);

    StatusCode Write(size_t p_Stream, HostBufferRef* p_pBuf);

protected:
    virtual ~WebMContainer();
    virtual StatusCode DoInit(HostPropertyCollectionRef* p_pProps) override;
    virtual StatusCode DoOpen(HostPropertyCollectionRef* p_pProps) override;
    virtual StatusCode DoAddTrack(HostPropertyCollectionRef* p_pProps, HostPropertyCollectionRef* p_pCodecProps,
                                  IPluginTrackBase** p_pTrack) override;
    virtual StatusCode DoClose() override;

private:
    StatusCode Fail(const char* p_pWhat, int p_AvErr);
    bool WriteHeaderOnce();
    bool EnsureContext();

    AVFormatContext* m_pCtx = nullptr;
    std::vector<AVStream*> m_Streams;
    std::vector<IPluginTrackBase*> m_Tracks;
    bool m_HeaderWritten = false;
    bool m_Failed = false;
};
