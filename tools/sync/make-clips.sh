#!/usr/bin/env bash
#
# make-clips.sh OUTDIR
#
# Sync test clips: 30 s of black with a white flash at every whole second and a
# 50 ms 1 kHz beep at the same instants, one file per codec x container.
# Render them through Resolve (render.py) and measure with measure.py.
set -euo pipefail
OUT="${1:?usage: $0 OUTDIR}"; mkdir -p "$OUT"; cd "$OUT"

beep="if(lt(mod(t\,1)\,0.05)\,0.8*sin(2*PI*1000*t)\,0)"
mk() {          # mk OUTFILE FPS SIZE VIDEO-ARGS... -- AUDIO-ARGS...
    local out="$1" fps="$2" size="$3"; shift 3
    local v=() a=(); while [ "$1" != -- ]; do v+=("$1"); shift; done; shift; a=("$@")
    ffmpeg -hide_banner -loglevel error -y \
        -f lavfi -i "color=c=black:s=$size:r=$fps:d=30" \
        -f lavfi -i "aevalsrc=$beep|$beep:s=48000:d=30" \
        -vf "drawbox=c=white:t=fill:enable='lt(mod(t,1),0.08)',format=yuv420p" \
        "${v[@]}" "${a[@]}" "$out"
    echo "  $out"
}

dvd=(-c:v mpeg2video -b:v 6M -maxrate 9M -bufsize 1835k -g 15 -aspect 16:9)
h264=(-c:v libx264 -preset veryfast -crf 23)

# DVD: MPEG-2 video in a program stream, with each DVD audio codec
mk dvd-ac3.vob   25 720x576 "${dvd[@]}" -- -c:a ac3 -b:a 192k -f dvd
mk dvd-mp2.vob   25 720x576 "${dvd[@]}" -- -c:a mp2 -b:a 224k -f dvd
mk dvd-lpcm.vob  25 720x576 "${dvd[@]}" -- -c:a pcm_dvd -f dvd
mk dvd-dts.vob   25 720x576 "${dvd[@]}" -- -c:a dca -strict -2 -b:a 768k -f dvd
mk dvd-mp2.mpg   25 720x576 "${dvd[@]}" -- -c:a mp2 -b:a 224k -f mpeg
mk dvd-ac3.mpg   25 720x576 "${dvd[@]}" -- -c:a ac3 -b:a 192k -f vob
# MPEG-2 video / DVD audio in other containers
mk mpeg2-ac3.mkv 25 720x576 "${dvd[@]}" -- -c:a ac3 -b:a 192k
mk mpeg2-mp2.mkv 25 720x576 "${dvd[@]}" -- -c:a mp2 -b:a 224k
mk mpeg2-ac3.mp4 25 720x576 "${dvd[@]}" -- -c:a ac3 -b:a 192k
mk mpeg2-mp2.mov 25 720x576 "${dvd[@]}" -- -c:a mp2 -b:a 224k
mk h264-mp2.mp4  25 720x576 "${h264[@]}" -- -c:a mp2 -b:a 224k
mk h264-mp2.mkv  25 720x576 "${h264[@]}" -- -c:a mp2 -b:a 224k
# controls that already worked
mk h264-aac.mp4  25 720x576 "${h264[@]}" -- -c:a aac -b:a 192k
mk h264-ac3.mkv  25 720x576 "${h264[@]}" -- -c:a ac3 -b:a 192k
