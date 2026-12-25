#!/usr/bin/env python3
"""Refuse a 3D HOME menu banner of a kind known to crash or freeze a real HOME menu (standard library only).

    check_banner_cgfx.py banner.cgfx                a finished CGFX, as rules.mk packs it with BANNER3D=1
    check_banner_cgfx.py --selftest good.cgfx       rule K6: breaks a passing file once per rule; each must be reported

An emulator draws such banners fine, so passing here never replaces selecting the title on both consoles.
Every rule comes from a console failure or limit that another project wrote down (README.md, "What crashes HOME"):
- a see-through (blended) material: a large see-through card froze HOME (GabeSud0/pokeplatinum-3ds);
- a mesh that doesn't name its node, or a name lookup that ends on another entry (ankushKun/3dsDL, CBC for YANBF);
- too much geometry crashed HOME: over 3052 triangles or 431 KB, the most seen working (ClouDS Music FA,
  pokeplatinum-3ds; HOME's own size limit is 512 KB);
- a texture over 256 pixels or not RGBA4 / ETC1A4: none seen working (pycgfx itself shrinks to 256);
- a skinned primitive set (GBAtemp 683412).
"""
import struct
import sys

LARGEST_SEEN_WORKING, MAX_TRIS, MAX_TEXTURE = 431 * 1024, 3052, 256
TEXTURE_FORMATS = {4: "RGBA4", 13: "ETC1A4"}
BLEND_OFF = 0x01010000  # a material's blend word at 0x148: source x 1 + destination x 0


class Cgfx:
    def __init__(self, data):
        self.d = data

    def u32(self, o):
        return struct.unpack_from("<I", self.d, o)[0]

    def ptr(self, o):  # pointers are relative to their own place; 0 = none
        v = struct.unpack_from("<i", self.d, o)[0]
        return o + v if v else 0

    def text(self, o):
        p = self.ptr(o)
        return self.d[p:self.d.index(b"\0", p)] if p else b""

    def items(self, o):  # a list: count, pointer to pointers
        p = self.ptr(o + 4)
        return [self.ptr(p + 4 * i) for i in range(self.u32(o))]

    def nodes(self, p):  # a DICT's nodes: (reference bit, left, right, name, content); node 0 is the root
        n = self.u32(p + 8)
        return [struct.unpack_from("<IHH", self.d, o) + (self.text(o + 8), self.ptr(o + 12))
                for o in range(p + 12, p + 12 + 16 * (n + 1), 16)]

    def table(self, o):  # count, pointer to DICT -> {name: content}
        return {n[3]: n[4] for n in self.nodes(self.ptr(o + 4))[1:]} if self.u32(o) else {}

    def dicts(self):
        p = self.d.find(b"DICT")
        while p >= 0:
            if self.u32(p + 4) == 28 + 16 * self.u32(p + 8):
                yield p
            p = self.d.find(b"DICT", p + 4)


def lookup(nodes, name):  # the Patricia tree walk HOME does; returns the index it ends on
    last, i = 1 << 32, nodes[0][1]
    while i and nodes[i][0] < last:
        last = nodes[i][0]
        bit = last // 8 < len(name) and name[last // 8] >> (last & 7) & 1
        i = nodes[i][2 if bit else 1]
    return i


def problems(data):
    c, out = Cgfx(data), []
    if data[:4] != b"CGFX":
        return ["not a CGFX file"]
    if len(data) > LARGEST_SEEN_WORKING:
        out.append(f"{len(data)} bytes, the largest seen working is {LARGEST_SEEN_WORKING}")
    for p in c.dicts():
        nodes = c.nodes(p)
        for i, n in enumerate(nodes[1:], 1):
            if lookup(nodes, n[3]) != i:
                out.append(f"looking up '{n[3].decode()}' ends on another entry (table at 0x{p:x})")
    for name, t in c.table(0x24).items():
        w, h, fmt = c.u32(t + 0x1C), c.u32(t + 0x18), c.u32(t + 0x34)
        if max(w, h) > MAX_TEXTURE:
            out.append(f"texture '{name.decode()}' is {w}x{h}, over {MAX_TEXTURE}")
        if fmt not in TEXTURE_FORMATS:
            out.append(f"texture '{name.decode()}' has format {fmt}, not one seen working")
    model = c.table(0x1C).get(b"COMMON")
    anim = c.table(0x1C + 8 * 9).get(b"COMMON")
    if not model or not anim:
        return out + ["the model and the skeletal animation must both be named COMMON"]
    owners = [c.text(m + 0x70) for m in c.items(model + 0xB4)]
    if not all(owners):
        out.append("a mesh doesn't name its node")
    for name, m in c.table(model + 0xBC).items():
        if c.u32(m + 0x148) != BLEND_OFF:
            out.append(f"material '{name.decode()}' is see-through (blended)")
    tris = 0
    for shape in c.items(model + 0xC4):
        for ps in c.items(shape + 0x2C):
            if c.u32(ps + 8):
                out.append("a primitive set is skinned")
            for prim in c.items(ps + 0xC):
                for s in c.items(prim):
                    tris += c.u32(s + 8) // (2 if c.u32(s) == 0x1403 else 1) // 3
    if tris > MAX_TRIS:
        out.append(f"{tris} triangles, over {MAX_TRIS}")
    return out


def selftest(good):
    if problems(good):
        sys.exit("selftest: the file must pass first: " + "; ".join(problems(good)))
    c = Cgfx(good)
    model = c.table(0x1C)[b"COMMON"]
    mesh, ps = c.items(model + 0xB4), c.items(c.items(model + 0xC4)[0] + 0x2C)[0]
    stream = c.items(c.items(ps + 0xC)[0])[0]
    root = c.ptr(model + 0xC0) + 12
    texture = next(iter(c.table(0x24).values()))
    material = next(iter(c.table(model + 0xBC).values()))

    def poke(*edits):
        b = bytearray(good)
        for o, v in edits:
            struct.pack_into("<i", b, o, v)
        return bytes(b)

    broken = {
        "see-through": poke((material + 0x148, 0x76760000)),
        "name its node": poke((mesh[0] + 0x70, 0)),
        "another entry": poke((root + 4, 0)),
        "skinned": poke((ps + 8, 2)),
        "triangles": poke((stream + 8, 3 * 2 * (MAX_TRIS + 1))),
        "over 256": poke((texture + 0x1C, 512)),
        "has format": poke((texture + 0x34, 3)),
        "largest seen working": good + bytes(LARGEST_SEEN_WORKING),
        "named COMMON": poke((0x1C + 8 * 9, 0)),
    }
    for want, data in broken.items():
        got = problems(data)
        if not any(want in g for g in got):
            sys.exit(f"selftest FAILED: the '{want}' break was not reported (got {got})")
        print(f"  broke '{want}': reported")


if __name__ == "__main__":
    args = [x for x in sys.argv[1:] if x != "--selftest"]
    if len(args) != 1:
        sys.exit(__doc__)
    raw = open(args[0], "rb").read()
    if "--selftest" in sys.argv:
        selftest(raw)
    elif problems(raw):
        sys.exit(f"banner check FAILED, {args[0]} would risk a HOME menu crash:\n  " + "\n  ".join(problems(raw)))
    else:
        print(f"{args[0]}: no known HOME menu crash cause ({len(raw)} bytes); still test it on both consoles")
