# Resolve 21.2.1: port, Opus in Matroska, AC-3, CodecDelay

This document covers what this repository adds on top of the upstream AAC
patcher. Addresses are from **DaVinci Resolve Studio 21.2.1** (`bin/resolve`,
unpatched); the patcher never uses them directly — every site is found by a
byte signature in `aacpatch/sites.py` and checked with capstone in
`aacpatch/additive.py`.

All of it lives in a second trampoline, `src/trampoline/opusadd.c`
(`vendor/opusadd`), so the upstream `aacadd` trampoline is unchanged.

## 1. Porting the AAC patch to 21.2.1

The only site that moved is **gate 1** (the QuickTime fourcc dispatch): the
compiler now keeps the fourcc in `r12d`. The `gate1_dispatch` signature
wildcards the register byte and `cmp_imm_reg()` reads the register back out of
the instruction (upstream PR #3). Everything else matched as-is.

## 2. Opus in Matroska / WebM (`A_OPUS`)

Resolve 21.2.1 has a native Opus decoder (it reads Opus in MP4: constructor at
`0x617b210`, object size `0x120`, configured from an ISO-BMFF `dOps` box), but
its Matroska reader drops `A_OPUS` tracks. Nine trampolines wire the one into
the other:

| Site | What it does |
|---|---|
| CodecID parser (`A_FLAC` arm's `jne`) | recognise `A_OPUS`, fill the track descriptor: codec type 8, channels from `OpusHead`, 32-bit float, 48 kHz, frames-per-packet **0** |
| `getCodecInfo` | report fourcc `opus` |
| codec cookie | convert Matroska `CodecPrivate` (`OpusHead`, little-endian) to `dOps` (big-endian) |
| dispatch gate (`cmp eax,7`) | let type 8 through |
| decoder constructor (`cmp eax,3`) | construct the native Opus decoder for type 8 |
| packet index | route type 8 through the per-packet (variable frame) index, like FLAC/MP3 |
| frame count | per-packet sample count from the Opus TOC byte (RFC 6716 §3.1) |
| display name | "Opus" (written as a libc++ short string directly — the binary's string assign at `0xf3ba40` is long-mode only and crashed Resolve on a short string) |
| block start | subtract `CodecDelay` (see §4) |

Frames-per-packet must be **0** (variable): 960 broke 60 ms Opus, and any fixed
value desyncs streams that change frame size.

## 3. AC-3

Stock 21.2.1 cannot play AC-3 in either container. Both were Resolve bugs
before any patch.

### Matroska (`A_AC3`): loud noise

The AC-3 header parser (`0x5e4dfe0`) fills channels, rate and frames per packet
but, unlike the MP3/AAC/FLAC parsers, never marks the descriptor as 32-bit float
(`+0x10 = 0x20`, `+0x18 = 1`). The FFmpeg AC-3 decoder outputs float, so the
float bit patterns were consumed as integers. `mkv_ac3_format` (at the shared
finalize) sets the format like the other codecs, and also switches AC-3 to the
variable-frame index: in the fixed-frame mode Resolve's 0.5 s seek pre-roll
lands before packet 0 and the first half second of the clip is lost. Samples per
block are counted from the AC-3 syncframes (1536 each, sizes from A/52 Table
5.18).

### MP4 / MOV (`ac-3`): silent

Two removals:

1. The QuickTime fourcc dispatch no longer has an `ac-3` case (it still has
   `.mp3`, `flac`, `alac`, `opus`, `lpcm`, `NONE`, …), so the decoder is never
   created. The patch redirects `ac-3` to the FFmpeg handler at the `'NONE'`
   compare right after gate 1 — the same additive `redirect()` as AAC.
2. The sample-entry parser's `ac-3` arm (`0x6279e9b`) records the fourcc only.
   The `.mp3` arm beside it sets bits `[trk+0x230] = 32` and the float flag
   (bit 0 of `[trk+0x21c]`). Without those the decoder is opened as 16-bit
   integer and `IOAudioFFMPEGCodec` refuses every planar-float frame ("Failed to
   decode the audio samples"). `qt_ac3_track` does what the `.mp3` arm does.

   It has to be done on the **track**: a first attempt that only changed the
   format requested from the decoder crashed Resolve (`memcpy` overrun), because
   the reader's buffers were still sized for 2-byte samples.

## 4. Matroska `CodecDelay`

Matroska block timestamps include the encoder's priming samples, and the
track's `CodecDelay` element (ns) says how many to drop: 6.5 ms for libopus,
5.3 ms for AC-3, ~23 ms for MP3 (as written by FFmpeg). Resolve parses it into
the track (`+0xd8`) but never applies it, so those tracks played late.
`mkv_opus_delay` shifts every block start back by it (falling back to Opus
`PreSkip`).

Resolve's native Opus decoder accepts the resulting negative first key, like an
MP4 edit list. The FFmpeg-backed path (AC-3, MP3) does not: its 0.5 s pre-roll
then swallows the clip start. For those, `mkv_opus_frames` keys the first packet
at 0 and shortens it by the delay instead, so every later packet keeps its exact
place. (Resolve places packets by the first key plus the running sample count,
so clamping the key alone just reintroduces the delay.)

AAC is already compensated elsewhere and is left alone.

## 5. How it was tested

- Test clips: 30 s, 30 fps video with a white flash at each whole second, and a
  50 ms 1 kHz beep at the same instants; one file per codec × container, made
  with FFmpeg. Also 5 s continuous tones to measure lost audio at the start.
- Resolve was driven through its scripting API (`fusionscript.so`): create a
  project at 30 fps, import, build a timeline, render ProRes 422 Proxy + PCM.
- The flash/beep offset was measured on the render, from the clip start and
  from a mid-clip start (frame 307).
- For the decoder side, an `LD_PRELOAD` tracer logged `avcodec_open2` /
  `send_packet` / `receive_frame`. Where Resolve exits under gdb, an e9patch
  probe trampoline that `fopen()`s its own log (Resolve swallows stderr) showed
  the arguments of the decoder's `setFormat(bits, rate, float)` per fourcc —
  that is what exposed the 16-bit AC-3 track.

Results on 21.2.1 (offset of audio vs. video):

| | start | mid-clip |
|---|---|---|
| AAC mp4 / mkv | 0 ms | 0 ms |
| Opus mkv / webm (10, 20, 60 ms frames) | 0 ms | 0 ms |
| AC-3 mkv 2.0 / 5.1 | 0 ms | 0 ms |
| AC-3 mp4 / mov 2.0 / 5.1 | +0.4 ms | +0.4 ms |
| MP3 mkv | 0 ms (first 23 ms silent) | 0 ms |
| MP3 / FLAC mp4, FLAC / PCM mkv | 0 ms | 0 ms |
