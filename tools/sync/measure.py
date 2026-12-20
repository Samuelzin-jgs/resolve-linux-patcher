"""Audio-vs-video offset of rendered make-clips.sh clips.

    python3 tools/sync/measure.py FILE.mov...

Finds the frame where each white flash starts and the sample where each beep
starts, pairs them, and prints the offset (audio minus video, ms; positive =
audio late).  Needs ffmpeg/ffprobe.
"""
import array
import subprocess
import sys


def run(*cmd):
    return subprocess.run(cmd, capture_output=True, check=True).stdout


def flashes(f):
    num, den = run("ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
                   "stream=r_frame_rate", "-of", "csv=p=0", f).decode().strip().split("/")
    fps = int(num) / int(den or 1)
    raw = run("ffmpeg", "-v", "error", "-i", f, "-vf", "scale=16:16,format=gray",
              "-f", "rawvideo", "-")
    lit = [sum(raw[i:i + 256]) / 256 > 128 for i in range(0, len(raw), 256)]
    return [i / fps for i, on in enumerate(lit) if on and (i == 0 or not lit[i - 1])]


def beeps(f):
    raw = run("ffmpeg", "-v", "error", "-i", f, "-ac", "1", "-ar", "48000",
              "-f", "s16le", "-")
    a = array.array("h")
    a.frombytes(raw)
    out, last = [], -10 ** 9
    for i, x in enumerate(a):
        if abs(x) > 3000:
            if i - last > 24000:
                out.append(i / 48000)
            last = i
    return out, len(a) / 48000


def pairs(fl, be):
    return [(b - v) * 1000 for v in fl for b in be if abs(b - v) < 0.4]


def main():
    for f in sys.argv[1:]:
        fl = flashes(f)
        be, dur = beeps(f)
        d = pairs(fl, be)
        name = f.rsplit("/", 1)[-1]
        if not d:
            print(f"{name:34} flashes={len(fl)} beeps={len(be)}  NO AUDIO PAIRS")
            continue
        print(f"{name:34} flashes={len(fl)} beeps={len(be)} audio={dur:.2f}s  "
              f"offset ms: first={d[0]:+.1f} mid={d[len(d) // 2]:+.1f} last={d[-1]:+.1f}")


if __name__ == "__main__":
    assert [round(x, 3) for x in pairs([1.0, 2.0], [1.01, 2.5])] == [10.0]
    main()
