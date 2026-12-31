"""The parts installed beside the binary patch: libs/dtv, the HDR project preset
and the KDE viewer effect.

Run: python -m pytest tests/   (PYTHONPATH=.:vendor/pylibs)
"""
import os
import re
import shutil
import subprocess
import zipfile
import zlib

import pytest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PRESET = os.path.join(ROOT, "src", "hdr-project")
DRT = os.path.join(PRESET, "New HDR MPEG-H project.drt")


def test_revert_removes_ours_and_keeps_the_users_scripts(tmp_path):
    scripts = tmp_path / "Fusion" / "Scripts" / "Utility"
    dtv = tmp_path / "libs" / "dtv" / "lib"
    for d in (tmp_path / "bin", scripts, dtv):
        d.mkdir(parents=True)
    shutil.copy(shutil.which("bash"), tmp_path / "bin" / "resolve")
    (dtv / "librlp_dtv.so").touch()
    for f in os.listdir(PRESET):
        shutil.copy(os.path.join(PRESET, f), scripts)
    (scripts / "mine.lua").write_text("-- user's\n")
    subprocess.run([os.path.join(ROOT, "aac-patch-tree"), "revert", str(tmp_path)],
                   check=True, capture_output=True)
    assert not (tmp_path / "libs" / "dtv").exists()
    assert os.listdir(scripts) == ["mine.lua"]


def test_project_template_carries_no_personal_data():
    """Resolve writes home paths and a machine id into every .drt it exports."""
    with zipfile.ZipFile(DRT) as z:
        for name in z.namelist():
            data = z.read(name)
            blobs = [data] + [bytes.fromhex(m[: len(m) // 2 * 2].decode())
                              for m in re.findall(rb"[0-9a-fA-F]{40,}", data)]
            for b in list(blobs):
                for m in re.finditer(rb"\x78[\x01\x5e\x9c\xda]", b):
                    try:
                        blobs.append(zlib.decompressobj().decompress(b[m.start():]))
                    except zlib.error:
                        pass
            for b in blobs:
                assert not re.search(rb"/home/|/mnt/|/Users/", b.replace(b"\0", b"")), name
            assert not re.search(rb"<(SysId|User)>[^<]", data), name


@pytest.mark.parametrize("tools", [True, False])
def test_kwin_effect_install_and_remove(tmp_path, tools):
    log, bindir = tmp_path / "log", tmp_path / "bin"
    bindir.mkdir()
    for t in ("kwriteconfig6", "qdbus6"):
        (bindir / t).write_text(f'#!/bin/sh\necho "{t} $*" >> "{log}"\n')
        (bindir / t).chmod(0o755)
    if not tools:
        (bindir / "qdbus6").write_text("#!/bin/sh\nexit 1\n")    # KWin not answering
    env = dict(os.environ, HOME=str(tmp_path), XDG_DATA_HOME=str(tmp_path / "data"),
               PATH=f"{bindir}:{os.environ['PATH']}")
    setup = os.path.join(ROOT, "src", "kwin-hdr", "setup.sh")
    effect = tmp_path / "data" / "kwin" / "effects" / "rlp_resolve_hdr"
    subprocess.run([setup, "install"], check=True, env=env)
    assert (effect / "metadata.json").is_file()
    assert "rlp_resolve_hdrEnabled true" in log.read_text()
    subprocess.run([setup, "remove"], check=True, env=env)
    assert not effect.exists()
    assert "rlp_resolve_hdrEnabled --delete" in log.read_text()
