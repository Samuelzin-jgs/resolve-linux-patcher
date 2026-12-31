"""Apply the fully-additive AAC patch set via e9patch.

Derives every version-specific address from the signature engine, then invokes
e9tool with purely-additive trampolines.  Five for the QuickTime path:

  gate1  route 'aac ' fourcc to the FFmpeg codec handler   (NONE preserved)
  gate2  rebuild the fourcc->AVCodecID map with 5 entries    (AC-3 preserved)
  gate3a let AAC through the extradata FETCH                 (FLAC preserved)
  gate3b let AAC through the extradata COPY (skips size gate)(FLAC/ALAC preserved)
  gate4  rewrite the esds config blob down to the bare ASC   (FFmpeg wants ASC)

and three more with --mkv, for Matroska:

  mkv_undrop  un-drop A_AAC at the CodecID parser, codec_type = 1
  mkv_asc     parse CodecPrivate as an AudioSpecificConfig instead of
              frame-probing, and double the rate for explicit SBR/PS
  dispatch    give codec_type 1 an arm in F's codec dispatch

Nothing upstream is overwritten; each site only acts on AAC and otherwise runs
the original instruction. gate3c (the 34-byte size gate) is left untouched.

    python -m aacpatch.additive <in-binary> -o <out-binary> [--mkv]
"""
import argparse
import os
import re
import subprocess
import sys

from capstone import Cs, CS_ARCH_X86, CS_MODE_64

from .elfmap import ElfMap
from .sites import (SIGNATURES, MKV_SIGNATURES, OPUS_SIGNATURES, DVD_SIGNATURES,
                    DTV_SIGNATURES, SVG_SIGNATURES, cmp_imm_reg)

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
# e9tool location: env override (AAC_E9TOOL) wins, else the vendored copy that
# CI builds into vendor/ (and that release tarballs ship).  E9DIR is the
# directory we run e9tool/e9compile from -- e9compile.sh resolves examples/
# and stdlib.c relative to it, so building from source needs a full e9patch
# checkout there, not just the two binaries.
E9TOOL = os.environ.get("AAC_E9TOOL") or \
    os.path.join(ROOT, "vendor", "e9patch", "e9tool")
E9DIR = os.path.dirname(E9TOOL)
# Prebuilt trampoline (AAC_TRAMPOLINE): if set, skip compilation and use it.
# Release tarballs always set it, so no compiler is needed to install.
PREBUILT_TRAMPOLINE = os.environ.get("AAC_TRAMPOLINE")
TRAMPOLINE_SRC = os.path.join(ROOT, "src", "trampoline", "aacadd.c")
TRAMPOLINE_BIN = PREBUILT_TRAMPOLINE or os.path.join(ROOT, "vendor", "aacadd")
# Opus-in-Matroska trampolines live in their own binary, next to aacadd.
OPUS_TRAMPOLINE_BIN = os.environ.get("AAC_OPUS_TRAMPOLINE") or \
    os.path.join(os.path.dirname(TRAMPOLINE_BIN), "opusadd")
PROBE_SRC = os.path.join(ROOT, "tools", "mkvprobe.c")
PROBE_BIN = os.path.join(ROOT, "vendor", "mkvprobe")

AAC_FOURCC = 0x61616320
AC3_FOURCC = 0x61632d33    # 'ac-3'
AAC_CODEC_ID = 0x15002


def _sig(name):
    return next(s for s in SIGNATURES if s.name == name)


def resolve_addresses(buf, em):
    """Return the dict of version-specific QuickTime addresses the trampolines
    need, located by signature (raises LookupError if any site is missing)."""
    cs = Cs(CS_ARCH_X86, CS_MODE_64)

    def va(o):
        return em.off_to_va(o)

    # Instructions we are willing to read a jump/call target out of.  Decoding
    # blind and trusting whatever comes back is how a wrong-but-parseable
    # instruction on an unknown build turns into a silently mis-patched binary.
    _BRANCHES = {"je", "jne", "jmp", "call", "jz", "jnz"}

    def target_of(o, want=None):
        """Absolute branch/call target of the instruction at file offset o.
        Raises LookupError unless it really is a branch/call to an immediate."""
        insn = next(cs.disasm(buf[o:o + 8], va(o), count=1), None)
        if insn is None:
            raise LookupError(f"cannot decode instruction at file offset {o:#x}")
        allowed = want or _BRANCHES
        if insn.mnemonic not in allowed:
            raise LookupError(
                f"expected {'/'.join(sorted(allowed))} at {va(o):#x}, "
                f"found '{insn.mnemonic} {insn.op_str}'")
        try:
            return int(insn.op_str, 0)
        except ValueError as e:
            raise LookupError(f"non-immediate branch target at {va(o):#x}: "
                              f"'{insn.mnemonic} {insn.op_str}'") from e

    g1 = _sig("gate1_dispatch").locate(buf, em)      # '.mp3' cmp (anchor)
    g2 = _sig("gate2_count").locate(buf, em)
    g3a = _sig("gate3a_fetch").locate(buf, em)
    g3b = _sig("gate3b_attach").locate(buf, em)
    g3c = _sig("gate3c_sizegate").locate(buf, em)

    # The register holding the fourcc at gate1 is the compiler's choice and
    # changes between point releases (r15d up to 21.1, r12d in 21.1.1).
    g1_reg = cmp_imm_reg(cs, g1, em, buf, 0x2e6d7033)
    if g1_reg is None:
        raise LookupError(f"gate1_dispatch: no `cmp r8d..r15d, '.mp3'` at "
                          f"{va(g1):#x}")

    # 21.2 dropped the 'ac-3' case from this dispatch (AC-3 in MP4/MOV then
    # fails to open).  The next compare after '.mp3' is 'NONE', on the same
    # register: hook it to send 'ac-3' to the same FFmpeg handler too.
    g1n = g1 + 13
    ac3_site = (va(g1n) if cmp_imm_reg(cs, g1n, em, buf, 0x4e4f4e45) == g1_reg
                else None)
    # ...and its sample entry is left at 16-bit integer, unlike '.mp3' beside
    # it, so the FFmpeg AC-3 decoder's float output is refused.
    try:
        fmt_site = va(_sig("qt_ac3_entry").locate(buf, em) + 10)
    except LookupError:
        fmt_site = None
    try:   # top of the sample-entry fourcc switch (+6: `mov edx,'lpcm'`)
        mpa_site = va(_sig("qt_fourcc_switch").locate(buf, em) + 6)
    except LookupError:
        mpa_site = None

    return {
        "qt_ac3_site": ac3_site,
        "qt_fmt_site": fmt_site,
        "qt_mpa_site": mpa_site,
        # gate1: match the '.mp3' cmp; AAC -> FFmpeg handler (the '.mp3' je target)
        "g1_site":    va(g1),
        "g1_reg":     g1_reg,
        "g1_target":  target_of(g1 + 7, {"je"}),
        # gate2: after the insert_range call; rbx = map; call target = insert_range
        "after_call": va(g2 + 18),
        "insert":     target_of(g2 + 13, {"call"}),
        # gate3a: match 'cmp ecx,0x1500c'; AAC -> FETCH (the ALAC short-je target)
        "a_site":     va(g3a + 8),
        "fetch":      target_of(g3a + 6, {"je"}),
        # gate3b: match 'cmp edi,0x1500c'; AAC -> COPY (gate3c's je target)
        "b_site":     va(g3b + 12),
        "copy":       target_of(g3c + 7, {"je"}),
    }


def _e9compile(src, out_bin):
    """Compile a trampoline with e9compile.sh.  Must run with cwd=E9DIR: the
    script passes `-I examples/` relative to the working directory and drops its
    output there, so E9DIR has to be a full e9patch checkout, not just the two
    binaries.  Release tarballs ship the compiled trampoline instead and never
    reach this."""
    if not os.path.exists(os.path.join(E9DIR, "e9compile.sh")):
        raise RuntimeError(
            f"no e9compile.sh in {E9DIR}: compiling the trampoline needs a full "
            "e9patch checkout there (scripts/dev-setup.sh builds one). "
            "Set AAC_TRAMPOLINE to a prebuilt trampoline to skip compilation.")
    subprocess.run(["./e9compile.sh", src], cwd=E9DIR, check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    base = os.path.splitext(os.path.basename(src))[0]
    built = os.path.join(E9DIR, base)
    if os.path.exists(built):
        os.replace(built, out_bin)
    junk = os.path.join(E9DIR, base + ".o")
    if os.path.exists(junk):
        os.remove(junk)
    if not os.path.exists(out_bin):
        raise RuntimeError(f"{base} build produced no output")


def compile_trampoline():
    """Build vendor/aacadd via e9compile.sh (idempotent).  A no-op when a
    prebuilt trampoline is supplied (AAC_TRAMPOLINE) -- packaged installs ship
    the compiled trampoline and don't carry the e9patch build tree."""
    if PREBUILT_TRAMPOLINE:
        if not os.path.exists(PREBUILT_TRAMPOLINE):
            raise RuntimeError(f"AAC_TRAMPOLINE not found: {PREBUILT_TRAMPOLINE}")
        return
    _e9compile(TRAMPOLINE_SRC, TRAMPOLINE_BIN)


# The MKV site signatures live in sites.py alongside the QuickTime ones so that
# `python -m aacpatch.locate` can report on both.  Keyed by the short name the
# address derivation below uses.
_MKV_SIGS = {s.name.removeprefix("mkv_"): s for s in MKV_SIGNATURES}


def resolve_mkv(buf, em):
    """Locate the MKV sites by signature; return the address dict."""
    cs = Cs(CS_ARCH_X86, CS_MODE_64)
    loc = {k: s.locate(buf, em) for k, s in _MKV_SIGS.items()}

    def va(o):
        return em.off_to_va(o)

    def branch_target(o):
        """Decoded target of the `je` at o -- asserted, not assumed."""
        insn = next(cs.disasm(buf[o:o + 6], va(o), count=1), None)
        if insn is None or insn.mnemonic != "je":
            found = f"'{insn.mnemonic} {insn.op_str}'" if insn else "nothing"
            raise LookupError(f"expected je at {va(o):#x}, found {found}")
        try:
            return int(insn.op_str, 0)
        except ValueError as e:
            raise LookupError(f"non-immediate je target at {va(o):#x}") from e

    return dict(
        parser_je=va(loc["parser"] + 16),    # the `je skip`
        proceed=va(loc["ac3"] + 27),         # past `mov eax,3`
        probe_site=va(loc["setup"] + 9),     # the `xor ebp,ebp` before frame-probe
        asc_parser=va(loc["asc"]),
        finalize=va(loc["finalize"]),
        dispatch=va(loc["dispatch"] + 4),              # `cmp eax,2` (past mov eax,[r15+8])
        ctor_arm=branch_target(loc["dispatch"] + 7),   # `je <ctor arm>` after cmp eax,2
    )


_OPUS_SIGS = {s.name.removeprefix("opus_"): s for s in OPUS_SIGNATURES}


def resolve_opus(buf, em):
    """Locate the Opus-in-Matroska sites; return the address dict.

    Every derived address is decoded and checked with capstone -- a build
    whose code does not have the expected shape raises LookupError, which
    the caller turns into a clean refusal."""
    cs = Cs(CS_ARCH_X86, CS_MODE_64)
    loc = {k: s.locate(buf, em) for k, s in _OPUS_SIGS.items()}
    mkv = {k: s.locate(buf, em) for k, s in _MKV_SIGS.items()}

    def va(o):
        return em.off_to_va(o)

    def insn(o):
        i = next(cs.disasm(buf[o:o + 15], va(o), count=1), None)
        if i is None:
            raise LookupError(f"undecodable instruction at {va(o):#x}")
        return i

    def target(o, want):
        i = insn(o)
        if i.mnemonic not in want:
            raise LookupError(f"expected {'/'.join(sorted(want))} at "
                              f"{va(o):#x}, found '{i.mnemonic} {i.op_str}'")
        try:
            return int(i.op_str, 0)
        except ValueError as e:
            raise LookupError(f"non-immediate target at {va(o):#x}") from e

    def expect(o, text):
        i = insn(o)
        got = f"{i.mnemonic} {i.op_str}"
        if got != text:
            raise LookupError(f"expected '{text}' at {va(o):#x}, found '{got}'")
        return o + i.size

    # QuickTime 'opus' arm -> native decoder size, operator new, constructor
    qt = loc["qt_arm"]
    size = int.from_bytes(buf[qt + 34:qt + 38], "little")
    op_new = target(qt + 38, {"call"})
    ctor = target(qt + 59, {"call"})
    if not 0x40 <= size <= 0x1000:
        raise LookupError(f"implausible Opus decoder size {size:#x}")

    # MKV dispatch: AAC sits on `cmp eax,2` (+4); ours on `cmp eax,3` (+13).
    d = mkv["dispatch"]
    expect(d + 4, "cmp eax, 2")
    ctor_site = d + 13
    expect(ctor_site, "cmp eax, 3")
    # The type-2 constructor arm: mov edi,N; call new; mov r13,rax;
    # mov rdi,rax; mov rsi,[rsp+0x20]; call ctor -- the end of it is where
    # every arm rejoins with r13 = decoder.
    arm_va = target(d + 7, {"je"})
    o = em.va_to_off(arm_va)
    i0 = insn(o)
    if i0.mnemonic != "mov" or not i0.op_str.startswith("edi, "):
        raise LookupError(f"unexpected ctor arm at {arm_va:#x}")
    o += i0.size
    if target(o, {"call"}) != op_new:
        raise LookupError("MKV and QuickTime arms disagree on operator new")
    o += insn(o).size
    o = expect(o, "mov r13, rax")
    o = expect(o, "mov rdi, rax")
    o = expect(o, "mov rsi, qword ptr [rsp + 0x20]")
    target(o, {"call"})
    ctor_cont = va(o + insn(o).size)

    p = loc["parser"]
    target(p + 19, {"jne"})
    finalize = va(mkv["finalize"])

    tail_o = loc["info_tail"] + 7
    info_tail = target(tail_o, {"jmp"})

    c = loc["cookie"]
    cookie_done = target(c + 3, {"je"})
    assign = target(c + 40, {"call"})

    g = loc["gate"]
    expect(g + 4, "cmp eax, 7")
    gate_target = va(g + 0x17)

    x = loc["index"]
    expect(x + 3, "cmp eax, 7")
    expect(x + 53, "jae 0x%x" % target(x + 53, {"jae"}))
    index_target = va(x + 59)

    # display-name switch: the LPCM arm (type 4, via the jump table) calls
    # std::string::assign(const char*, size_t) -- borrow it.
    nm = loc["name"]
    name_cont = target(nm + 10, {"ja"})
    jt = va(nm + 23) + int.from_bytes(buf[nm + 19:nm + 23], "little", signed=True)
    jo = em.va_to_off(jt)
    arm4 = jt + int.from_bytes(buf[jo + 12:jo + 16], "little", signed=True)
    a4 = em.va_to_off(arm4)
    str_assign = None
    for i in cs.disasm(buf[a4:a4 + 0x50], arm4):
        if i.mnemonic == "call":
            str_assign = int(i.op_str, 0)
            break
        if i.mnemonic in ("jmp", "ret"):
            break
    if str_assign is None:
        raise LookupError(f"no string assign in the LPCM name arm at {arm4:#x}")

    dl = loc["delay"]
    expect(dl + 6, "cvttsd2si r14, xmm0")
    expect(dl + 13, "mov qword ptr [rsp + 0x90], rax")

    fr = loc["frames"]
    frames_join = target(fr + 21, {"jne"})

    return dict(
        parse_site=va(p + 19), finalize=finalize,
        info_site=va(loc["info"]), info_tail=info_tail,
        cookie_site=va(c), cookie_done=cookie_done, assign=assign,
        gate_site=va(g + 4), gate_target=gate_target,
        ctor_site=va(ctor_site), op_new=op_new, size=size, ctor=ctor,
        ctor_cont=ctor_cont,
        index_site=va(x + 3), index_target=index_target,
        frames_site=va(fr), frames_join=frames_join,
        name_site=va(nm), name_cont=name_cont, str_assign=str_assign,
        delay_site=va(dl + 13),
    )


def resolve_dvd(buf, em):
    """Locate the DVD-in-Matroska sites (A_MPEG/L2, V_MPEG2)."""
    cs = Cs(CS_ARCH_X86, CS_MODE_64)
    sig = {s.name: s.locate(buf, em) for s in DVD_SIGNATURES}

    def va(o):
        return em.off_to_va(o)

    def insn_at(addr):
        o = em.va_to_off(addr)
        i = next(cs.disasm(buf[o:o + 15], addr, count=1), None)
        if i is None:
            raise LookupError(f"undecodable instruction at {addr:#x}")
        return i

    jne = insn_at(va(sig["dvd_mpa"] + 24))
    arm = insn_at(jne.address + jne.size)
    if jne.mnemonic != "jne" or (arm.mnemonic, arm.op_str) != ("mov", "eax, 2"):
        raise LookupError(f"dvd_mpa: unexpected code at {jne.address:#x}")

    # The mapper's epilogue: the first unconditional jmp after the site.
    site = va(sig["dvd_vkey"])
    a, ret = site, None
    for _ in range(40):
        i = insn_at(a)
        if i.mnemonic == "jmp" and i.op_str.startswith("0x"):
            ret = int(i.op_str, 16)
            break
        a += i.size
    if ret is None or insn_at(ret).op_str != "rsp, 8":
        raise LookupError(f"dvd_vkey: no `add rsp,8` epilogue after {site:#x}")

    # The 'm2v1' key the codec registry files "MPEG2 Video" under (what
    # MPEG-2 in MOV uses); a NUL-delimited string.
    k = buf.find(b"\0m2v1\0")
    if k < 0:
        raise LookupError("dvd: no 'm2v1' decoder key string")
    return {"mpa_site": jne.address, "mpa_arm": arm.address,
            "vkey_site": site, "vkey_ret": ret, "m2v1_key": va(k + 1),
            # the instruction after `mov esi, <type>` at each registry lookup
            "reg_fmt": va(sig["dvd_reg_fmt"] + 11),
            "reg_info": va(sig["dvd_reg_info"] + 8),
            "reg_dec": va(sig["dvd_reg_dec"] + 5),
            # dialog open: the `mov [rsp+0x56],al` that stores the mode flag
            "deint_show1": va(sig["dvd_deint_show1"] + 8),
            # selection refresh: the `cmp dword [rbx+0x158],2` after `xor al,1`
            "deint_show2": va(sig["dvd_deint_show2"] + 12),
            # the `test al,al` after isChecked(modified box) on OK
            "deint_apply": va(sig["dvd_deint_apply"] + 16),
            # the `test al,al` after the mode check in the effective getter
            "deint_eff": va(sig["dvd_deint_effective"] + 10)}


def dvd_patch_args(d):
    b = OPUS_TRAMPOLINE_BIN
    return ["-M", f"addr={d['mpa_site']:#x}",
            "-P", f"before if mkv_mpa_undrop(r12,{d['mpa_arm']:#x})@{b} goto",
            "-M", f"addr={d['vkey_site']:#x}",
            "-P", (f"before if mkv_mpeg2_video(rsi,&rax,{d['m2v1_key']:#x},"
                   f"{d['vkey_ret']:#x})@{b} goto"),
            "-M", f"addr={d['reg_fmt']:#x}",
            "-P", f"before mkv_mpeg2_regtype_sp(rsp,&rsi,{d['m2v1_key']:#x})@{b}",
            "-M", f"addr={d['reg_info']:#x}",
            "-P", f"before mkv_mpeg2_regtype(r12,&rsi,{d['m2v1_key']:#x})@{b}",
            "-M", f"addr={d['reg_dec']:#x}",
            "-P", f"before mkv_mpeg2_regtype(r12,&rsi,{d['m2v1_key']:#x})@{b}",
            "-M", f"addr={d['deint_show1']:#x}",
            "-P", f"before deint_checkbox_load(&rax)@{b}",
            "-M", f"addr={d['deint_show2']:#x}",
            "-P", f"before deint_checkbox_show(&rax)@{b}",
            "-M", f"addr={d['deint_apply']:#x}",
            "-P", f"before deint_checkbox_show(&rax)@{b}",
            "-M", f"addr={d['deint_eff']:#x}",
            "-P", f"before deint_use_clip_flag(&rax)@{b}"]


def resolve_svg(buf, em):
    """Locate the SVG sites."""
    loc = {s.name.removeprefix("svg_"): s.locate(buf, em) for s in SVG_SIGNATURES}
    va, f = em.off_to_va, loc["format"]

    def rel(o):                                    # target of the rel32 at `o`
        return va(o + 4) + int.from_bytes(buf[o:o + 4], "little", signed=True)

    build = em.va_to_off(rel(f + 29))              # inserts each row: call at +0x39
    if buf[build + 0x39] != 0xe8:
        raise LookupError("svg: unexpected code in the extension map's constructor")
    slots = em.plt_slots("dlsym", "_Znwm", "_ZdlPvm")
    return dict(format_site=va(f + 33), ext_map=rel(f + 16),
                ext_rows=int.from_bytes(buf[f + 21:f + 25], "little"),
                ext_insert=rel(build + 0x3a), media_site=va(loc["media"]),
                draw_site=va(loc["draw"] + 0x20), dlsym=slots["dlsym"],
                op_new=slots["_Znwm"], op_delete=slots["_ZdlPvm"])


def svg_patch_args(s):
    ob = OPUS_TRAMPOLINE_BIN
    return ["-M", f"addr={s['format_site']:#x}",
            "-P", (f"before svg_format({s['ext_map']:#x},r14,{s['ext_rows']},"
                   f"{s['ext_insert']:#x})@{ob}"),
            "-M", f"addr={s['media_site']:#x}", "-P", f"before svg_media(&rdi)@{ob}",
            "-M", f"addr={s['draw_site']:#x}",
            "-P", (f"before svg_draw(rbx,{s['op_new']:#x},{s['dlsym']:#x},"
                   f"{s['op_delete']:#x})@{ob}")]


def resolve_dtv(buf, em):
    """Locate the H.266 / MPEG-H sites (MP4)."""
    cs = Cs(CS_ARCH_X86, CS_MODE_64)
    loc = {s.name.removeprefix("dtv_"): s.locate(buf, em) for s in DTV_SIGNATURES}

    def target(o, want):
        i = next(cs.disasm(buf[o:o + 8], em.off_to_va(o), count=1), None)
        if i is None or i.mnemonic != want or not i.op_str.startswith("0x"):
            raise LookupError(f"dtv: expected {want} at {em.off_to_va(o):#x}")
        return int(i.op_str, 16)

    def expect_ret(addr):
        if buf[em.va_to_off(addr)] != 0xc3:
            raise LookupError(f"dtv: expected ret at {addr:#x}")
        return addr

    va = em.off_to_va
    m, f, d = loc["vmap"], loc["factory"], loc["describe"]
    sw = _sig("qt_fourcc_switch").locate(buf, em)
    ac3 = _sig("qt_ac3_entry").locate(buf, em)
    slots = em.plt_slots("dlopen", "dlsym")
    p, i, g = loc["probe"], loc["info"], loc["inter"]
    known = em.va_to_off(target(g + 3, "jne"))     # cmp r12,r15; je <error>; <known>
    if buf[known:known + 5] != bytes.fromhex("4d39fc0f84"):
        raise LookupError("dtv: unexpected code after the codec name lookup")
    ctor = em.va_to_off(target(i + 0x20, "call"))   # vpcC parser's; tail-calls info's
    return dict(
        vmap_site=va(m + 21), vmap_rows=buf[m + 6], vmap_insert=target(m + 16, "call"),
        dlopen=slots["dlopen"], dlsym=slots["dlsym"],
        factory_site=va(f + 21), factory_add=target(f + 16, "call"),
        desc_site=va(d + 0x72), op_new=target(d + 5, "call"),
        info_size=int.from_bytes(buf[d + 1:d + 5], "little"),
        str_ctor=target(d + 0x17, "call"), info_ctor=target(d + 0x5c, "call"),
        desc_add=target(d + 0x6d, "call"), str_dtor=target(d + 0x77, "call"),
        accept_site=va(loc["accept"]),
        accept_ret=expect_ret(target(loc["accept"] + 18, "je")),
        config_site=va(loc["config"] + 9), config_store=target(loc["config"] + 7, "je"),
        entry_site=va(loc["entry"]), entry_known=target(loc["entry"] + 5, "je"),
        # `mov edx,'lpcm'` (--dvd's site) is taken: the `cmp eax` after it
        aentry_site=va(sw + 11), aentry_join=target(ac3 + 15, "jmp"),
        dispatch_site=va(loc["dispatch"]),
        probe_site=va(p), probe_read=target(p + 0x6b, "call"),
        probe_set=target(p + 0xcf, "call"), probe_pool=target(p + 0x105, "call"),
        probe_free=target(p + 0x111, "call"),
        info_site=va(i), info_init=target(ctor + 0x11, "jmp"),
        info_apply=target(i + 0x48, "call"), info_dtor=target(i + 0x52, "call"),
        inter_site=va(g), inter_yes=va(known + 9),
        packet_site=va(loc["packet"]),
        stts_site=va(loc["stts"] + 5),
        channels_site=va(loc["channels"] + 9), reader_ctor=va(loc["reader"]),
    )


def dtv_patch_args(d):
    b, ob = TRAMPOLINE_BIN, OPUS_TRAMPOLINE_BIN
    return ["-M", f"addr={d['vmap_site']:#x}",
            "-P", (f"before dtv_video_map(r15,r14,{d['vmap_rows']},{d['vmap_insert']:#x},"
                   f"{d['dlopen']:#x},{d['dlsym']:#x})@{ob}"),
            "-M", f"addr={d['factory_site']:#x}",
            "-P", f"before dtv_factory(r15,r14,{d['factory_add']:#x})@{ob}",
            "-M", f"addr={d['desc_site']:#x}",
            "-P", (f"before dtv_describe(r12,{d['op_new']:#x},{d['info_size']:#x},"
                   f"{d['str_ctor']:#x},{d['info_ctor']:#x},{d['desc_add']:#x},"
                   f"{d['str_dtor']:#x})@{ob}"),
            "-M", f"addr={d['accept_site']:#x}",
            "-P", f"before if dtv_accept(rdi,&rax,{d['accept_ret']:#x})@{ob} goto",
            "-M", f"addr={d['config_site']:#x}",
            "-P", f"before if redirect(r12,{0x76766343:#x},{d['config_store']:#x})@{b} goto",
            "-M", f"addr={d['entry_site']:#x}",
            "-P", f"before if redirect(rax,{0x76766331:#x},{d['entry_known']:#x})@{b} goto",
            "-M", f"addr={d['aentry_site']:#x}",
            "-P", (f"before if dtv_audio_entry(rbx,rax,&rdx,{d['aentry_join']:#x})"
                   f"@{ob} goto"),
            "-M", f"addr={d['dispatch_site']:#x}",
            "-P", (f"before if redirect({d['dispatch_reg']},{0x6d686d31:#x},"
                   f"{d['dispatch_to']:#x})@{b} goto"),
            "-M", f"addr={d['probe_site']:#x}",
            "-P", (f"before dtv_config(rdi,{d['probe_read']:#x},{d['probe_set']:#x},"
                   f"{d['probe_pool']:#x},{d['probe_free']:#x},{d['dlopen']:#x},"
                   f"{d['dlsym']:#x},rbx)@{ob}"),
            "-M", f"addr={d['info_site']:#x}",
            "-P", (f"before dtv_info(rbx,r14,rbp,{d['info_init']:#x},"
                   f"{d['info_apply']:#x},{d['info_dtor']:#x})@{ob}"),
            "-M", f"addr={d['inter_site']:#x}",
            "-P", f"before if dtv_inter(r13,{d['inter_yes']:#x})@{ob} goto",
            "-M", f"addr={d['packet_site']:#x}",
            "-P", (f"before dtv_audio_packet(r12,rsp,{d['dlopen']:#x},"
                   f"{d['dlsym']:#x})@{ob}"),
            "-M", f"addr={d['stts_site']:#x}",
            "-P", f"before stts_run_start(&r14,r13,rsp)@{ob}",
            "-M", f"addr={d['channels_site']:#x}",
            "-P", (f"before dtv_audio_channels(rcx,rdi,rsi,{d['reader_ctor']:#x},"
                   f"{d['dlopen']:#x},{d['dlsym']:#x})@{ob}")]


def opus_patch_args(o):
    """e9tool -M/-P clauses for Opus in Matroska.  Each trampoline returns 0
    unless the track is Opus, so the original instruction runs otherwise."""
    b, ob = TRAMPOLINE_BIN, OPUS_TRAMPOLINE_BIN
    return [
        "-M", f"addr={o['parse_site']:#x}",
        "-P", f"before if mkv_opus_parse(r12,rsp,{o['finalize']:#x})@{ob} goto",
        "-M", f"addr={o['info_site']:#x}",
        "-P", f"before if mkv_opus_info(rdi,rsi,{o['info_tail']:#x})@{ob} goto",
        "-M", f"addr={o['cookie_site']:#x}",
        "-P", (f"before if mkv_opus_cookie(rax,rbx,rsi,rdx,{o['assign']:#x},"
               f"{o['cookie_done']:#x})@{ob} goto"),
        "-M", f"addr={o['gate_site']:#x}",
        "-P", f"before if redirect(rax,8,{o['gate_target']:#x})@{b} goto",
        "-M", f"addr={o['ctor_site']:#x}",
        "-P", (f"before if mkv_opus_ctor(rax,rsp,&r13,{o['op_new']:#x},"
               f"{o['size']:#x},{o['ctor']:#x},{o['ctor_cont']:#x})@{ob} goto"),
        "-M", f"addr={o['index_site']:#x}",
        "-P", (f"before if mkv_opus_index(rax,rbx,rsp,r14,"
               f"{o['index_target']:#x})@{ob} goto"),
        "-M", f"addr={o['name_site']:#x}",
        "-P", (f"before if mkv_opus_name(r15,r13,rbx,{o['str_assign']:#x},"
               f"{o['name_cont']:#x})@{ob} goto"),
        "-M", f"addr={o['delay_site']:#x}",
        "-P", f"before mkv_opus_delay(rbx,&r14)@{ob}",
        "-M", f"addr={o['frames_site']:#x}",
        "-P", (f"before if mkv_opus_frames(rbx,rsp,&r13,&r14,"
               f"{o['frames_join']:#x})@{ob} goto"),
    ]


def build_patch_args(a, mkv_addrs=None, probe_addr=None, mkv=False,
                     probe_tag=1, probe_reg="r15", qt_ac3=False, dvd=False,
                     dtv=False):
    """The e9tool -M/-P argument list for the additive patches."""
    b = TRAMPOLINE_BIN

    def R(reg, wanted, tgt):
        """`if redirect(reg, wanted, tgt) goto` -- the additive form: the
        trampoline returns tgt only when the register holds the AAC value, so
        for anything else the original instruction runs untouched."""
        return f"before if redirect({reg},{wanted:#x},{tgt:#x})@{b} goto"

    args = [
        "-M", f"addr={a['g1_site']:#x}",
        "-P", R(a["g1_reg"], AAC_FOURCC, a["g1_target"]),
        "-M", f"addr={a['a_site']:#x}",
        "-P", R("rcx", AAC_CODEC_ID, a["fetch"]),
    ]
    if qt_ac3:
        if not a.get("qt_ac3_site"):
            raise LookupError("qt ac-3: no `cmp <reg>, 'NONE'` after gate1")
        if not a.get("qt_fmt_site"):
            raise LookupError("qt ac-3: sample-entry ac-3 arm not found")
        args += ["-M", f"addr={a['qt_ac3_site']:#x}",
                 "-P", R(a["g1_reg"], AC3_FOURCC, a["g1_target"]),
                 "-M", f"addr={a['qt_fmt_site']:#x}",
                 "-P", f"before qt_ac3_track(rbx)@{OPUS_TRAMPOLINE_BIN}"]
    if dvd:
        if not a.get("qt_mpa_site"):
            raise LookupError("dvd: sample-entry fourcc switch not found")
        # '.mp2'/'.mp1' -> '.mp3' before the switch, so MP2 is not read as PCM
        args += ["-M", f"addr={a['qt_mpa_site']:#x}",
                 "-P", f"before qt_mpa_fourcc(&rax)@{OPUS_TRAMPOLINE_BIN}"]
    args += [
        "-M", f"addr={a['b_site']:#x}",
        "-P", R("rdi", AAC_CODEC_ID, a["copy"]),
        "-M", f"addr={a['after_call']:#x}",
        "-P", (f"before dtv_audio_map(rbx,{a['insert']:#x})@{OPUS_TRAMPOLINE_BIN}"
               if dtv else f"before build5(rbx,{a['insert']:#x})@{b}"),
        # gate4: esds->ASC in-place at the extradata COPY (replaces aacfix.so shim)
        "-M", f"addr={a['copy']:#x}",
        "-P", f"before aac_esds_fix(rsp)@{b}",
    ]
    if mkv:                          # MKV: un-drop AAC + parse CodecPrivate (ASC)
        m = mkv_addrs
        args += ["-M", f"addr={m['parser_je']:#x}",
                 "-P", f"before if mkv_undrop(rdx,&rax,{m['proceed']:#x})@{b} goto",
                 "-M", f"addr={m['probe_site']:#x}",
                 "-P", (f"before if mkv_asc(rsp,r12,{m['asc_parser']:#x},"
                        f"{m['finalize']:#x})@{b} goto"),
                 "-M", f"addr={m['dispatch']:#x}",
                 "-P", R("rax", 1, m["ctor_arm"])]
    if probe_addr is not None:
        # debug: log a tagged register value.  tools/mkvprobe.c declares
        # probe(long tag, long val), so both arguments must be passed -- the
        # tag lets several instrumented sites share one trampoline build.
        args += ["-M", f"addr={probe_addr:#x}",
                 "-P", f"before probe({probe_tag},{probe_reg})@{PROBE_BIN}"]
    return args


def apply(src, out, probe_addr=None, mkv=False, probe_tag=1, probe_reg="r15",
          opus=False, ac3=False, dvd=False, dtv=False, svg=False):
    buf = open(src, "rb").read()
    em = ElfMap(src)
    a = resolve_addresses(buf, em)                 # raises if a site is missing
    mkv_addrs = resolve_mkv(buf, em) if mkv else None
    opus_addrs = resolve_opus(buf, em) if opus else None
    compile_trampoline()
    if probe_addr is not None:
        _e9compile(PROBE_SRC, PROBE_BIN)
    patch_args = build_patch_args(a, mkv_addrs, probe_addr, mkv,
                                  probe_tag, probe_reg, qt_ac3=ac3, dvd=dvd,
                                  dtv=dtv)
    if opus:
        if not os.path.isfile(OPUS_TRAMPOLINE_BIN):
            raise FileNotFoundError(f"Opus trampoline not found: {OPUS_TRAMPOLINE_BIN}")
        patch_args += opus_patch_args(opus_addrs)
        a = dict(a, **{"opus_" + k: v for k, v in opus_addrs.items()})
    if dvd and mkv:
        dvd_addrs = resolve_dvd(buf, em)
        patch_args += dvd_patch_args(dvd_addrs)
        a = dict(a, **{"dvd_" + k: v for k, v in dvd_addrs.items()})
    if dtv:
        dtv_addrs = resolve_dtv(buf, em)
        dtv_addrs.update(dispatch_reg=a["g1_reg"], dispatch_to=a["g1_target"])
        patch_args += dtv_patch_args(dtv_addrs)
        a = dict(a, **{"dtv_" + k: v for k, v in dtv_addrs.items()})
    if svg:
        svg_addrs = resolve_svg(buf, em)
        patch_args += svg_patch_args(svg_addrs)
        a = dict(a, **{"svg_" + k: v for k, v in svg_addrs.items()})
    if ac3 and mkv:
        if not os.path.isfile(OPUS_TRAMPOLINE_BIN):
            raise FileNotFoundError(f"MKV trampoline not found: {OPUS_TRAMPOLINE_BIN}")
        fin = mkv_addrs["finalize"]
        patch_args += ["-M", f"addr={fin:#x}",
                       "-P", f"before mkv_ac3_format(rsp)@{OPUS_TRAMPOLINE_BIN}"]
        a = dict(a, ac3_site=fin)
    expected = sum(1 for x in patch_args if x == "-P")   # one patch per -P clause
    cmd = [E9TOOL] + patch_args + [src, "-o", out]
    res = subprocess.run(cmd, cwd=E9DIR, capture_output=True, text=True)
    if res.returncode == 0:
        # e9tool can decline a site (unpatchable instruction) and still exit 0.
        # Shipping a binary with only some gates installed is worse than
        # failing: a redirect can jump into a gate that was never installed.
        m = re.search(r"num_patched\s*=\s*(\d+)\s*/\s*(\d+)", res.stdout)
        if not m:
            raise RuntimeError("e9tool did not report num_patched; refusing")
        got, total = int(m.group(1)), int(m.group(2))
        if got != total or got != expected:
            if os.path.exists(out):
                os.remove(out)
            raise RuntimeError(
                f"e9tool patched {got}/{total} sites (expected {expected}); "
                "refusing to emit a partially-patched binary")
    return a, cmd, res


def main(argv):
    ap = argparse.ArgumentParser(prog="aacpatch.additive")
    ap.add_argument("binary")
    ap.add_argument("-o", "--out", required=True)
    ap.add_argument("--probe-mkv", type=lambda s: int(s, 0), default=None,
                    help="debug: log a register value at this vaddr "
                         "(see tools/mkvprobe.c; writes /tmp/mkvprobe.log)")
    ap.add_argument("--probe-tag", type=lambda s: int(s, 0), default=1,
                    help="tag for --probe-mkv, so several probe sites can "
                         "share one build (default 1)")
    ap.add_argument("--probe-reg", default="r15",
                    help="register --probe-mkv logs (default r15)")
    ap.add_argument("--opus", action="store_true",
                    help="also route Opus in Matroska/WebM (A_OPUS) to "
                         "Resolve's native Opus decoder (needs --mkv)")
    ap.add_argument("--ac3", action="store_true",
                    help="also fix AC-3: in MP4/MOV (21.2 dropped 'ac-3' from "
                         "the fourcc dispatch) and, with --mkv, A_AC3 in "
                         "Matroska (decoded to noise: never marked float32)")
    ap.add_argument("--dvd", action="store_true",
                    help="also fix DVD codecs: MPEG-1/2 Layer I/II audio "
                         "('.mp2'/'.mp1', read as PCM noise) in MP4/MOV; with "
                         "--mkv also A_MPEG/L2 audio and V_MPEG2 video")
    ap.add_argument("--dtv", action="store_true",
                    help="also H.266/VVC (with LCEVC) video and MPEG-H 3D Audio "
                         "in MP4, decoded by libs/dtv/lib/librlp_dtv.so (needs --ac3)")
    ap.add_argument("--svg", action="store_true",
                    help="also SVG stills, drawn when they are opened")
    ap.add_argument("--resolve-only", action="store_true",
                    help="locate and print every address, patch nothing")
    ap.add_argument("--mkv", action="store_true",
                    help="also apply the MKV AAC patches (parser un-drop, "
                         "CodecPrivate ASC parse, dispatch-redirect)")
    args = ap.parse_args(argv[1:])

    if args.opus and not args.mkv:
        ap.error("--opus needs --mkv")
    if args.dtv and not args.ac3:
        ap.error("--dtv needs --ac3")
    if args.resolve_only:
        buf = open(args.binary, "rb").read()
        em = ElfMap(args.binary)
        for name, d in (("quicktime", resolve_addresses(buf, em)),
                        ("mkv", resolve_mkv(buf, em) if args.mkv else {}),
                        ("opus", resolve_opus(buf, em) if args.opus else {}),
                        ("dvd", resolve_dvd(buf, em)
                         if args.dvd and args.mkv else {}),
                        ("dtv", resolve_dtv(buf, em) if args.dtv else {}),
                        ("svg", resolve_svg(buf, em) if args.svg else {})):
            for k, v in d.items():
                shown = f"{v:#x}" if isinstance(v, int) else f"{v}"
                print(f"  {name:9} {k:14} {shown}")
        return 0
    try:
        a, cmd, res = apply(args.binary, args.out,
                            probe_addr=args.probe_mkv, mkv=args.mkv,
                            probe_tag=args.probe_tag, probe_reg=args.probe_reg,
                            opus=args.opus, ac3=args.ac3, dvd=args.dvd,
                            dtv=args.dtv, svg=args.svg)
    except Exception as e:
        # locate/parse failure -> unknown/unsupported build (or bad input).
        # Refuse cleanly: never emit a partially-patched binary.
        kind = "cannot locate a patch site" if isinstance(e, LookupError) \
            else type(e).__name__
        print(f"error: {kind}: {e}")
        print("       (unsupported Resolve build or bad input; no output written)")
        return 1

    print("resolved addresses:")
    for k, v in a.items():
        print(f"  {k:12} {v:#x}" if isinstance(v, int) else f"  {k:12} {v}")
    print("\ne9tool:", " ".join(cmd[1:]))
    tail = [l for l in res.stdout.splitlines()
            if any(t in l for t in ("num_patched ", "error", "time_elapsed"))]
    print("\n".join(tail))
    if res.returncode != 0:
        print(res.stderr[-2000:])
        return 1
    print(f"\nwrote {args.out} ({os.path.getsize(args.out)} bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
