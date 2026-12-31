"""Signature definitions for every AAC patch site.

Each signature keys on version-invariant bytes only: opcodes, fourcc constants
('NONE','alac','flac','.mp3','ac-3'), AVCodecID values (0x1500x), and the table
entry count.  Volatile bytes -- RIP-relative disp32, branch rel32, absolute
imm32 pointers -- are wildcarded '??' so the same signature survives across
builds where those shift.

`orig`/`new` are given ONLY for edits that are a static equal-length swap.
Sites whose replacement depends on a located address (gate1's je rel32, gate3C's
recomputed jmp rel32) carry no static `new`; the caller derives what it needs
from the decoded instruction.  Those carry kind="computed".

Two lists are exported:
  SIGNATURES      the QuickTime (MP4/MOV/M4A) sites, always required
  MKV_SIGNATURES  the Matroska sites, used only with --mkv
Both are reported by `python -m aacpatch.locate`, which is the first thing to
run against an unfamiliar build.
"""
import re

from .signature import Signature


def _fourcc_le(s):
    return bytes(reversed(s.encode()))


# --- verifiers (capstone) ------------------------------------------------

def _v_cmp_imm(reg, imm):
    """Return a verifier asserting the instruction at match start is
    `cmp <reg>, <imm>`."""
    def check(cs, off, elfmap, buf):
        va = elfmap.off_to_va(off)
        insn = next(cs.disasm(buf[off:off + 15], va, count=1), None)
        if not insn or insn.mnemonic != "cmp":
            return False
        ops = insn.op_str.replace(",", "").split()
        return len(ops) == 2 and ops[0] == reg and int(ops[1], 0) == imm
    return check


def cmp_imm_reg(cs, off, elfmap, buf, imm):
    """If the instruction at `off` is `cmp r8d..r15d, <imm>`, return the 64-bit
    name of that register (what e9tool takes as a trampoline argument), else
    None.  For sites where the compiler's register choice is not stable across
    point releases, so the register is read off the binary, not assumed."""
    va = elfmap.off_to_va(off)
    insn = next(cs.disasm(buf[off:off + 15], va, count=1), None)
    if not insn or insn.mnemonic != "cmp":
        return None
    ops = insn.op_str.replace(",", "").split()
    if len(ops) != 2 or not re.fullmatch(r"r(?:[89]|1[0-5])d", ops[0]):
        return None
    try:
        if int(ops[1], 0) != imm:
            return None
    except ValueError:
        return None
    return ops[0][:-1]


def _v_cmp_reg_imm(imm):
    """Return a verifier asserting the instruction at match start is
    `cmp <r8d..r15d>, <imm>`, whichever register it is."""
    def check(cs, off, elfmap, buf):
        return cmp_imm_reg(cs, off, elfmap, buf, imm) is not None
    return check


# Every signature anchors ONLY on bytes the patch never touches (opcodes, fourcc
# constants, codec IDs, stable neighbouring instructions) and wildcards exactly
# the bytes an edit mutates.  So a signature locates its site whether the binary
# is pristine or already patched -- the applier stays idempotent.

SIGNATURES = [

    # QuickTime sample-entry parser, 'ac-3' arm:
    #   mov dword [rbx+0x218],'ac-3'; mov edx,'ac-3'; jmp ..
    # The '.mp3' arm beside it also sets bits [rbx+0x230]=32 and the float
    # flag (bit 0 of [rbx+0x21c]); 21.2's 'ac-3' arm sets neither, so AC-3 in
    # MP4/MOV is opened as 16-bit integer and the FFmpeg decoder's float
    # output is refused.  +10 is the `mov edx`.
    Signature(
        name="qt_ac3_entry",
        pattern="c7 83 18 02 00 00 33 2d 63 61 ba 33 2d 63 61 eb ??",
        kind="ref",
        desc="QuickTime sample entry: 'ac-3' arm (no bits/float set)",
    ),
    Signature(
        name="qt_fourcc_switch",
        # xor r15d,r15d ; bswap r13d ; mov edx,'lpcm' ; cmp eax,'lcpf'
        pattern="45 31 ff 41 0f cd ba 6d 63 70 6c 3d 6c 63 70 66",
        kind="ref",
        desc="QuickTime sample entry: top of the fourcc switch (default 'lpcm')",
    ),

    # GATE 1 -- dispatch.  Anchor on the stable '.mp3' branch: both '.mp3' and
    # 'flac' jump to the same IOAudioFFMPEGCodec handler that AAC must reach.
    #   cmp r15d,'.mp3' ; je <FFmpeg-handler>      (21.0.x - 21.1)
    #   cmp r12d,'.mp3' ; je <FFmpeg-handler>      (21.1.1)
    # The additive patcher trampolines this site ("if reg=='aac ' goto handler")
    # and reads the handler address from the je at +7.  (Anchoring only on the
    # '.mp3' branch keeps this robust to point releases that reorder the nearby
    # spare/NONE branch, which the additive path never touches.)  The ModRM
    # byte -- i.e. which register holds the fourcc -- is wildcarded because it
    # moves between point releases; the verifier pins it to `cmp r8d..r15d,
    # '.mp3'` and additive.py reads the register back via cmp_imm_reg().
    Signature(
        name="gate1_dispatch",
        pattern="41 81 ?? 33 70 6d 2e 0f 84 ?? ?? ?? ??",     # cmp '.mp3'; je
        where="exec",
        kind="computed",
        verify=_v_cmp_reg_imm(0x2e6d7033),
        desc="route 'aac ' fourcc to IOAudioFFMPEGCodec (via the '.mp3' branch)",
    ),

    # GATE 2 -- the fourcc->AVCodecID map, 4 rows x 8 bytes, in rodata.
    #   alac/0x15010  flac/0x1500c  .mp3/0x15001  ac-3/0x15003
    # Anchor on the first three (stable) rows; edit row 3 (ac-3 -> aac ).
    Signature(
        name="gate2_table",
        pattern=(_fourcc_le("alac").hex(" ") + " 10 50 01 00 " +
                 _fourcc_le("flac").hex(" ") + " 0c 50 01 00 " +
                 _fourcc_le(".mp3").hex(" ") + " 01 50 01 00"),
        where="ro",
        edit_off=24,                                   # row 3
        orig=_fourcc_le("ac-3") + bytes.fromhex("03500100"),
        new=_fourcc_le("aac ") + bytes.fromhex("02500100"),
        kind="static",
        desc="fourcc->AVCodecID table (destructive: ac-3 row -> aac )",
    ),

    # GATE 2 (additive) -- the range-insert count `mov edx, 0x4`.
    #   lea rcx,[rsp+0xf] ; mov edx,4 ; mov rdi,rbx ; call insert_range
    # Phase 3 bumps 4->5 and repoints rsi at a 5-row cave table.
    Signature(
        name="gate2_count",
        pattern="48 8d 4c 24 0f ba 04 00 00 00 48 89 df e8 ?? ?? ?? ??",
        where="exec",
        edit_off=6,
        orig=bytes.fromhex("04000000"),
        new=bytes.fromhex("05000000"),
        kind="additive",
        desc="codec-table entry count (Phase 3 additive: 4 -> 5)",
    ),

    # GATE 3A -- fetch config blob: cmp ecx, 0x1500c (FLAC) -> 0x15002 (AAC).
    # Anchor on the stable ALAC compare just above; wildcard only the FLAC imm's
    # low byte (0c/02) so it matches pristine or patched.
    #   cmp ecx,0x15010(ALAC) ; je .. ; cmp ecx,0x1500c(FLAC) ; jne ..
    Signature(
        name="gate3a_fetch",
        pattern="81 f9 10 50 01 00 74 ?? 81 f9 ?? 50 01 00 0f 85 ?? ??",
        where="exec",
        edit_off=10,                                   # imm of the FLAC cmp
        orig=bytes.fromhex("0c500100"),
        new=bytes.fromhex("02500100"),
        verify=_v_cmp_imm("ecx", 0x15010),
        desc="fetch extradata blob for AAC (was FLAC)",
    ),

    # GATE 3B -- attach it: cmp edi, 0x1500c (FLAC) -> 0x15002 (AAC).
    # Anchor on the stable ALAC compare (cmp edi,0x15010) just above.
    #   cmp edi,0x15010(ALAC) ; je .. ; cmp edi,0x1500c(FLAC) ; jne ..
    Signature(
        name="gate3b_attach",
        pattern="81 ff 10 50 01 00 0f 84 ?? ?? ?? ?? 81 ff ?? 50 01 00 0f 85 ?? ??",
        where="exec",
        edit_off=14,                                   # imm of the FLAC cmp
        orig=bytes.fromhex("0c500100"),
        new=bytes.fromhex("02500100"),
        verify=_v_cmp_imm("edi", 0x15010),
        desc="attach extradata for AAC (was FLAC)",
    ),

    # GATE 3C -- drop the 34-byte size gate.  Anchor on `sub rdx,rsi; cmp rdx,0x22`
    # (`cmp rdx,0x22` alone recurs); wildcard the branch so it matches je or the
    # patched jmp;nop.
    #   sub rdx,rsi ; cmp rdx,0x22 ; je <copy>  ->  ... ; jmp <copy> ; nop
    Signature(
        name="gate3c_sizegate",
        # The branch OPCODE is pinned (0f 84 = je) and only its rel32 is
        # wildcarded.  Leaving the opcode wildcarded meant additive.py decoded
        # whatever happened to sit there and used the result as a jump target
        # for two patches -- on a build where that decoded to a different but
        # still-parseable branch, the patcher would happily emit a binary that
        # jumps into the wrong basic block instead of refusing.
        pattern="48 29 f2 48 83 fa 22 0f 84 ?? ?? ?? ??",
        where="exec",
        edit_off=7,                                    # the je/jmp
        kind="computed",
        # patched when the branch opcode at +7 is jmp (0xE9) instead of je (0x0F)
        patched_test=lambda buf, off: buf[off + 7] == 0xE9,
        desc="drop 34-byte ALAC-cookie size constraint (je -> jmp;nop)",
    ),
]



# --- Matroska (--mkv) ----------------------------------------------------
#
# AAC was excised from the MKV path in several places at once, so these sites
# are located as a set and only used together.  They live here rather than in
# the patch driver so `aacpatch.locate` can report their health on a new build:
# "do the MKV signatures still resolve?" is the first question when a Resolve
# release breaks --mkv.
#
# All are located-only (kind="ref"): nothing is written at these offsets, they
# feed addresses to e9patch trampolines.

MKV_SIGNATURES = [
    # A_AAC parser branch: mov edi,'A_AA'; ...; xor edx,'C'; or; je <skip>.
    # Blackmagic INVERTED this branch -- on a match it jumps to the skip-track
    # loop, where AC-3/FLAC jump away on a mismatch.  That is the smoking gun.
    Signature(
        name="mkv_parser",
        pattern="bf 41 5f 41 41 31 fe 0f b6 52 04 83 f2 43 09 f2 0f 84 ?? ?? ?? ??",
        kind="ref",
        desc="A_AAC CodecID branch (the inverted `je skip`)",
    ),
    # A_AC3 parser branch, ending in `mov eax,3` -- the shared setup proceed
    # target AAC is redirected to (with codec_type forced to 1 instead of 3).
    Signature(
        name="mkv_ac3",
        pattern=("be 41 5f 41 43 31 f2 0f b6 49 04 83 f1 33 09 d1 0f 85 ?? ?? ?? ?? "
                 "b8 03 00 00 00"),
        kind="ref",
        desc="A_AC3 CodecID branch; +27 is the shared proceed path",
    ),
    # end of descriptor setup: mov [rsp+0x30],r12 ; mov [rsp+0x38],eax ; xor ebp,ebp
    Signature(
        name="mkv_setup",
        pattern="4c 89 64 24 30 89 44 24 38 31 ed",
        kind="ref",
        desc="descriptor setup end; +9 is the `xor ebp,ebp` before frame-probe",
    ),
    # AudioSpecificConfig parser prologue (reads CodecPrivate [rsi]/[rsi+8]).
    # Still present in the Linux binary -- only its caller (the AAC handler)
    # was removed, which is exactly what the Mac binary revealed.
    Signature(
        name="mkv_asc",
        pattern="55 41 56 53 48 83 ec 20 4c 89 c3 48 8b 06 8b 56 08 29 c2",
        kind="ref",
        desc="AudioSpecificConfig parser (orphaned; we restore its caller)",
    ),
    # common finalize: mov rax,[rsp+0x30]; test; je; cmp qword[rax],0; je;
    # cmp [rsp+0x3c],0
    Signature(
        name="mkv_finalize",
        pattern=("48 8b 44 24 30 48 85 c0 0f 84 ?? ?? ?? ?? 48 83 38 00 0f 84 ?? ?? ?? ?? "
                 "83 7c 24 3c 00"),
        kind="ref",
        desc="shared 'add stream' finalize the AAC handler joins",
    ),
    # F's codec dispatch: mov eax,[r15+8]; cmp eax,2; je <ctor arm>; cmp eax,3;
    # je; cmp eax,7.  The 2/3/7 codec-type sequence is unique to F.
    Signature(
        name="mkv_dispatch",
        pattern=("41 8b 47 08 83 f8 02 0f 84 ?? ?? ?? ?? 83 f8 03 0f 84 ?? ?? ?? ?? "
                 "83 f8 07"),
        kind="ref",
        desc="MKV codec-type dispatch (2/3/7 -> FFmpeg ctor; 1 = AAC is missing)",
    ),
]


# --- Opus in Matroska / WebM (--opus) -------------------------------------
#
# The MKV reader has no A_OPUS case at all; Resolve's native Opus decoder is
# only reachable from the QuickTime 'opus' fourcc.  These sites give A_OPUS a
# new codec_type (8) end to end.  All are located-only (kind="ref") and feed
# addresses to the opusadd trampolines; nothing is written in place.

OPUS_SIGNATURES = [
    # The 6-character CodecID arm: mov esi,'A_FL'; ...; xor ecx,'AC'; or; jne
    # <skip>.  "A_OPUS" is 6 characters, lands here and is dropped by the jne
    # at +19.
    Signature(
        name="opus_parser",
        pattern=("be 41 5f 46 4c 31 f2 0f b7 49 04 81 f1 41 43 00 00 09 d1 "
                 "0f 85 ?? ?? ?? ??"),
        kind="ref",
        desc="A_FLAC CodecID arm; +19 is the `jne skip` A_OPUS falls into",
    ),
    # MKV getCodecInfo: mov eax,[rdi+0x30]; dec eax; cmp eax,6; ja; jump table.
    Signature(
        name="opus_info",
        pattern="8b 47 30 ff c8 83 f8 06 77 ?? 48 8d 0d ?? ?? ?? ?? 48 63 04 81",
        kind="ref",
        desc="getCodecInfo codec_type->fourcc switch",
    ),
    # ...whose type-1 arm `mov dword [rsi+8],'aac '; jmp <tail>` names the
    # shared tail the Opus arm rejoins.
    Signature(
        name="opus_info_tail",
        pattern="c7 46 08 20 63 61 61 eb ??",
        kind="ref",
        desc="getCodecInfo 'aac ' arm; its short jmp is the shared tail",
    ),
    # Magic-cookie builder, non-AAC tail: cmp rdx,rsi; je <done>; ...;
    # cmp eax,7; jne <done>; mov rdi,rbx; mov rcx,r14; call <vector assign>.
    Signature(
        name="opus_cookie",
        pattern=("48 39 f2 0f 84 ?? ?? ?? ?? 48 81 c1 90 00 00 00 48 39 cb "
                 "0f 84 ?? ?? ?? ?? 83 f8 07 0f 85 ?? ?? ?? ?? 48 89 df "
                 "4c 89 f1 e8 ?? ?? ?? ??"),
        kind="ref",
        desc="cookie builder: FLAC copies CodecPrivate; Opus converts it",
    ),
    # Decoder dispatch gate: mov eax,[r15+8]; cmp eax,7; ja <reject>;
    # mov ecx,0x8e; bt ecx,eax; jae <pcm>.  Types above 7 are rejected here.
    Signature(
        name="opus_gate",
        pattern=("41 8b 47 08 83 f8 07 0f 87 ?? ?? ?? ?? b9 8e 00 00 00 "
                 "0f a3 c1 73 ??"),
        kind="ref",
        desc="dispatch gate; +4 is `cmp eax,7`, +0x17 the compressed path",
    ),
    # Sample index: mov eax,[rbx+0x30]; cmp eax,7; ja; bt 0x70 (PCM);
    # mov [rsp+0x30],r14; jb; bt 0xa (AAC, AC-3); jb <fixed-frames arm>.
    # ...; bt 0x84 (MP3, FLAC); jae <unknown>; <per-packet arm> at +59.
    Signature(
        name="opus_index",
        pattern=("8b 43 30 83 f8 07 0f 87 ?? ?? ?? ?? b9 70 00 00 00 0f a3 c1 "
                 "4c 89 74 24 30 0f 82 ?? ?? ?? ?? b9 0a 00 00 00 0f a3 c1 "
                 "0f 82 ?? ?? ?? ?? b9 84 00 00 00 0f a3 c1 0f 83 ?? ?? ?? ??"),
        kind="ref",
        desc="sample-index switch; +59 is the MP3/FLAC per-packet arm",
    ),
    # Per-packet sample count: mov eax,[rbx+0x30]; cmp eax,7;
    # mov r14,[rsp+0x30]; je <flac>; cmp eax,2; lea r13,[rsp+0x40]; jne <join>
    Signature(
        name="opus_frames",
        pattern=("8b 43 30 83 f8 07 4c 8b 74 24 30 74 ?? "
                 "83 f8 02 4c 8d 6c 24 40 0f 85 ?? ?? ?? ??"),
        kind="ref",
        desc="per-packet sample count (FLAC/MP3 parsers); +21 jne = join",
    ),
    # QuickTime 'opus' arm: cmp reg,'opus'; jne; ...; mov edi,<size>;
    # call <new>; ...; call <OpusDecoder ctor>.  The source of the decoder
    # class size and constructor address.
    Signature(
        name="opus_qt_arm",
        pattern=("41 81 ?? 73 75 70 6f 75 ?? 49 8b 45 00 4c 89 ef 89 ee "
                 "ff 50 60 48 85 c0 0f 84 ?? ?? ?? ?? 48 89 c3 bf ?? ?? ?? ?? "
                 "e8 ?? ?? ?? ?? 49 89 c7 b0 01 48 89 44 24 08 4c 89 ff "
                 "48 89 de e8 ?? ?? ?? ??"),
        kind="ref",
        desc="QuickTime 'opus' arm: native Opus decoder size + constructor",
    ),
    # Codec display name: mov eax,[r15+r13+8]; dec eax; cmp eax,6; ja <none>;
    # lea rcx,<jump table>; movsxd rax,[rcx+rax*4].  The arms set "AAC"/"MP3"/
    # "AC3"/"FLAC"/"LPCM" via std::string::assign; type 8 gets none.
    Signature(
        name="opus_name",
        pattern="43 8b 44 2f 08 ff c8 83 f8 06 0f 87 ?? ?? ?? ?? 48 8d 0d ?? ?? ?? ?? 48 63 04 81",
        kind="ref",
        desc="codec display-name switch (type 8 shows as DUMMY)",
    ),
    # Block start position: roundsd xmm0,xmm0,0xb; cvttsd2si r14,xmm0;
    # mov eax,ecx; mov [rsp+0x90],rax.  +13 is where r14 holds the block's
    # start in samples, before any lacing arithmetic.
    Signature(
        name="opus_delay",
        pattern="66 0f 3a 0b c0 0b f2 4c 0f 2c f0 89 c8 48 89 84 24 90 00 00 00",
        kind="ref",
        desc="block start (samples) -- Opus CodecDelay is subtracted here",
    ),
]


# --- DVD codecs in Matroska (--dvd with --mkv) ------------------------------
#
# MPEG-1/2 Layer I/II audio and MPEG-2 video: the MKV reader recognises
# A_MPEG/L3 and the MP4/MOV path already decodes MPEG-2 ('m2v1'), but neither
# A_MPEG/L2 nor V_MPEG2 has a CodecID case.  Located-only, as above.

DVD_SIGNATURES = [
    # movabs rsi,'A_MPEG/L'; xor rdx,rsi; movzx ecx,[rcx+8]; xor rcx,'3';
    # or rcx,rdx; jne <drop>   -- +24 is the jne, +30 the MP3 arm.
    Signature(
        name="dvd_mpa",
        pattern=("48 be 41 5f 4d 50 45 47 2f 4c 48 31 f2 0f b6 49 08 "
                 "48 83 f1 33 48 09 d1 0f 85 ?? ?? ?? ??"),
        kind="ref",
        desc="A_MPEG/L3 CodecID compare; L2/L1 fall into its jne",
    ),
    # Video CodecID -> decoder key: mov r14,rsi; lea rbx,[rsi+0x78];
    # lea rsi,[rip+..]; mov rdi,rbx; call <string==>   -- the fallback compares.
    Signature(
        name="dvd_vkey",
        pattern="49 89 f6 48 8d 5e 78 48 8d 35 ?? ?? ?? ?? 48 89 df e8",
        kind="ref",
        desc="MKV video CodecID mapper, fallback string compares (rsi = track)",
    ),
    # The Matroska video decoder's codec-registry lookups,
    # registry_find(reg, type=esi, fourcc=rdx, ...): MPEG-2 is registered for
    # the QuickTime type only.  Each pattern ends at the `call`; the patch goes
    # on the instruction after `mov esi, <type>`.
    # lea rcx,[rsp+0x48]; mov rdi,r12; mov esi,r13d; mov rdx,rbp; call  (format)
    Signature(
        name="dvd_reg_fmt",
        pattern="48 8d 4c 24 48 4c 89 e7 44 89 ee 48 89 ea e8",
        kind="ref",
        desc="MKV video format: registry lookup, fourcc spilled at [rsp+0x10]",
    ),
    # mov rdi,[rsp+0x48]; mov esi,r13d; lea rdx,[rsp+0x50]; call  (codec info)
    Signature(
        name="dvd_reg_info",
        pattern="48 8b 7c 24 48 44 89 ee 48 8d 54 24 50 e8",
        kind="ref",
        desc="MKV video codec info: registry lookup, fourcc in r12",
    ),
    # mov rdi,r15; mov esi,ebp; mov rdx,r13; call  (decoder)
    Signature(
        name="dvd_reg_dec",
        pattern="4c 89 ff 89 ee 4c 89 ea e8",
        kind="ref",
        desc="MKV video decoder: registry lookup, fourcc in r12",
    ),
    # Clip Attributes hides "Enable Deinterlacing" when the project setup
    # says so (setup+0x4798 == 2, the getter's result xor 1 is the checkbox's
    # visible flag). Both callers of the video-controls show/hide function:
    #   mov rdi,rax ; call getter ; [mov [rsp+0x56],al] ; xor al,1 ;
    #   xor esi,esi ; cmp dword [rbx+0x158],2     <- refresh: force al = 1
    # On dialog open the mov stores the flag that skips loading the clip's value:
    # hook the mov instead and clear al (then visible = !al = 1).
    # The render still honours the clip's Off (GsTask::CalculateDeinterlaceParams).
    Signature(
        name="dvd_deint_show1",
        pattern="48 89 c7 e8 ?? ?? ?? ?? 88 44 24 56 34 01 31 f6 83 bb 58 01 00 00 02",
        kind="ref",
        desc="Clip Attributes: Enable Deinterlacing visibility (dialog open)",
    ),
    Signature(
        name="dvd_deint_show2",
        pattern="48 89 c7 e8 ?? ?? ?? ?? 34 01 31 f6 83 bb 58 01 00 00 02",
        kind="ref",
        desc="Clip Attributes: Enable Deinterlacing visibility (refresh)",
    ),
    # OK writes Enable Deinterlacing only if the hidden "modified" box is checked,
    # which this mode never does: isChecked(ui+0x318) ; test al,al <- force al = 1
    Signature(
        name="dvd_deint_apply",
        pattern="49 8b 46 30 48 8b b8 18 03 00 00 e8 ?? ?? ?? ?? 84 c0 74 ?? 41 80 7e 41 00",
        kind="ref",
        desc="Clip Attributes: always write Enable Deinterlacing on OK",
    ),
    # The clip's effective deinterlace getter: mode check ; test al,al <- force al = 0
    # so it returns the clip's own flag ([media+0x6fc]) instead of "is interlaced".
    Signature(
        name="dvd_deint_effective",
        pattern="89 c5 48 89 df e8 ?? ?? ?? ?? 84 c0 74 0d 80 bb 10 07 00 00 00",
        kind="ref",
        desc="Clip: Enable Deinterlacing follows the clip's flag",
    ),
]


# --- H.266 / LCEVC / MPEG-H in MP4 (--dtv) ----------------------------------
#
# 'vp09' in MP4 already runs on the FFmpeg-backed video decoder, so 'vvc1' is
# added beside it at each place that lists codecs.  Located-only.

DTV_SIGNATURES = [
    # lea rcx,[rsp+7]; mov edx,<rows>; mov rdi,r15; mov rsi,r14; call insert ; lea rdi
    Signature(
        name="dtv_vmap",
        pattern="48 8d 4c 24 07 ba ?? 00 00 00 4c 89 ff 4c 89 f6 e8 ?? ?? ?? ?? 48 8d 3d",
        kind="ref",
        desc="FFmpeg video decoder: fourcc -> AVCodecID map (r15), rows at r14",
    ),
    # mov rdi,r15; mov esi,'mpgv'; mov rdx,r14; mov ecx,0x10; call add; mov rdi,r15; mov esi,'FFV1'
    Signature(
        name="dtv_factory",
        pattern=("4c 89 ff be 76 67 70 6d 4c 89 f2 b9 10 00 00 00 e8 ?? ?? ?? ?? "
                 "4c 89 ff be 31 56 46 46"),
        kind="ref",
        desc="Video decoder registry: FFmpeg factory (r14) for 'mpgv'",
    ),
    # new info; BtString("vp09"), BtString("VP9"); info ctor(0x2000,'vp09',0x10,...); add
    Signature(
        name="dtv_describe",
        pattern=("bf ?? ?? 00 00 e8 ?? ?? ?? ?? 48 89 c3 48 8d 35 ?? ?? ?? ?? 48 89 e7 "
                 "e8 ?? ?? ?? ?? 48 8d 35 ?? ?? ?? ?? 48 8d 7c 24 38 e8 ?? ?? ?? ?? "
                 "40 b5 01 48 83 ec 08 48 8d 74 24 08 48 8d 54 24 40 48 89 df "
                 "b9 00 20 00 00 41 b8 39 30 70 76 41 b9 10 00 00 00 6a 00 6a 00 6a 01 "
                 "6a 02 6a 0d e8 ?? ?? ?? ?? 48 83 c4 30 31 ed 4c 89 e7 48 89 de "
                 "e8 ?? ?? ?? ?? 48 8d 7c 24 38 e8"),
        kind="ref",
        desc="Codec descriptions: 'vp09' in MP4 (registry in r12)",
    ),
    # mov al,1; cmp rdi,'m2v0'; jle ..; cmp rdi,'m2v1'; je <ret>
    Signature(
        name="dtv_accept",
        pattern="b0 01 48 81 ff 30 76 32 6d 7e ?? 48 81 ff 31 76 32 6d 74 ??",
        kind="ref",
        desc="MP4 reader: accepted inter-frame video codecs",
    ),
    # cmp r12d,'vpcC'; je <store>; cmp r12d,'hvcC'; jne
    Signature(
        name="dtv_config",
        pattern="41 81 fc 43 63 70 76 74 ?? 41 81 fc 43 63 76 68 0f 85",
        kind="ref",
        desc="MP4 video sample entry: codec configuration boxes",
    ),
    # cmp eax,'vp09'; je <known>; jmp <unknown>
    Signature(
        name="dtv_entry",
        pattern="3d 39 30 70 76 0f 84 ?? ?? ?? ?? e9 ?? ?? ?? ?? 4c 8b 74 24 08",
        kind="ref",
        desc="MP4 video sample entry: known codecs",
    ),
    # cmp r12d,'in32'; je; cmp r12d,'lpcm'; je
    Signature(
        name="dtv_dispatch",
        pattern="41 81 fc 32 33 6e 69 0f 84 ?? ?? ?? ?? 41 81 fc 6d 63 70 6c 0f 84",
        kind="ref",
        desc="QuickTime audio dispatch: the branch 'mhm1' takes",
    ),
    # push..; sub rsp,0xe0; mov r14,rdi; lea rbx,[rdi+8]; mov rdi,rbx; call getFourcc
    Signature(
        name="dtv_probe",
        pattern=("55 41 56 53 48 81 ec e0 00 00 00 49 89 fe 48 8d 5f 08 48 89 df e8 "
                 "?? ?? ?? ?? 89 c5 89 c7 e8"),
        kind="ref",
        desc="MP4 opened: VP9 without vpcC is probed from its first sample",
    ),
    # cmp ebp,'hvcC'; je; cmp ebp,'vpcC'; jne <end>; lea r15; mov rdi,r15; call ctor
    Signature(
        name="dtv_info",
        pattern=("81 fd 43 63 76 68 0f 84 ?? ?? ?? ?? 81 fd 43 63 70 76 0f 85 ?? ?? ?? ?? "
                 "4c 8d 7c 24 68 4c 89 ff e8"),
        kind="ref",
        desc="Clip format from the codec configuration box",
    ),
    # cmp r12,r15; jne <known>; test al,al; jne <known>; mov [r13+0x1f0],0x26
    Signature(
        name="dtv_inter",
        pattern="4d 39 fc 75 ?? 84 c0 75 ?? 41 c7 85 f0 01 00 00 26 00 00 00",
        kind="ref",
        desc="MP4 opened: codec name found in the set of inter-coded ones",
    ),
    # mov rdi,[r12+0x78]; lea rsi,[rsp+0xc0]; call avcodec_send_packet; mov r14d,eax; js
    Signature(
        name="dtv_packet",
        pattern=("49 8b 7c 24 78 48 8d b4 24 c0 00 00 00 e8 ?? ?? ?? ?? "
                 "41 89 c6 85 c0 0f 88"),
        kind="ref",
        desc="FFmpeg audio decoder: packet about to be sent",
    ),
    # add [r12+0x28],rcx; imul r13d,[rsp+8]; add r14,r13
    Signature(
        name="dtv_stts",
        pattern="49 01 4c 24 28 44 0f af 6c 24 08 4d 01 ee",
        kind="ref",
        desc="MP4 stts: start of the next run, a 32-bit product that overflows",
    ),
    # mov rcx,[rcx+rdx*8]; test rcx,rcx; je; mov eax,[rcx+0x22c]; ret
    Signature(
        name="dtv_channels",
        pattern="48 8b 0c d1 48 85 c9 74 06 8b 81 2c 02 00 00 c3",
        kind="ref",
        desc="MP4: channel count of an audio track",
    ),
    # push..; sub rsp,0x48; mov rbx,rdi; mov rax,vtable; add rax,0x10; mov [rdi],rax;
    # mov [rdi+8],rsi; mov [rdi+0x10],edx
    Signature(
        name="dtv_reader",
        pattern=("55 41 57 41 56 41 55 41 54 53 48 83 ec 48 48 89 fb 48 c7 c0 ?? ?? ?? ?? "
                 "48 83 c0 10 48 89 07 48 89 77 08 89 57 10 48 89 f7 89 d6 e8"),
        kind="ref",
        desc="MP4: constructor of an audio track's packet reader",
    ),
]


# --- SVG (--svg) -------------------------------------------------------------
#
# '.svg' becomes an extension of the WebP format, drawn as one when it is opened.

SVG_SIGNATURES = [
    # mov edx,<size>; mov rdi,r14; call memcpy; lea rdi,<map>; mov edx,<rows>;
    # mov rsi,r14; call <map from rows>; lea rdi,<dtor>; lea rsi,<map>; lea rdx; call atexit
    Signature(
        name="svg_format",
        pattern=("ba d8 09 00 00 4c 89 f7 e8 ?? ?? ?? ?? 48 8d 3d ?? ?? ?? ?? "
                 "ba 69 00 00 00 4c 89 f6 e8 ?? ?? ?? ?? 48 8d 3d ?? ?? ?? ?? 48 8d 35"),
        kind="ref",
        desc="Extension -> format map, just built from the rows at r14",
    ),
    # push..; sub rsp,0x898; mov ebx,esi; mov r13,rdi; movzx eax,[guard]; test al,al; je
    Signature(
        name="svg_media",
        pattern=("55 41 57 41 56 41 55 41 54 53 48 81 ec 98 08 00 00 89 f3 49 89 fd "
                 "0f b6 05 ?? ?? ?? ?? 84 c0 0f 84"),
        kind="ref",
        desc="Is this file name (std::string in rdi) a media file?",
    ),
    # mov rcx,[rsp]; lea rbx,[rcx+0x48]; mov rax,[rcx+0x30]; mov [rcx+0x48],rax;
    # mov [rcx+0x50],rbp; mov rdi,rbx; xor esi,esi; xor edx,edx; mov ecx,0x107
    Signature(
        name="svg_draw",
        pattern=("48 8b 0c 24 48 8d 59 48 48 8b 41 30 48 89 41 48 48 89 69 50 "
                 "48 89 df 31 f6 31 d2 b9 07 01 00 00 e8"),
        kind="ref",
        desc="WebP reader: whole file in memory, about to be parsed",
    ),
]
