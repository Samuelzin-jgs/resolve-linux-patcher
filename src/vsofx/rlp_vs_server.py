#!/usr/bin/env python3
"""VapourSynth worker for the resolve-linux-patcher OpenFX plugin.

The plugin starts one of these per effect instance and talks to it over
stdin/stdout.  Every message is a 1-byte tag, a little-endian u64 length and a
payload:

  plugin -> worker   C json   (re)configure the pipeline
                     R i64    render output frame n
                     F data   source frame asked for by N (planar RGB float32,
                              top row first), or empty if the host had none
  worker -> plugin   N i64    I need source frame k (may come while
                              configuring too: some filters peek at frame 0)
                     K        configured
                     O data   the rendered frame, planar RGB float32
                     E text   error

Source frames are pulled lazily from the host, so QTGMC's temporal radius
needs no guessing, and VapourSynth's own cache keeps them between renders.
"""
import json
import os
import queue
import struct
import sys
import threading

import numpy as np

RUNTIME = os.environ.get('RLP_VS_DIR') or os.path.expanduser(
    '~/.local/share/resolve-linux-patcher/vapoursynth')
PLUGINS = os.path.join(RUNTIME, 'site', 'vapoursynth', 'plugins')
SCRIPTS = os.path.join(RUNTIME, 'vsscripts')
# Hybrid's plugin tree (manifests, per-CPU builds, sub-folders) loads as-is
# when it is an autoload dir; read when the core is created.
os.environ['VAPOURSYNTH_EXTRA_PLUGIN_PATH'] = PLUGINS
sys.path.insert(0, SCRIPTS)

import vapoursynth as vs  # noqa: E402

# Dump frames in and out while this directory exists (debugging only).
DEBUG = os.path.expanduser('~/.cache/rlp-vs-debug')
DEBUG = DEBUG if os.path.isdir(DEBUG) else None

core = vs.core
_in = sys.stdin.buffer
IDLE_S = float(os.environ.get('RLP_VS_IDLE_S', '60'))
_out = sys.stdout.buffer
# Keep VapourSynth's chatter out of the protocol stream.
sys.stdout = sys.stderr
_wlock = threading.Lock()     # one message at a time on stdout
_pull_lock = threading.Lock()  # frame requests answered in order
_frames = queue.Queue()        # 'F' replies, for pull()
_msgs = queue.Queue()          # everything else, for main()

PRESETS = ('Placebo', 'Very Slow', 'Slower', 'Slow', 'Medium', 'Fast', 'Faster',
           'Very Fast', 'Super Fast', 'Ultra Fast', 'Draft')


def send(tag, payload=b''):
    with _wlock:
        _out.write(tag + struct.pack('<Q', len(payload)))
        _out.write(payload)
        _out.flush()


def send_frame(f):
    """An RGBS frame as 'O', its planes written as they are (no joined copy)."""
    planes = [np.ascontiguousarray(np.asarray(f[p])) for p in range(3)]
    with _wlock:
        _out.write(b'O' + struct.pack('<Q', sum(a.nbytes for a in planes)))
        for a in planes:
            _out.write(memoryview(a).cast('B'))
        _out.flush()


def reader():
    """Route the plugin's messages: frames to pull(), the rest to main(); None at EOF."""
    while True:
        try:
            hdr = _in.read(9)
            n = struct.unpack('<Q', hdr[1:])[0] if len(hdr) == 9 else 0
            data = _in.read(n) if len(hdr) == 9 else b''
        except OSError:  # the host went away
            hdr = data = b''
            n = 1
        if len(hdr) < 9 or len(data) < n:
            _msgs.put(None)
            _frames.put((b'', b''))
            return
        (_frames if hdr[:1] == b'F' else _msgs).put((hdr[:1], data))


# ------------------------------------------------------------------ catalog
# Plugin namespaces that are sources, analysis, subtitles, or only useful
# wired to other clips (motion vectors); their scripts wrap them instead.
SKIP_NS = {'std', 'resize', 'resize2', 'text', 'sub', 'assrender', 'scxvid', 'scd', 'iscombed',
           'vfrtocfr', 'remap', 'mpls', 'd2v', 'bs', 'ffms2', 'lsmas', 'mv', 'mvgpu', 'mvu',
           'svp1', 'svp2', 'atools'}
# Script modules that analyse, preview or hold helpers rather than filter.
SKIP_MOD = {'detectissues', 'CPreview', 'helpers', 'audioscope', 'animate', 'clipinspect',
            'validate', 'interlaceAnalysis', 'misc', 'masked'}
FORMATS = ('YUV444P16', 'YUV420P16', 'YUV444P8', 'YUV420P8', 'YUV444PS', 'RGB48', 'RGBS', 'GRAY16')


def _tsv(v):
    return str(v).replace('\t', ' ').replace('\n', ' ')


def catalog():
    """Yield (id, label, group, hint, args); args = [(name, type, default, required)].
    type: int / float / bool / str (typed control) or expr (Python literal, empty = default)."""
    import importlib
    import inspect
    for plug in sorted(core.plugins(), key=lambda p: p.namespace):
        if plug.namespace in SKIP_NS:
            continue
        for fn in plug.functions():
            parts = [a.split(':') for a in fn.signature.split(';') if a]
            if not parts or parts[0][1] != 'vnode' or 'vnode' not in getattr(fn, 'return_signature', 'vnode'):
                continue
            args, ok = [], True
            for a in parts[1:]:
                name, typ, opt = a[0], a[1], 'opt' in a[2:]
                if typ.rstrip('[]') in ('vnode', 'anode', 'vframe', 'aframe', 'func'):
                    if not opt:
                        ok = False
                    continue
                if not opt and typ in ('int', 'float', 'data'):
                    args.append((name, {'data': 'str'}.get(typ, typ), '' if typ == 'data' else 0, True))
                elif opt and typ in ('int', 'float'):
                    # slider; the plugin sends it only once the user moves it
                    args.append((name, 'o' + typ, 0, False))
                else:
                    args.append((name, 'expr', '', not opt))
            if ok:
                yield (f'p.{plug.namespace}.{fn.name}', fn.name,
                       f'VapourSynth/{plug.namespace}', plug.name, args)
    for m in sorted(os.listdir(SCRIPTS)):
        if not m.endswith('.py') or m[:-3] in SKIP_MOD:
            continue
        try:
            mod = importlib.import_module(m[:-3])
        except Exception as e:
            print(f'rlp-vs: catalog skips {m}: {e}', file=sys.stderr)
            continue
        for name, fn in inspect.getmembers(mod, inspect.isfunction):
            if fn.__module__ != mod.__name__ or name.startswith('_'):
                continue
            try:
                ps = list(inspect.signature(fn).parameters.values())
            except (TypeError, ValueError):
                continue
            if not ps or ps[0].name.lower() not in ('clip', 'src', 'input', 'c', 'source', 'video', 'inclip'):
                continue
            args = []
            for p in ps[1:]:
                if p.kind in (p.VAR_POSITIONAL, p.VAR_KEYWORD):
                    continue
                d = p.default
                if d is p.empty:
                    args.append((p.name, 'expr', '', True))
                elif isinstance(d, bool):
                    args.append((p.name, 'bool', int(d), False))
                elif isinstance(d, int):
                    args.append((p.name, 'int', d, False))
                elif isinstance(d, float):
                    args.append((p.name, 'float', d, False))
                elif isinstance(d, str):
                    args.append((p.name, 'str', d, False))
                elif isinstance(d, vs.VideoNode):
                    continue
                else:
                    args.append((p.name, 'expr', '' if d is None else repr(d), False))
            doc = (inspect.getdoc(fn) or '').split('\n')[0]
            yield (f's.{m[:-3]}.{name}', name, f'VapourSynth Scripts/{m[:-3]}', doc, args)


def write_catalog(path):
    tmp = path + '.tmp'
    n = 0
    with open(tmp, 'w') as f:
        for fid, label, group, hint, args in catalog():
            f.write('\t'.join(['E', fid, label, group, _tsv(hint)]) + '\n')
            for a in args:
                f.write('\t'.join(['A', a[0], a[1], _tsv(a[2]), '1' if a[3] else '0']) + '\n')
            n += 1
    os.replace(tmp, path)
    print(f'rlp-vs: catalog of {n} filters written to {path}', file=sys.stderr)


def resolve_filter(fid):
    kind, ns, name = fid.split('.', 2)
    if kind == 'p':
        return getattr(getattr(core, ns), name)
    import importlib
    return getattr(importlib.import_module(ns), name)


def parse_args(args):
    import ast
    out = {}
    for name, (typ, val) in args.items():
        if typ != 'expr':
            out[name] = bool(val) if typ == 'bool' else val
            continue
        val = val.strip()
        if not val:
            continue
        try:
            out[name] = ast.literal_eval(val)
        except (ValueError, SyntaxError):
            out[name] = val  # a bare word: pass it as a string
    return out


def place(clip, cfg):
    """Put a filtered RGBS clip back on the output canvas."""
    W, H = cfg['out_w'], cfg['out_h']
    if (clip.width, clip.height) == (W, H):
        return clip
    if (clip.width, clip.height) == (cfg['src_w'], cfg['src_h']):
        x, y = cfg['rect_x'], cfg['rect_y']
    else:  # the filter changed the size: fit it, centred
        k = min(W / clip.width, H / clip.height, 1.0)
        w, h = max(2, round(clip.width * k) & ~1), max(2, round(clip.height * k) & ~1)
        if (w, h) != (clip.width, clip.height):
            clip = core.resize.Spline36(clip, w, h)
        x, y = (W - w) // 2, (H - h) // 2
    return core.std.AddBorders(clip, x, W - clip.width - x, y, H - clip.height - y)


# znedi3 (nsize, nns, qual) per Quality choice: Fast, Normal, High, Maximum
NNEDI3_QUALITY = [(3, 0, 1), (0, 1, 1), (0, 3, 1), (0, 4, 2)]


def rpow2(clip, factor, w, h, quality):
    """NNEDI3 enlargement by 2 or 4 (4:4:4 input), as Hybrid's nnedi3_rpow2
    does it: double both axes per pass, then undo the half-pixel shift while
    resizing to the target w x h (which also applies the display aspect)."""
    nsize, nns, qual = NNEDI3_QUALITY[quality]
    for i in range(factor.bit_length() - 1):
        field = 1 if i == 0 else 0
        for _ in range(2):
            clip = core.znedi3.nnedi3(clip, field=field, dh=True, nsize=nsize, nns=nns, qual=qual).std.Transpose()
    return core.resize.Spline36(clip, w, h, src_left=-0.5, src_top=-0.5)


def native_lines(cfg, sw, sh):
    """The source's own line count when Resolve has scaled the clip to the
    timeline (Scaling other than Crop); 0 if the picture is already native."""
    lines = cfg.get('lines', 0)
    if lines:
        return lines if sh > lines else 0
    if sh <= 1088:  # no interlaced format is taller
        return 0
    if sw / sh >= 1.6:
        return 1080
    fps = cfg['fps_num'] / cfg['fps_den']
    return 576 if round(fps) in (25, 50) else 480


def input_lines(cfg):
    """Rows the plugin sends: the native ones only when Resolve enlarged the
    picture. Down by point sampling keeps ~95% of the field structure (the other
    line of each pair is the other field; averaging lines would mix them), and
    picking those rows in the plugin saves moving the whole enlarged frame."""
    if cfg['mode'] not in ('qtgmc', 'nnedi3'):
        return 0
    return native_lines(cfg, cfg['src_w'], cfg['src_h'])


def to_format(clip, name):
    fmt = getattr(vs, name)
    if fmt in (vs.RGB48, vs.RGBS):
        return core.resize.Point(clip, format=fmt)
    return core.resize.Point(clip, format=fmt, matrix_s='709', range_s='limited')


def build_generic(cfg, clip):
    fn, args = resolve_filter(cfg['filter']), parse_args(cfg['args'])
    # Many filters take only some formats (BM3D wants float, old ones 8-bit);
    # fall back through the usual ones before giving up.
    tried, err = [], None
    for name in (cfg['format'], 'YUV444PS', 'YUV444P8', 'YUV420P8', 'YUV420P16'):
        if name in tried:
            continue
        tried.append(name)
        try:
            out = fn(to_format(clip, name), **args)
            break
        except vs.Error as e:
            err = err or e
    else:
        raise err
    clip = out
    if not isinstance(clip, vs.VideoNode):
        raise RuntimeError('the filter did not return a video clip')
    if clip.format.color_family == vs.RGB:
        clip = core.resize.Point(clip, format=vs.RGBS)
    else:
        clip = core.resize.Point(clip, format=vs.RGBS, matrix_in_s='709', range_in_s='limited')
    # shortcut: frame n out is frame n in; filters that change the frame count
    # or rate (decimate, bob) are not remapped, add a mapping if one is needed.
    return place(clip, cfg)


def build(cfg, nh):
    sw, sh = cfg['src_w'], cfg['src_h']
    ih = nh or sh  # rows that arrive: the plugin keeps only the native ones
    blank = core.std.BlankClip(format=vs.RGBS, width=sw, height=ih, length=cfg['frames'],
                               fpsnum=cfg['fps_num'], fpsden=cfg['fps_den'])

    def pull(n, f):
        with _pull_lock:
            send(b'N', struct.pack('<q', n))
            tag, data = _frames.get()
        fout = f.copy()
        if tag == b'F' and len(data) == 3 * sw * ih * 4:
            planes = np.frombuffer(data, np.float32).reshape(3, ih, sw)
            if DEBUG:
                np.save(os.path.join(DEBUG, f'in{n:05d}.npy'), planes)
            for p in range(3):
                np.asarray(fout[p])[:] = planes[p]
        return fout

    clip = core.std.ModifyFrame(blank, blank, pull)
    if cfg['mode'] == 'filter':
        return build_generic(cfg, clip)
    if cfg['mode'] == 'ycdelay':
        # Move the chroma against the luma; float YUV so subpixel shifts don't clip.
        y, u, v = core.std.SplitPlanes(core.resize.Point(clip, format=vs.YUV444PS, matrix_s='709'))
        u, v = (core.resize.Spline36(c, src_left=-cfg['dx'], src_top=-cfg['dy']) for c in (u, v))
        clip = core.std.ShufflePlanes([y, u, v], [0, 0, 0], vs.YUV)
        return place(core.resize.Point(clip, format=vs.RGBS, matrix_in_s='709'), cfg)
    if nh:  # across with Spline36 to the native width
        clip = core.resize.Spline36(clip, max(2, round(sw * nh / sh) & ~1), nh)
    clip = core.resize.Point(clip, format=vs.YUV444P16, matrix_s='709', range_s='limited')

    if cfg['mode'] == 'qtgmc':
        import qtgmc
        clip = core.std.SetFieldBased(clip, 2 if cfg['tff'] else 1)
        clip = qtgmc.QTGMC(clip, Preset=PRESETS[cfg['preset']], TFF=cfg['tff'],
                           FPSDivisor=2 if cfg['rate'] == 'single' else 1)
        clip = core.std.SetFieldBased(clip, 0)
        f = cfg.get('nnfactor', 0)
        if cfg.get('nnedi3') and f:  # the source's own size times 2 or 4; place() centres it
            clip = rpow2(clip, f, clip.width * f, clip.height * f, cfg['quality'])
        elif cfg.get('nnedi3') and nh:  # back to the timeline size, enlarged by NNEDI3
            clip = rpow2(clip, 2 if sh <= 2 * nh else 4, sw, sh, cfg['quality'])
        elif nh:  # back to the size the picture has on the timeline
            clip = core.resize.Spline36(clip, sw, sh)
    elif cfg['mode'] == 'nnedi3' and nh:  # already enlarged by Resolve: redo it with NNEDI3
        clip = rpow2(clip, 2 if sh <= 2 * nh else 4, sw, sh, cfg['quality'])
    elif cfg['mode'] == 'nnedi3':
        k = cfg['factor']  # 1.5 / 3: double to the next power of two, then resize down
        h = round(sh * k) & ~1
        dar = {'4:3': 4 / 3, '16:9': 16 / 9}.get(cfg['aspect'])
        w = (round(h * dar) if dar else round(sw * k)) & ~1
        clip = rpow2(clip, 2 if k <= 2 else 4, w, h, cfg['quality'])
    else:
        raise RuntimeError(f"unknown mode {cfg['mode']}")
    clip = core.resize.Point(clip, format=vs.RGBS, matrix_in_s='709', range_in_s='limited')
    return place(clip, cfg)


def main():
    if len(sys.argv) == 3 and sys.argv[1] == '--catalog':
        write_catalog(sys.argv[2])
        return
    if not os.path.isdir(PLUGINS) or not os.path.isdir(SCRIPTS):
        send(b'E', f'VapourSynth filters not found in {RUNTIME}'.encode())
    threading.Thread(target=reader, daemon=True).start()
    node = None
    ahead = {}  # frame -> future: the next frames, worked on in parallel while the host shows this one
    last = -1
    while True:
        # Idle a minute (or the plugin gone): quit and free the memory; the
        # plugin starts a new worker when needed. Frames still being pulled
        # would hold a normal exit, hence _exit.
        try:
            msg = _msgs.get(timeout=IDLE_S)
        except queue.Empty:
            msg = None
        if msg is None:
            os._exit(0)
        tag, data = msg
        try:
            if tag == b'C':
                node = None
                ahead = {}
                print(f'rlp-vs: configure {data.decode()}', file=sys.stderr)
                cfg = json.loads(data)
                # A quarter of the budget for the cache, a quarter for frames worked
                # on ahead; the rest is headroom (several effects share the budget).
                core.max_cache_size = max(256, cfg.get('mem_gb', 4) * 256)
                nh = input_lines(cfg)
                send(b'L', struct.pack('<q', nh))  # before build: it already pulls frames
                node = build(cfg, nh)
                # As many frames ahead as a quarter of the memory budget holds, at most 4.
                depth = max(1, min(4, cfg.get('mem_gb', 4) * 2**28 // (12 * cfg['out_w'] * cfg['out_h'])))
                send(b'K')
            elif tag == b'R':
                if node is None:
                    raise RuntimeError('render before configure')
                n = min(max(struct.unpack('<q', data)[0], 0), node.num_frames - 1)
                # get_frame() keeps the GIL while it waits, which deadlocks
                # against pull(); the future waits without it.
                # Follow the host's stride: playback that falls behind skips frames.
                stride = n - last if 0 < n - last <= 4 else 1
                last = n
                fut = ahead.pop(n, None) or node.get_frame_async(n)
                want = [k for k in range(n + stride, n + stride * depth + 1, stride) if k < node.num_frames]
                ahead = {k: ahead.get(k) or node.get_frame_async(k) for k in want}
                f = fut.result()
                if DEBUG:
                    np.save(os.path.join(DEBUG, f'out{n:05d}.npy'), np.stack([np.asarray(f[p]) for p in range(3)]))
                send_frame(f)
        except Exception as e:  # report and keep serving
            send(b'E', f'{type(e).__name__}: {e}'.encode()[:4000])


if __name__ == '__main__':
    main()
