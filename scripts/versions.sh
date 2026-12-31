# shellcheck shell=bash
# Pinned third-party versions, shared by scripts/ and .github/workflows/.
# Sourced, not executed -- so every variable here is "unused" from shellcheck's
# point of view, and consumed by whichever script sourced it.
# shellcheck disable=SC2034

# e9patch: v1.0.1 plus "Fix UB on empty trampoline template entries" (#112).
# That fix is not in any tag, so we pin the commit.
E9PATCH_REPO=https://github.com/GJDuck/e9patch
E9PATCH_COMMIT=682ab1f7f0480aa45edf1fd94457e5ee2dd01043

# FFmpeg 6.0.1 -- the last 6.0.x, and the one whose library version numbers are
# byte-identical to the ones Blackmagic bundles (libavcodec.so.60.3.100 etc).
FFMPEG_REPO=https://github.com/FFmpeg/FFmpeg
FFMPEG_TAG=n6.0.1

# Highest glibc symbol version the shipped binaries may reference.  Resolve's
# own binary tops out at GLIBC_2.27, and Blackmagic's supported baseline for
# Resolve 21 is Rocky Linux 8 == glibc 2.28.  Anything we ship must load there.
MAX_GLIBC=2.28
# Same idea for the C++ runtime: Rocky Linux 8 ships gcc 8's libstdc++, which
# provides up to GLIBCXX_3.4.25.  A glibc-clean C++ binary can still fail to load
# because it wants a newer libstdc++, so e9tool is checked against this too.
MAX_GLIBCXX=3.4.25

# The four bundled FFmpeg libraries we replace, by exact filename.
FFMPEG_LIBS="libavcodec.so.60.3.100 libavformat.so.60.3.100 libavutil.so.58.2.100 libswscale.so.7.1.100"

# The symbols the trampoline must export -- one per e9patch patch site.
TRAMPOLINE_SYMS="redirect build5 aac_esds_fix mkv_undrop mkv_asc"
# ...and the second trampoline (src/trampoline/opusadd.c): Opus in Matroska,
# AC-3 in Matroska and in MP4/MOV, Matroska CodecDelay.
OPUS_TRAMPOLINE_SYMS="mkv_opus_parse mkv_opus_info mkv_opus_cookie mkv_opus_ctor mkv_opus_index mkv_opus_name mkv_opus_delay mkv_opus_frames mkv_ac3_format qt_ac3_track qt_mpa_fourcc mkv_mpa_undrop mkv_mpeg2_video mkv_mpeg2_regtype mkv_mpeg2_regtype_sp deint_checkbox_show deint_checkbox_load deint_use_clip_flag dtv_accept dtv_audio_channels dtv_audio_entry dtv_audio_map dtv_audio_packet dtv_config dtv_describe dtv_factory dtv_info dtv_inter dtv_video_map stts_run_start svg_draw svg_format svg_media"

# Static dependencies of the WebM export plugin (src/vp9plugin).
LIBVPX_VERSION=1.15.2
LIBVPX_URL=https://github.com/webmproject/libvpx/archive/refs/tags/v$LIBVPX_VERSION.tar.gz
LIBVPX_SHA256=26fcd3db88045dee380e581862a6ef106f49b74b6396ee95c2993a260b4636aa
OPUS_VERSION=1.5.2
OPUS_URL=https://downloads.xiph.org/releases/opus/opus-$OPUS_VERSION.tar.gz
OPUS_SHA256=65c1d2f78b9f2fb20082c38cbe47c951ad5839345876e46941612ee87f9a7ce1

# Container image providing MAX_GLIBC.  Builds run inside this whenever the host
# glibc is newer, so a local build produces the same shippable libraries CI does.
GLIBC_CONTAINER=rockylinux:8
# Derived builder image (base + build deps), cached between runs.
GLIBC_BUILDER_IMAGE=resolve-linux-patcher-builder:el8

# Built locally by src/dtvdec/build-dtv.sh, never shipped: H.266/VVC + LCEVC and
# MPEG-H.  Its private FFmpeg is newer than the bundled one on purpose.
DTV_FFMPEG_TAG=n9.1
DTV_FFMPEG_COMMIT=74e4393595cf2b5857f0da925c4e0dd74ea306e5
LCEVC_REPO=https://github.com/v-novaltd/LCEVCdec
LCEVC_TAG=4.3.2
LCEVC_COMMIT=86aa4348d8418b04e25dba622bb74d57639a7dfb
MPEGHDEC_REPO=https://github.com/Fraunhofer-IIS/mpeghdec
MPEGHDEC_TAG=r4.0.1
MPEGHDEC_COMMIT=4448b69738da2fa5f2f2f2b0ce29eea32509e046
