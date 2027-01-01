# resolve-linux-patcher

Fixes **audio decode in DaVinci Resolve Studio 21.x on Linux**: AAC, Opus,
AC-3 and DVD (MPEG-1/2) audio, in the containers Resolve should already read;
fixes H.264/H.265 NVIDIA export to MKV/MOV; and adds **WebM (VP9 + Opus)
export**.

Based on [josephg/resolve-aacfix] (AAC for MP4/MOV/MKV), extended to **Resolve
21.2.1** and to codecs that stock Resolve 21.2.1 gets wrong or does not read:

| Codec / container | Stock Resolve 21.2.1 | With this patch |
|---|---|---|
| AAC in `.mp4` / `.mov` / `.m4a` / `.mkv` | silent | plays, in sync |
| **Opus** in `.mkv` / `.webm` | not imported | plays, in sync (native Opus decoder) |
| **AC-3** in `.mkv` / `.webm` | loud noise | plays, in sync (2.0 and 5.1) |
| **AC-3** in `.mp4` / `.mov` | silent | plays, in sync (2.0 and 5.1) |
| MP3 in `.mkv` | +23 ms late | in sync (Matroska `CodecDelay` honoured) |
| **MPEG-1/2 audio (MP2, DVD)** in `.mov` / `.mp4` | "Linear PCM" noise | plays, in sync |
| **MPEG-1/2 audio (MP2, DVD)** in `.mkv` | not imported | plays, in sync |
| **H.266/VVC**, **LCEVC**, **MPEG-H 3D Audio** in `.mp4` | not imported / silent | plays, after [building one library](#h266-lcevc-and-mpeg-h-experimental) |
| **SVG** (`.svg`) | not imported | still image with transparency |

Export:

| Deliver page | Stock Resolve 21.2.1 | With this patch |
|---|---|---|
| H.264 / H.265 **NVIDIA** in **MKV** / **MOV** | fails ~40 frames in: "Failed to write the video frame" | renders, in sync |
| **WebM** — VP9 video + Opus audio | not offered | new format (plugin), in sync |

Sync was measured by rendering flash + beep test clips through Resolve, from the
clip start and from mid-clip: every case above lands within 0.5 ms.

## Install

Close Resolve, then run:

```sh
curl -fsSL https://github.com/Samuelzin-jgs/resolve-linux-patcher/releases/latest/download/install.sh | bash
```

The installer (English or Portuguese, from your locale):

1. checks that `python3`, `binutils` and `curl` are present and finds Resolve
   in `/opt/resolve` (`--root DIR` for elsewhere);
2. downloads the latest release and verifies its SHA-256 before unpacking;
3. waits for you to close Resolve if it is open, then patches it — a minute or
   so; `sudo` is used only if Resolve is owned by root;
4. offers to **re-apply the patch automatically after Resolve updates**: a
   small systemd path unit notices when an update replaces `bin/resolve`,
   waits for the update to finish, and patches again (with a desktop
   notification). The kept originals are refreshed to the new version, so
   uninstalling later restores the *updated* Resolve.

Useful afterwards:

```sh
~/.local/share/resolve-linux-patcher/current/install.sh --status
~/.local/share/resolve-linux-patcher/current/install.sh --uninstall
```

(`/usr/local/lib/resolve-linux-patcher/current/install.sh` when Resolve is
root-owned.) Options: `--yes` (no questions), `--no-auto` (no watcher),
`--version v0.2.0`, `--root DIR`.

Prefer not to pipe into bash? Download the tarball from
[Releases](../../releases), check it against its `.sha256`, unpack it and run
`./install.sh`. The lower-level `./aac-fix install|uninstall|status` from
upstream still works too.

> **Almost all of this work — the reverse engineering, the binary patches, the
> tooling, and these docs — was done by Claude** (Anthropic's Claude Code), in
> the original project and in this extension. The reasoning is written down in
> [`docs/`](docs/); the Opus / AC-3 / 21.2 work is in
> [`docs/opus-ac3-21.2.md`](docs/opus-ac3-21.2.md).

---

## What it does

AAC is blocked in two places, and lifting either one alone achieves nothing:

1. **`bin/resolve`** never asks for AAC. Eight [e9patch] trampolines un-gate the
   `aac ` fourcc and AAC codec-id paths for QuickTime (`.mp4`/`.mov`/`.m4a`) and
   Matroska, and route them to FFmpeg. A second trampoline set
   (`src/trampoline/opusadd.c`, plus two more `redirect()` sites; twelve in all) adds Opus in Matroska, repairs
   AC-3 in Matroska and QuickTime, and applies Matroska `CodecDelay`.
2. **`libs/libav*.so`** — Blackmagic's bundled FFmpeg has the AAC decoder
   compiled *out*. Four drop-in replacements with identical sonames put it back.

`aac-fix status` reports both, and warns about the half-installed case, because
"binary patched, libs not" fails silently as no audio.

**Every binary change is purely additive.** Each trampoline acts only for the
codec it fixes and otherwise lets the original instruction run untouched. No
existing instruction is rewritten. AC-3, FLAC, ALAC, MP3, PCM, the `NONE` fourcc
and Blackmagic's AV3A / "Audio Vivid" demuxer all keep working, and `uninstall`
restores the original binary byte-for-byte.

Patch sites are found by **version-independent byte signatures**, not hardcoded
offsets. On a build it does not recognise, the patcher refuses cleanly and writes
nothing.

## Caveats

Please read these before installing.

- **Studio only.** Built and tested against DaVinci Resolve **Studio**. The free
  version has not been tested at all.
- **Resolve 21 only.** The AAC patch was validated upstream on 21.0.0, 21.0.3
  and 21.0.4. This repository was developed and tested end to end on
  **21.2.1** (Studio); the Opus / AC-3 sites were only located on 21.2.1.
  Because sites are located by signature, other 21.x releases *may* work.
  **If the patcher refuses, or something misbehaves, please [file an
  issue](../../issues)** with your exact Resolve version and the output of
  `./aac-fix status`. A refusal is a broken feature, not a broken install: it
  writes nothing.
- **Linux, x86-64 only.**
- **Works:** `.mp4`, `.mov`, `.m4a`, and `.mkv`/`.webm` **that contain a video
  track**. LC-AAC and HE-AAC; Opus (via Resolve's own Opus decoder; tested in
  stereo with 10/20/60 ms frames); AC-3 2.0 and 5.1.
- **Not tested:** E-AC-3 (`ec-3`/`A_EAC3`), DTS, Vorbis.
- **MP3 in MKV:** synced, but the first ~23 ms of the clip are the encoder's
  priming silence.
- To leave a part out: `./aac-patch-tree --no-opus` / `--no-ac3` / `--no-dvd` /
  `--no-webm` / `--no-dtv` / `--no-svg`.
- **SVG:** drawn when the clip is opened, with the longest side at 3840 pixels, so
  zooming far in is not sharp; no animation, no `.svgz`, and images linked from
  other files are left out (embedded ones are fine). Clip Attributes shows it as
  WebP. Install `rsvg-convert` (package `librsvg` on Arch, `librsvg2-bin` on
  Debian/Ubuntu, `librsvg2-tools` on Fedora): without it Resolve's own Qt draws the
  file, and ignores clip paths, masks and filters.
- **WebM export:** Format → WebM, Codec → VP9 (constant quality or target bit
  rate, speed 0–8), audio → Opus (32–510 kb/s). 8-bit 4:2:0, Opus mono or stereo
  at 48 kHz only. VP9 is offered only in WebM: Resolve's own MP4/MOV writers leave
  the VP9 configuration box empty and its MKV writer refuses plugin codecs.
- **Not supported yet:** `.vob` import (Resolve rejects the extension before
  opening the file — remux to `.mkv`/`.mov` first). MPEG-2 *video* in `.mkv`
  (`V_MPEG2`) now imports, through the same decoder as MPEG-2 in `.mov`.
- **Does not work:** raw `.aac` (ADTS), `.ts`, `.flv`, `.latm`, MXF. These use
  other decoder classes inside Resolve that have not been analysed. See
  [`docs/further-work.md`](docs/further-work.md) — the groundwork makes them much
  cheaper than the first one was.
- **Audio-only MKV is silent — and that is a pre-existing Resolve bug, not this
  patch.** An MKV with no video track plays no audio in Resolve *for any codec*:
  it reproduces with native FLAC, AC-3 and MP3 audio-only MKVs, which Resolve
  supports and which this patch does not touch. It remains true for AAC. Put a
  video track in the file, or use another container.
- **HE-AAC sample rate:** only *explicit* SBR/PS signalling is handled. Implicit
  SBR and the AOT=31 escape will report the base sample rate.
- **Close Resolve before installing or uninstalling.** Writing a running binary
  fails with `ETXTBSY`.
- **No warranty.** This modifies a large proprietary binary in place. It keeps a
  verified backup and refuses to restore a corrupt one, but you should be able to
  reinstall Resolve if you need to.

## H.266, LCEVC and MPEG-H (experimental)

For Brazil's DTV+ (TV 3.0) recordings and similar MP4 files: VVC video, the LCEVC
enhancement layer (1080p base to 2160p 10-bit PQ, applied on the GPU through
Vulkan) and MPEG-H 3D Audio. Only tested on 21.2.1, with two such recordings.

Releases do not include the decoder library, because Fraunhofer's MPEG-H decoder
cannot be redistributed in an FFmpeg build. Build it once, on the machine that
will use it (needs git, cmake, make, gcc, g++, nasm and pkg-config), then install again:

```sh
scripts/dev-setup.sh dtv      # writes prebuilt/dtv/lib
sudo ./aac-fix install
```

- MPEG-H 5.1.4 imports as **one** 5.1.4 track; 5.1 and 7.1.4 are mapped the same
  way but have not been tested. The channel count is read from the start of the
  file, so a programme that later switches to stereo stays 5.1.4 with the other
  channels silent. A clip imported before this keeps its old mapping: remove it
  from the media pool and import it again.
- `RLP_LCEVC=vulkan|cpu|off` picks how LCEVC is applied, and `RLP_DTV_LOG=file`
  writes a log.

**New HDR project.** *Workspace > Scripts > New HDR MPEG-H project* creates a
2160p59.94 Rec.2020 PQ (1000 nit) project whose timeline track and bus are MPEG-H
5.1+4H, and turns on Rec.709 as the CIE scope's additional gamut. That last one is
part of Resolve's UI layout, so it applies to every project.

**HDR viewer on KDE.** Resolve's viewer is SDR on Linux. `src/kwin-hdr/setup.sh
install` (offered by `install.sh`) adds a KWin effect that shows it in real HDR.
It acts only on projects with "HDR" in their name; the others stay as they are.
It finds the viewer by position, so it works only with Resolve maximized on a
1920x1080 screen at 100 % scale, in the default layout of the Cut, Edit, Color and
Deliver pages. `setup.sh remove` takes it out.

## VapourSynth effects (experimental)

`src/vsofx` is an OpenFX plugin that runs VapourSynth filters inside Resolve:
**QTGMC Deinterlace** (all presets, field order auto/TFF/BFF), **NNEDI3 Upscale**
(1.5x–4x, quality presets) and one effect per filter found in your VapourSynth
install (it was built against [Hybrid]'s set). It is not in the installer yet:
build it with `make -C src/vsofx`, copy `build/rlp_vapoursynth.ofx.bundle` to
`/usr/OFX/Plugins/`, and put the VapourSynth plugins and scripts under
`~/.local/share/resolve-linux-patcher/vapoursynth/` (`site/vapoursynth/plugins`,
`vsscripts`). The VapourSynth workers (not Resolve) share a memory limit, 4 GB
by default: set it with any effect's **VapourSynth memory (GB)** control. It is a
systemd user slice, `rlp-vs.slice` (MemoryHigh: above it VapourSynth is slowed, not killed; no swap,
since braking into swap fills it and systemd-oomd then kills Resolve). VapourSynth's frame cache gets a
quarter of it and the frames worked on ahead another quarter; effects in use share the limit.

For QTGMC the effect must see the untouched fields:
- untick **Clip Attributes → Enable Deinterlacing** (Resolve turns it on for
  interlaced clips and deinterlaces before any effect);
- on the Edit page set the clip's **Scaling** to **Crop** (otherwise Resolve
  resizes to the timeline first and the fields are blended), then upscale with
  NNEDI3 after QTGMC;
- on the Fusion page the comp runs once per clip frame, so QTGMC gives
  same-rate output there; double rate needs the Edit page and a timeline at
  twice the clip's frame rate.

[Hybrid]: https://www.selur.de/

## Licensing

AAC and AC-3 were removed from a shipping product for **licensing, not
technical, reasons**. This is interoperability work on a binary you have already
installed on your own machine. Whether re-enabling these codecs is appropriate
for a given use — especially for distributed output — is a licensing question,
and it is out of scope here.

The FFmpeg libraries are a plain LGPL build using FFmpeg's own native AAC
decoder: no `--enable-gpl`, no `--enable-nonfree`, no external codec libraries.

## Building a patched `.deb`

On Debian/Ubuntu/Mint you can build a patched package straight from Blackmagic's
`.run` installer, so the fix survives reinstalls:

```sh
./aac-fix build-deb DaVinci_Resolve_Studio_21.0.4_Linux.run
```

This wraps [makeresolvedeb] unmodified (downloaded pinned and SHA-256 verified).
Needs `fakeroot`, `dpkg-deb`, `curl`, and roughly 8 GB of free disk.

## Building from source

```sh
git clone https://github.com/Samuelzin-jgs/resolve-linux-patcher && cd resolve-linux-patcher
scripts/dev-setup.sh          # e9patch + trampoline, capstone/pyelftools, FFmpeg
sudo ./aac-fix install
```

The FFmpeg build targets **glibc 2.28** whatever you build it on: Resolve's own
binary references at most `GLIBC_2.27`, and Blackmagic's supported baseline for
Resolve 21 is Rocky Linux 8 (glibc 2.28). Libraries built on a current distro
reference `GLIBC_2.35` and would install fine and then fail to load on a machine
where Resolve runs perfectly well. So `build-ffmpeg.sh` runs the compile inside a
`rockylinux:8` container unless the host is already that old, then verifies the
glibc floor of what it produced and fails if it is too high — locally and in CI
alike. That needs `docker` or `podman`; see
[`docs/ffmpeg-libs.md`](docs/ffmpeg-libs.md#targeting-glibc-228).

## Documentation

| | |
|---|---|
| [`docs/opus-ac3-21.2.md`](docs/opus-ac3-21.2.md) | this fork: Resolve 21.2.1 port, Opus in Matroska, the AC-3 fixes, `CodecDelay`, and how they were tested |
| [`docs/reverse-engineering.md`](docs/reverse-engineering.md) | how AAC was removed and how each removal was found and undone — the QuickTime and Matroska paths in detail |
| [`docs/further-work.md`](docs/further-work.md) | how to continue: the macOS binary as an answer key, the methods that worked, the mistakes that cost days, and concrete starting points for `.aac`/`.ts` |
| [`docs/tooling.md`](docs/tooling.md) | the tracer, the coverage differ, the gdb scripts and the `.text` scanners |
| [`docs/ffmpeg-libs.md`](docs/ffmpeg-libs.md) | Blackmagic's recovered configure line, soname matching, the AV3A backport |
| [`docs/packaging.md`](docs/packaging.md) | the installer's safety properties, `build-deb`, release layout |
| [`docs/notes/`](docs/notes/) | the original unedited session notes, dead ends included |

## Credits

- [josephg/resolve-aacfix] by Seph Gentle — the AAC patcher this is built on,
  including its installer, signature engine and tooling. The 21.2 `gate1` fix
  follows its PR #3.
- [e9patch] by Gregory J. Duck et al. — the trampoline rewriter that makes a
  purely-additive patch of a 653 MB stripped non-PIE binary possible at all.
- [makeresolvedeb] by Daniel Tufvesson.
- [FFmpeg](https://ffmpeg.org).
- The AV3A demuxer backport, © 2024 Shuai Liu, via OpenHarmony's FFmpeg fork.
- Schulte, Brown & Folts, *A Broad Comparative Evaluation of x86-64 Binary
  Rewriters*, CSET 2022 ([doi](https://doi.org/10.1145/3546096.3546112)) — the
  evidence behind choosing a purely-additive trampoline approach.

Licenses and exact pinned sources: [`THIRD-PARTY.md`](THIRD-PARTY.md).
This project's own code is MIT ([`LICENSE`](LICENSE)).

Nothing here contains any part of DaVinci Resolve. It patches a copy you already
have.

[josephg/resolve-aacfix]: https://github.com/josephg/resolve-aacfix
[e9patch]: https://github.com/GJDuck/e9patch
[makeresolvedeb]: https://www.danieltufvesson.com/makeresolvedeb
