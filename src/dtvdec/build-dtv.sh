#!/usr/bin/env bash
#
# build-dtv.sh -- build librlp_dtv.so (H.266/VVC + LCEVC video, MPEG-H 3D Audio)
# and the libraries it needs into prebuilt/dtv/lib.
#
# Run it through scripts/dev-setup.sh dtv.  Unlike everything else under
# prebuilt/ this is built for the machine it runs on, not for glibc 2.28, and is
# never put in a release: Fraunhofer's MPEG-H decoder makes the result
# non-redistributable (FFmpeg calls it --enable-nonfree).
#
set -euo pipefail
HERE="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
ROOT="$(dirname "$(dirname "$HERE")")"
# shellcheck source=../../scripts/versions.sh
. "$ROOT/scripts/versions.sh"

WORK="${DTV_BUILD:-$ROOT/_dtv}"
OUT="${DTV_OUT:-$ROOT/prebuilt/dtv/lib}"
JOBS="${JOBS:-$(nproc)}"
INST="$WORK/install"

die() { printf '\033[31m[error]\033[0m %s\n' "$*" >&2; exit 1; }
for c in git cmake make gcc g++ nasm pkg-config; do
    command -v "$c" >/dev/null 2>&1 || die "missing required command: $c"
done

fetch() {                       # $1 = name, $2 = repo, $3 = tag, $4 = commit
    local d="$WORK/$1"
    [ -d "$d/.git" ] || git clone -q --depth 1 --branch "$3" "$2" "$d"
    [ "$(git -C "$d" rev-parse HEAD)" = "$4" ] || die "$1: tag $3 is not commit $4"
    git -C "$d" checkout -q -- .
}

cmake_install() {               # $1 = name, rest = options
    local d="$WORK/$1"; shift
    cmake -S "$d" -B "$d/b" -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=ON \
        -DCMAKE_INSTALL_PREFIX="$INST" -DCMAKE_INSTALL_LIBDIR=lib \
        -DCMAKE_POLICY_VERSION_MINIMUM=3.5 "$@"
    cmake --build "$d/b" -j "$JOBS"
    cmake --install "$d/b"
}

mkdir -p "$WORK"
export PKG_CONFIG_PATH="$INST/lib/pkgconfig"
fetch lcevcdec "$LCEVC_REPO"    "$LCEVC_TAG"      "$LCEVC_COMMIT"
fetch mpeghdec "$MPEGHDEC_REPO" "$MPEGHDEC_TAG"   "$MPEGHDEC_COMMIT"
fetch ffmpeg   "$FFMPEG_REPO"   "$DTV_FFMPEG_TAG" "$DTV_FFMPEG_COMMIT"
git -C "$WORK/ffmpeg" apply "$HERE"/patches/*.patch

cmake_install lcevcdec -DVN_SDK_EXECUTABLES=OFF -DVN_SDK_UNIT_TESTS=OFF \
    -DVN_SDK_SAMPLE_SOURCE=OFF -DVN_SDK_JSON_CONFIG=OFF -DVN_SDK_FFMPEG_LIBS_PACKAGE= \
    -DVN_SDK_PIPELINE_CPU=ON -DVN_SDK_PIPELINE_VULKAN=ON
sed -i 's/ glfw3//' "$INST/lib/pkgconfig/lcevc_dec.pc"
cmake_install mpeghdec -Dmpeghdec_BUILD_BINARIES=OFF
# mpeghdec installs no .pc file, and FFmpeg's configure looks for one.
cat > "$INST/lib/pkgconfig/mpeghdec.pc" <<PC
Name: mpeghdec
Description: MPEG-H 3D Audio decoder
Version: ${MPEGHDEC_TAG#r}
Libs: -L$INST/lib -lmpeghdec
Cflags: -I$INST/include
PC

mkdir -p "$WORK/ffmpeg-build"
( cd "$WORK/ffmpeg-build"
  ../ffmpeg/configure --prefix="$INST" \
    --disable-everything --disable-autodetect --disable-programs --disable-doc \
    --disable-network --disable-avdevice --disable-avfilter --disable-avformat \
    --disable-swscale --disable-swresample --disable-debug \
    --enable-static --disable-shared --enable-pic \
    --enable-nonfree --enable-liblcevc-dec --enable-libmpeghdec \
    --enable-decoder='vvc,libmpeghdec' --enable-parser=vvc \
    --extra-cflags="-I$INST/include" \
    --extra-ldflags="-L$INST/lib -Wl,-rpath-link,$INST/lib"
  make -j "$JOBS" install )

rm -rf "$OUT"; mkdir -p "$OUT"
gcc -O2 -Wall -Wextra -fPIC -shared -fvisibility=hidden -I"$INST/include" \
    "$HERE/rlp_dtv.c" -o "$OUT/librlp_dtv.so" \
    "$INST/lib/libavcodec.a" "$INST/lib/libavutil.a" \
    -L"$INST/lib" -llcevc_dec_api -lmpeghdec -lm -lpthread \
    -Wl,--exclude-libs,ALL -Wl,-Bsymbolic -Wl,-z,defs \
    -Wl,-rpath,'$ORIGIN' -Wl,-rpath-link,"$INST/lib"
cp -a "$INST"/lib/liblcevc_dec_api.so* "$INST"/lib/liblcevc_dec_pipeline_*.so* \
      "$INST"/lib/libmpeghdec.so* "$OUT/"
strip --strip-unneeded "$OUT"/*.so*

# Everything must resolve from this directory alone, as it will under /opt/resolve.
python3 - "$OUT/librlp_dtv.so" <<'PY'
import ctypes, sys
lib = ctypes.CDLL(sys.argv[1])
for name in ("init", "config", "audio", "channels"):
    getattr(lib, "rlp_dtv_" + name)
with open("/proc/self/maps") as maps:
    used = {line.split()[-1] for line in maps if "mpeghdec" in line or "lcevc" in line}
where = sys.argv[1].rsplit("/", 1)[0]
assert used and all(p.startswith(where + "/") for p in used), used
PY
echo "wrote $OUT"
