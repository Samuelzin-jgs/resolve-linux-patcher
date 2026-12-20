# DaVinci Resolve IO Encode Plugin SDK (wrapper + headers)

Unmodified copies of `include/` and `wrapper/` from the SDK example that ships
with every DaVinci Resolve Studio install, at
`/opt/resolve/Developer/CodecPlugin/Examples/x264_encoder_plugin/`
(SDK README "Updated May 5, 2020").  They are © Blackmagic Design and are
included only so the VP9 plugin builds without a Resolve install, as other
public Resolve encoder plugins do.  Refresh them from a newer Resolve with:

    cp /opt/resolve/Developer/CodecPlugin/Examples/x264_encoder_plugin/include/*.h include/
    cp /opt/resolve/Developer/CodecPlugin/Examples/x264_encoder_plugin/wrapper/*_api.* wrapper/
