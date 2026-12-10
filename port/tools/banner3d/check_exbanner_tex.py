#!/usr/bin/env python3
"""PC check of the console's extended banner texture (port/3ds/exbanner_tex.h).

Builds exbanner_tex.h's tiler with gcc, runs it on the probe's test picture, and compares the bytes with pycgfx's own
RGBA4 encoder (the one that made the DKRRacers slot in banner.cgfx), so the console writes what HOME's GPU reads.
Also checks the header fields and writes the test picture as PNG (for the preview).
--break-check (rule K6): the C tiler swaps two Z-order bits; the check must fail.
"""
import argparse, subprocess, sys, tempfile
from pathlib import Path

ap = argparse.ArgumentParser()
ap.add_argument("--pycgfx-root", type=Path, required=True)
ap.add_argument("--png", type=Path, help="write the test picture here")
ap.add_argument("--break-check", action="store_true")
a = ap.parse_args()
sys.path.insert(0, str(a.pycgfx_root.resolve()))
from PIL import Image
from cgfx import swizzler
from cgfx.txob import TextureFormat

here = Path(__file__).resolve().parent
hdr = here.parent.parent / "3ds" / "exbanner_tex.h"
src = r'''
#include <stdio.h>
#include <stdlib.h>
#include "exbanner_tex.h"
int main(void) {
    static uint8_t rgba[EXBANNER_W * EXBANNER_H * 4], file[EXBANNER_FILE_BYTES];
    exbanner_test_picture(rgba);
    exbanner_header(file);
    exbanner_tile(rgba, file + EXBANNER_HEADER);
    fwrite(rgba, 1, sizeof(rgba), stdout);
    fwrite(file, 1, sizeof(file), stdout);
    return 0;
}
'''
with tempfile.TemporaryDirectory() as d:
    text = hdr.read_text()
    if a.break_check:
        text = text.replace("((ix & 2) << 1) | ((iy & 2) << 2)", "((ix & 2) << 2) | ((iy & 2) << 1)")
        assert "((ix & 2) << 2)" in text
    (Path(d) / "exbanner_tex.h").write_text(text)
    (Path(d) / "t.c").write_text(src)
    subprocess.run(["gcc", "-Wall", "-Werror", "-std=gnu99", "-I", d, "-o", f"{d}/t", f"{d}/t.c"], check=True)
    out = subprocess.run([f"{d}/t"], check=True, capture_output=True).stdout

W, H = 256, 128
rgba, file = out[:W * H * 4], out[W * H * 4:]
im = Image.frombytes("RGBA", (W, H), rgba)
if a.png:
    im.save(a.png)
ref = swizzler.to_txob(im.transpose(Image.Transpose.FLIP_TOP_BOTTOM), TextureFormat.RGBA4).pixel_based_image.data
errors = []
if len(file) != 0x224 + len(ref):
    errors.append(f"file is {len(file)} bytes, want {0x224 + len(ref)}")
tex = file[0x224:]
diff = sum(1 for i in range(0, min(len(tex), len(ref)), 2) if tex[i:i + 2] != ref[i:i + 2])
if diff:
    errors.append(f"{diff} of {len(ref) // 2} texels differ from pycgfx's RGBA4")
h = file[:0x224]
want = {"width": (int.from_bytes(h[0:2], "little"), W), "height": (int.from_bytes(h[2:4], "little"), H),
        "format": (int.from_bytes(h[4:6], "little"), 4), "year": (int.from_bytes(h[6:10], "little"), 2099),
        "month": (int.from_bytes(h[10:12], "little"), 12), "day": (int.from_bytes(h[12:14], "little"), 31),
        "name": (h[0xE:0x24].rstrip(b"\0"), b"DKRRacers"), "comment": (h[0x24:0x224].strip(b"\0"), b"")}
errors += [f"header {k} is {v[0]!r}, want {v[1]!r}" for k, v in want.items() if v[0] != v[1]]
if errors:
    raise SystemExit("exbanner check FAILED: " + "; ".join(errors))
print(f"exbanner check ok: {len(file)} bytes, {len(ref) // 2} texels match pycgfx RGBA4, header ok")
