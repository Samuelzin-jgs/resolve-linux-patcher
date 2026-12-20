#!/bin/bash
# Build the WebM (VP9 + Opus) export plugin as a self-contained bundle:
# libvpx and libopus linked statically, libstdc++ static, and libavformat /
# libavcodec / libavutil taken from the FFmpeg build that ships next to Resolve.
#
# Like build-ffmpeg.sh, this re-runs itself inside the glibc 2.28 container when
# the host glibc is newer, because the plugin is loaded into Resolve and must
# load on the oldest platform Resolve supports.
#
# Environment:
#   FFMPEG_PREFIX  install prefix of the FFmpeg build (include/ and lib/)
#   PLUGIN_BUILD   scratch directory (sources, static deps)
#   PLUGIN_OUT     where the .dvcp.bundle goes
#   PLUGIN_NO_CONTAINER=1  build with the host toolchain (not shippable)
set -euo pipefail

SELF="$(readlink -f "$0")"
HERE="$(dirname "$SELF")"
REPO="$(cd "$HERE/../.." && pwd)"
# shellcheck source=../../scripts/versions.sh
. "$REPO/scripts/versions.sh"

: "${FFMPEG_PREFIX:?set FFMPEG_PREFIX to the FFmpeg install prefix}"
BUILD="${PLUGIN_BUILD:-$REPO/_plugin/build}"
OUT="${PLUGIN_OUT:-$REPO/prebuilt/webm-plugin}"
mkdir -p "$BUILD" "$OUT"
FFMPEG_PREFIX="$(readlink -f "$FFMPEG_PREFIX")"; BUILD="$(readlink -f "$BUILD")"; OUT="$(readlink -f "$OUT")"

info() { printf '\033[1m==>\033[0m %s\n' "$*" >&2; }
die()  { printf '\033[31m[error]\033[0m %s\n' "$*" >&2; exit 1; }
host_glibc() { ldd --version 2>/dev/null | head -1 | grep -oE '[0-9]+\.[0-9]+$'; }
ver_key() { awk -F. '{ printf "%d%03d\n", $1, $2 }' <<<"$1"; }

# Sources are fetched on the host (the builder image has no curl) and checked
# against the pinned hashes before anything is built from them.
fetch() {   # url file sha256
    local f="$BUILD/$2"
    if [ ! -f "$f" ]; then
        curl -fsSL --retry 3 -o "$f.part" "$1" || die "download failed: $1"
        mv "$f.part" "$f"
    fi
    echo "$3  $f" | sha256sum -c --quiet - || { rm -f "$f"; die "checksum mismatch for $2"; }
}
if [ "${PLUGIN_IN_CONTAINER:-0}" != 1 ]; then
    fetch "$LIBVPX_URL" "libvpx-$LIBVPX_VERSION.tar.gz" "$LIBVPX_SHA256"
    fetch "$OPUS_URL" "opus-$OPUS_VERSION.tar.gz" "$OPUS_SHA256"
fi

if [ "${PLUGIN_NO_CONTAINER:-0}" != 1 ] && [ "${PLUGIN_IN_CONTAINER:-0}" != 1 ] && \
   [ "$(ver_key "$(host_glibc)")" -gt "$(ver_key "$MAX_GLIBC")" ]; then
    info "host glibc $(host_glibc) > $MAX_GLIBC -- building the plugin in a glibc $MAX_GLIBC container"
    exec "$REPO/scripts/old-glibc-build.sh" \
        --mount "$REPO" --mount "$FFMPEG_PREFIX" --mount "$BUILD" --mount "$OUT" \
        --env "FFMPEG_PREFIX=$FFMPEG_PREFIX" --env "PLUGIN_BUILD=$BUILD" \
        --env "PLUGIN_OUT=$OUT" --env PLUGIN_IN_CONTAINER=1 \
        -- "$SELF"
fi

DEPS="$BUILD/deps"
JOBS="$(nproc 2>/dev/null || echo 2)"

if [ ! -f "$DEPS/lib/libvpx.a" ]; then
    info "Building libvpx $LIBVPX_VERSION (static, VP9 encoder only)"
    rm -rf "$BUILD/libvpx-$LIBVPX_VERSION" && tar -xzf "$BUILD/libvpx-$LIBVPX_VERSION.tar.gz" -C "$BUILD"
    ( cd "$BUILD/libvpx-$LIBVPX_VERSION" && \
      ./configure --prefix="$DEPS" --as=nasm --enable-pic --enable-static --disable-shared \
          --disable-vp8 --disable-vp9-decoder --enable-vp9-encoder --enable-runtime-cpu-detect \
          --disable-examples --disable-tools --disable-docs --disable-unit-tests >/dev/null && \
      make -s -j"$JOBS" && make -s install ) >&2
fi
if [ ! -f "$DEPS/lib/libopus.a" ]; then
    info "Building libopus $OPUS_VERSION (static)"
    rm -rf "$BUILD/opus-$OPUS_VERSION" && tar -xzf "$BUILD/opus-$OPUS_VERSION.tar.gz" -C "$BUILD"
    ( cd "$BUILD/opus-$OPUS_VERSION" && \
      CFLAGS="-O2 -fPIC" ./configure --prefix="$DEPS" --enable-static --disable-shared \
          --disable-doc --disable-extra-programs >/dev/null && \
      make -s -j"$JOBS" && make -s install ) >&2
fi

info "Building the WebM plugin"
# The plugin links the versioned FFmpeg sonames; the build tree only has .so.NN symlinks.
make -s -C "$HERE" clean
make -s -C "$HERE" \
    FFMPEG_INC="$FFMPEG_PREFIX/include" FFMPEG_LIB="$FFMPEG_PREFIX/lib" \
    VPX_LIBS="$DEPS/lib/libvpx.a" OPUS_LIBS="$DEPS/lib/libopus.a" \
    EXTRA_CXXFLAGS="-I$DEPS/include -I$DEPS/include/opus" >&2
rm -rf "$OUT/rlp_webm_plugin.dvcp.bundle"
cp -r "$HERE/build/rlp_webm_plugin.dvcp.bundle" "$OUT/"
info "$OUT/rlp_webm_plugin.dvcp.bundle"
