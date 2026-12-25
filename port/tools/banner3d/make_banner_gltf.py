#!/usr/bin/env python3
"""Build the 3D HOME menu banner scene (glTF) from the hand-drawn vector logo.

Input: a high-res render of the logo's front layers (front_8x.png, the SVG without its two drawn
extrusion layers) at SCALE px per SVG unit. Output: banner.gltf + banner.bin + two front textures.

The logo becomes a real solid: the front cap carries the logo picture, the side walls are the
logo's own extrusion colours (orange step at the front, dark brown behind), the back cap is dark.
Shading is baked into vertex colours and every material is unlit, so the HOME menu's lights can't
wash it out (see convert step). Rigid animation only (no skinning): a slow rock and a small bob.

The logo picture is 508x256 texels, cut into a left and a right 256x256 texture that share four columns, because no
banner seen working on a console has a texture over 256 pixels (README.md, "What crashes HOME").
"""
import argparse, json, math, struct, base64
import numpy as np, cv2, mapbox_earcut as earcut
from PIL import Image

ap = argparse.ArgumentParser()
ap.add_argument("front_png")
ap.add_argument("out_dir")
ap.add_argument("--scale", type=float, default=8.0, help="px per SVG unit in front_png")
ap.add_argument("--width", type=float, default=26.0, help="logo width in banner units (~10 px each)")
ap.add_argument("--depth", type=float, default=1.3, help="extrusion depth in banner units")
ap.add_argument("--yc", type=float, default=1.6, help="logo centre height")
ap.add_argument("--rock", type=float, default=16.0, help="rock angle, degrees each way")
ap.add_argument("--bob", type=float, default=0.25)
ap.add_argument("--period", type=float, default=4.0, help="seconds per loop")
ap.add_argument("--eps", type=float, default=2.0, help="contour simplify, px of front_png")
a = ap.parse_args()

im = np.array(Image.open(a.front_png).convert("RGBA")).astype(np.float32)
H, W = im.shape[:2]
alpha = im[..., 3]
mask = (alpha >= 128).astype(np.uint8)
ys, xs = np.where(mask > 0)
x0, x1, y0, y1 = xs.min(), xs.max() + 1, ys.min(), ys.max() + 1
s = a.width / (x1 - x0)                      # banner units per px
cx, cy = (x0 + x1) / 2, (y0 + y1) / 2
def to_xy(p):  # px -> banner units, y up
    return np.stack([(p[:, 0] - cx) * s, -(p[:, 1] - cy) * s + a.yc], 1)

# ---- texture: crop the silhouette box (+2 px pad), fit in TW x TH, bleed colour outward
TW, TH = 508, 256  # both halves together: columns 0-255 and 252-507
pad = 2 * W / TW
bx0, by0, bx1, by1 = x0 - pad, y0 - pad, x1 + pad, y1 + pad
k = min(TW / (bx1 - bx0), TH / (by1 - by0))
tw, th = (bx1 - bx0) * k, (by1 - by0) * k
ox, oy = (TW - tw) / 2, (TH - th) / 2
# premultiplied downsample of the crop
crop = Image.fromarray(im.astype(np.uint8)).crop((int(bx0), int(by0), int(math.ceil(bx1)), int(math.ceil(by1))))
pm = np.array(crop).astype(np.float32)
pm[..., :3] *= pm[..., 3:4] / 255
small = np.array(Image.fromarray(np.zeros((1, 1), np.uint8)))  # placeholder
def resize_f(arr, size):
    chans = [np.array(Image.fromarray(arr[..., i]).resize(size, Image.BOX)) for i in range(arr.shape[2])]
    return np.stack(chans, 2)
sz = (int(round(tw)), int(round(th)))
pm_s = resize_f(pm, sz)
tex = np.zeros((TH, TW, 4), np.float32)
ix, iy = int(round(ox)), int(round(oy))
tex[iy:iy + sz[1], ix:ix + sz[0]] = pm_s
# bleed: repeatedly blur premultiplied colour into empty texels
rgb, al = tex[..., :3].copy(), tex[..., 3].copy()
filled = al > 0
cur_rgb, cur_a = rgb.copy(), al.copy()
for _ in range(24):
    b_rgb = cv2.blur(cur_rgb, (3, 3)); b_a = cv2.blur(cur_a, (3, 3))
    cur_rgb = np.where(filled[..., None], cur_rgb, b_rgb); cur_a = np.where(filled, cur_a, b_a)
    filled = filled | (cur_a > 1e-3)
out_rgb = np.where(cur_a[..., None] > 1e-3, cur_rgb / np.maximum(cur_a[..., None], 1e-3) * 255, 0)
# RGBA4 is the format banners are known to work with: a 4x4 ordered dither keeps its 16 levels from banding
bayer = np.array([[0, 8, 2, 10], [12, 4, 14, 6], [3, 11, 1, 9], [15, 7, 13, 5]], np.float32) / 16 - 15 / 32
dither = np.tile(bayer, (TH // 4, TW // 4))[..., None]
tex_img = Image.fromarray((np.clip(np.round(out_rgb / 17 + dither), 0, 15) * 17).astype(np.uint8), "RGB")
HALVES = (("l", 0), ("r", TW - 256))  # name, first column
CUT = TW / 2  # where the front face changes texture, in texels
def to_uv(p, first):  # px of front_png -> uv in the half that starts at column first (glTF: v down from top)
    return np.stack([((p[:, 0] - bx0) * k + ix - first) / 256, ((p[:, 1] - by0) * k + iy) / TH], 1)
cut_px = bx0 + (CUT - ix) / k
def clip(poly, keep_left):  # the part of a triangle on one side of the cut, as a convex polygon
    out = []
    for p, q in zip(poly, np.roll(poly, -1, 0)):
        inside_p, inside_q = ((v[0] <= cut_px) if keep_left else (v[0] >= cut_px) for v in (p, q))
        if inside_p:
            out.append(tuple(p))
        if inside_p != inside_q and p[0] != cut_px and q[0] != cut_px:
            t = (cut_px - p[0]) / (q[0] - p[0])
            out.append((cut_px, p[1] + t * (q[1] - p[1])))
    return out

# ---- contours (outer + holes), simplified
cs, hier = cv2.findContours(mask, cv2.RETR_CCOMP, cv2.CHAIN_APPROX_NONE)
hier = hier[0]
def simp(c):
    c = cv2.approxPolyDP(c, a.eps, True)[:, 0, :].astype(np.float64)
    return c
def area(p):
    return 0.5 * np.sum(p[:, 0] * np.roll(p[:, 1], -1) - np.roll(p[:, 0], -1) * p[:, 1])
rings = []  # (outer, [holes]) in px, outer CCW in y-up (= CW in y-down px), holes opposite
for i, c in enumerate(cs):
    if hier[i][3] != -1:
        continue
    outer = simp(c)
    holes = []
    j = hier[i][2]
    while j != -1:
        h = simp(cs[j])
        if len(h) >= 3 and abs(area(h)) > 4:
            holes.append(h)
        j = hier[j][0]
    rings.append((outer, holes))

# y-up area sign = -(px area). want outer CCW in y-up => px area < 0
def orient(p, ccw_yup):
    yup_area = -area(p)
    if (yup_area > 0) != ccw_yup:
        p = p[::-1]
    return p

PARTS = ("front_l", "front_r", "side", "back")
BUF = {k: ([], [], [], []) for k in PARTS}
IDX = {k: [] for k in PARTS}
def add(prim, pos, nrm, col, uv):
    P, N, C, UV = BUF[prim]
    base = len(P)
    P.extend(pos); N.extend(nrm); C.extend(col); UV.extend(uv)
    return base

zf, zb = a.depth / 2, -a.depth / 2
L = np.array([-0.35, 0.75, 0.55]); L /= np.linalg.norm(L)
ORANGE = np.array([0xb8, 0x5a, 0x08]) / 255
DARK = np.array([0x4a, 0x12, 0x00]) / 255
def shade(n, base):
    d = max(0.0, float(np.dot(n, L)))
    return np.clip(base * (0.62 + 0.55 * d), 0, 1)

side_ids = {}
def side_vertex(pos, nrm, col):  # neighbouring faces share a vertex when nothing about it differs
    key = tuple(np.round((*pos, *nrm, *col), 5))
    if key not in side_ids:
        side_ids[key] = add("side", [pos], [tuple(nrm)], [col], [(0, 0)])
    return side_ids[key]

tri_count = 0
for outer, holes in rings:
    outer = orient(outer, True)
    holes = [orient(h, False) for h in holes]
    allp = np.concatenate([outer] + holes)
    ends = np.cumsum([len(outer)] + [len(h) for h in holes]).astype(np.uint32)
    tris = np.array(earcut.triangulate_float64(allp, ends)).reshape(-1, 3)
    xy = to_xy(allp)
    # earcut winding check: want CCW in y-up for the front
    t0 = tris[0]
    pa, pb, pc = xy[t0[0]], xy[t0[1]], xy[t0[2]]
    if (pb[0] - pa[0]) * (pc[1] - pa[1]) - (pb[1] - pa[1]) * (pc[0] - pa[0]) < 0:
        tris = tris[:, ::-1]
    n = len(allp)
    for half, first in HALVES:
        seen, pts, idx = {}, [], []
        for t in tris:
            poly = clip(allp[t], half == "l")
            ids = []
            for v in poly:
                if v not in seen:
                    seen[v] = len(pts); pts.append(v)
                if seen[v] not in ids:
                    ids.append(seen[v])
            for j in range(1, len(ids) - 1):
                idx.extend((ids[0], ids[j], ids[j + 1]))
        if not idx:
            continue
        pts = np.array(pts)
        b = add("front_" + half, [(x, y, zf) for x, y in to_xy(pts)], [(0, 0, 1)] * len(pts), [(1, 1, 1, 1)] * len(pts),
                to_uv(pts, first).tolist())
        IDX["front_" + half].extend(b + j for j in idx)
        tri_count += len(idx) // 3
    bc = tuple(shade(np.array([0, 0, -1.0]), DARK * 0.8)) + (1,)
    b = add("back", [(x, y, zb) for x, y in xy], [(0, 0, -1)] * n, [bc] * n, [(0, 0)] * n)
    IDX["back"].extend((tris[:, ::-1] + b).ravel().tolist())
    tri_count += len(tris)
    # side walls: two bands (orange step at the front 35%, dark behind), smooth normals at soft corners
    zm = zf - a.depth * 0.35
    for ring in [outer] + holes:
        q = to_xy(ring)
        m = len(q)
        en = []
        for e in range(m):
            d = q[(e + 1) % m] - q[e]
            l = np.hypot(*d) or 1
            en.append(np.array([d[1] / l, -d[0] / l, 0.0]))
        for e in range(m):
            p0, p1 = q[e], q[(e + 1) % m]
            nE = en[e]
            def vn(vi, ne):
                # average with the neighbouring edge if the corner is soft (< 40 deg)
                nb = en[(vi - 1) % m] if ne is None else en[ne % m]
                if np.dot(nb, nE) > math.cos(math.radians(40)):
                    v = nb + nE; return v / np.linalg.norm(v)
                return nE
            n0 = vn(e, (e - 1)); n1 = vn(e + 1, (e + 1))
            for (za, zb2, base) in ((zf, zm, ORANGE), (zm, zb, DARK)):
                c0 = tuple(shade(n0, base)) + (1,); c1 = tuple(shade(n1, base)) + (1,)
                q0, q1, q2, q3 = (side_vertex(*v) for v in (((p0[0], p0[1], za), n0, c0), ((p1[0], p1[1], za), n1, c1),
                                                            ((p1[0], p1[1], zb2), n1, c1), ((p0[0], p0[1], zb2), n0, c0)))
                IDX["side"].extend([q0, q3, q1, q1, q3, q2])
                tri_count += 2

# ---- write glTF
blob = bytearray(); views = []; accs = []
def push(arr, target=None):
    off = len(blob); data = arr.tobytes(); blob.extend(data)
    while len(blob) % 4: blob.append(0)
    v = {"buffer": 0, "byteOffset": off, "byteLength": len(data)}
    if target: v["target"] = target
    views.append(v); return len(views) - 1
def acc(arr, typ, comp, target=None, minmax=False):
    vi = push(arr, target)
    d = {"bufferView": vi, "componentType": comp, "count": int(arr.shape[0]), "type": typ}
    if minmax: d["min"] = arr.min(0).tolist(); d["max"] = arr.max(0).tolist()
    accs.append(d); return len(accs) - 1
prims = []
nverts = 0
for name in PARTS:
    P, N, C, UV = (np.array(x, np.float32) for x in BUF[name])
    nverts += len(P)
    attrs = {"POSITION": acc(P, "VEC3", 5126, 34962, True), "NORMAL": acc(N, "VEC3", 5126, 34962),
             "COLOR_0": acc(C, "VEC4", 5126, 34962)}
    if name.startswith("front"): attrs["TEXCOORD_0"] = acc(UV, "VEC2", 5126, 34962)
    idx = np.array(IDX[name], np.uint16)
    assert len(P) < 65536
    ai = acc(idx, "SCALAR", 5123, 34963)
    prims.append({"attributes": attrs, "indices": ai, "material": PARTS.index(name)})

# animation: rock about Y and bob, sampled 30 fps
fps = 30; nfr = int(round(a.period * fps))
tt = np.arange(nfr + 1, dtype=np.float32) / fps
ang = np.radians(a.rock) * np.sin(2 * np.pi * tt / a.period)
rot = np.stack([np.zeros_like(ang), np.sin(ang / 2), np.zeros_like(ang), np.cos(ang / 2)], 1).astype(np.float32)
tr = np.stack([np.zeros_like(tt), a.bob * np.sin(4 * np.pi * tt / a.period), np.zeros_like(tt)], 1).astype(np.float32)
aT = acc(tt.reshape(-1, 1), "SCALAR", 5126, None, True)
aR = acc(rot, "VEC4", 5126); aTr = acc(tr, "VEC3", 5126)

import os, io
os.makedirs(a.out_dir, exist_ok=True)
for half, first in HALVES:
    tex_img.crop((first, 0, first + 256, TH)).save(os.path.join(a.out_dir, f"logo_front_{half}.png"))
open(os.path.join(a.out_dir, "banner.bin"), "wb").write(bytes(blob))
def unlit(name, tex=None):
    m = {"name": name, "pbrMetallicRoughness": {"metallicFactor": 0.0, "roughnessFactor": 1.0},
         "extensions": {"KHR_materials_unlit": {}}}
    if tex is not None: m["pbrMetallicRoughness"]["baseColorTexture"] = {"index": tex}
    return m
g = {
    "asset": {"version": "2.0", "generator": "dkr make_banner_gltf.py"},
    "extensionsUsed": ["KHR_materials_unlit"],
    "scene": 0,
    "scenes": [{"nodes": [0]}],
    "nodes": [{"name": "world", "children": [1]}, {"name": "logo", "mesh": 0}],
    "meshes": [{"name": "logo", "primitives": prims}],
    "materials": [unlit("logo_front_l", 0), unlit("logo_front_r", 1), unlit("logo_side"), unlit("logo_back")],
    "textures": [{"source": i, "sampler": 0} for i in range(2)],
    "samplers": [{"magFilter": 9729, "minFilter": 9729, "wrapS": 33071, "wrapT": 33071}],
    "images": [{"uri": f"logo_front_{half}.png"} for half, _ in HALVES],
    "buffers": [{"uri": "banner.bin", "byteLength": len(blob)}],
    "bufferViews": views, "accessors": accs,
    "animations": [{"name": "COMMON", "samplers": [
        {"input": aT, "output": aR, "interpolation": "LINEAR"},
        {"input": aT, "output": aTr, "interpolation": "LINEAR"}],
        "channels": [{"sampler": 0, "target": {"node": 1, "path": "rotation"}},
                     {"sampler": 1, "target": {"node": 1, "path": "translation"}}]}],
}
json.dump(g, open(os.path.join(a.out_dir, "banner.gltf"), "w"))
print(f"verts {nverts} tris {tri_count} rings {len(rings)} tex 2x 256x{TH} logo {a.width:.1f}x{(y1-y0)*s:.1f} units")
