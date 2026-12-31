"""The SVG hooks that match names: the row added to Resolve's extension table and
the media-file check.  Drawing needs Resolve's own Qt and libwebp."""
import ctypes
import pathlib
import subprocess

import pytest

SRC = pathlib.Path(__file__).parents[1] / "src/trampoline/opusadd.c"


class Row(ctypes.Structure):
    _fields_ = [("ext", ctypes.c_void_p), ("len", ctypes.c_long), ("format", ctypes.c_uint)]


@pytest.fixture(scope="module")
def lib(tmp_path_factory):
    d = tmp_path_factory.mktemp("svg")
    (d / "stdlib.c").touch()                       # e9patch's; not needed here
    subprocess.run(["gcc", "-w", "-O2", "-shared", "-fPIC", "-fno-strict-aliasing",
                    f"-I{d}", str(SRC), "-o", str(d / "t.so")], check=True)
    return ctypes.CDLL(str(d / "t.so"))


@pytest.mark.parametrize("exts, added", [
    (["avi", "webp", "png"], [("svg", 0x2001)]),
    (["avi", "png"], []),                          # no WebP to borrow from: add nothing
])
def test_format_row(lib, exts, added):
    text = [(ctypes.c_uint * len(e))(*map(ord, e)) for e in exts]
    rows = (Row * len(exts))(*(Row(ctypes.addressof(t), len(e), 0x2000 + i)
                               for i, (e, t) in enumerate(zip(exts, text, strict=True))))
    got = []

    @ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.POINTER(Row), ctypes.c_void_p)
    def insert(_map, row, _value):
        r = row[0]
        got.append((ctypes.string_at(r.ext, r.len * 4).decode("utf-32-le"), r.format))

    lib.svg_format(None, rows, ctypes.c_long(len(exts)), insert)
    assert got == added


@pytest.mark.parametrize("name, svg", [
    (b"a.svg", True), (b"a.SVG", True), (b"/a long folder name/logo.svg", True),
    (b"svg", False), (b"asvg", False), (b"a.svgz", False), (b"a.png", False), (b"", False),
])
def test_media_name(lib, name, svg):
    heap = ctypes.create_string_buffer(name)
    if len(name) <= 22:                            # libc++ std::string, short and long form
        s = bytes([len(name) << 1]) + name
    else:
        s = b"".join(v.to_bytes(8, "little")
                     for v in (len(name) | 1, len(name), ctypes.addressof(heap)))
    buf = ctypes.create_string_buffer(s, 24)
    ptr = ctypes.c_void_p(ctypes.addressof(buf))
    lib.svg_media(ctypes.byref(ptr))
    assert (ptr.value != ctypes.addressof(buf)) == svg
    if svg:
        assert ctypes.string_at(ptr.value, 6) == b"\x0a.webp"
