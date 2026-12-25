# 3D HOME menu banner (banner.cgfx)

`port/3ds/cia/banner.cgfx` is a 3D HOME menu banner for the .cia: the title logo as a solid 3D model that rocks gently from
side to side (4 s loop) and shows depth with the 3D slider. It is made from the hand-drawn vector logo (the same art
as `src/plat/logo_vector_data.h`); nothing comes from the ROM. `make cia` packs it with bannertool
(`makebanner -ci`); `make cia BANNER3D=0` uses the flat `banner.png`. Rebuild it by hand when the art changes. The one
in the first 0.4 `dkr.cia` froze players' HOME menus (issue #762): read "What crashes HOME" before changing it.

## Files

| File | What |
|---|---|
| `front.svg` | The vector logo without its two drawn extrusion layers (the model's side walls replace them), with 4 units of margin. |
| `render.js` | Renders an SVG with Chromium (Playwright): `node render.js in.svg out.png width height`. |
| `make_banner_gltf.py` | Logo picture -> glTF scene: front cap (triangulated outline, textured), side walls in the logo's own orange step and dark extrusion colours with baked shading, dark back cap. Node `logo` carries a rigid rock (+/-16 degrees) and bob. |
| `check_banner_cgfx.py` | Refuses a finished CGFX of a kind known to crash HOME. Every build with the 3D banner runs it. |
| `convert_banner_cgfx.py` | glTF -> CGFX with pycgfx, then the patches below, then the checks. |

## Rebuild

```sh
pip install gltflib pillow numpy opencv-python-headless mapbox-earcut     # PC only, not CI
git clone https://github.com/skyfloogle/pycgfx /tmp/pycgfx && git -C /tmp/pycgfx checkout 1f78850086f3a77c41e07162e842f97a5bf3c18a
cd port/tools/banner3d
node render.js front.svg /tmp/front_8x.png 1344 576
python3 make_banner_gltf.py /tmp/front_8x.png /tmp/banner --width 25.875 --depth 0.975 --bob 0.1875 --yc 1.0
python3 convert_banner_cgfx.py /tmp/banner/banner.gltf ../../3ds/cia/banner.cgfx --pycgfx-root /tmp/pycgfx
python3 check_banner_cgfx.py ../../3ds/cia/banner.cgfx
```

HOME draws one unit as ten pixels of the 400-pixel top screen, and turns the whole model, so the ends come closer to
the viewer than the preview shows. 34.5 units wide looked zoomed in on a console; 25.875 is 259 pixels, about as wide as
bannertool's flat picture (26 units).

## Extended banner (banner B) is out

The transparent `DKRRacers` panel that let the console swap in its own picture (`3ds/exbanner_3ds.c`) is gone from the
model, and so is the SMDH's "extended banner" flag, so the probe's file in extdata has nothing to change. It was a large
see-through panel, the one thing here that another project saw freeze HOME. `check_exbanner_tex.py` still checks the
console's tiler against pycgfx's RGBA4.

pycgfx is MIT licensed (Floogle); it is not vendored here.

## Patches after pycgfx, and why

- **Unlit.** The diffuse and specular combiner stages are passed through and the specular lookup removed, so the colours
  are texture x baked vertex colour whatever lights the HOME menu uses (pycgfx's PBR specular washes models white on
  HOME; the hardware-tested ClouDS Music FA banner bypasses the same stage).
- **Rigid mesh nodes.** Each mesh is bound to its node (`mesh_node_name`), as hardware-tested banners do.

## Checks (the script fails the build on any)

- model and animation named `COMMON`; animation members are rigid Transforms only;
- no skinned primitive sets and no bone index/weight streams (soft-skinned banners froze real HOME menus while
  working in emulators);
- textures RGBA4, 256x256 at most;
- size under 0x80000 bytes, the HOME limit for a banner's CGFX.

K6: `--break-check` turns skinning on in one primitive set; the script must stop with
`banner check FAILED: logo_logo_back uses skinning mode 2` (checked 2026-12-25).

## The .cia's SMDH

With the 3D banner the .cia gets its own copy of the SMDH (`dkr_cia.smdh`) with the "allow 3D" (0x4) flag added; the
.3dsx keeps smdhtool's flags. `CIA_SMDH_FLAGS=0` leaves it out.

## What crashes HOME

HOME runs the model as soon as the title is selected, so a bad one freezes it with no way to open or delete the title
from there. Emulators draw such banners fine. HOME also keeps a title's old banner: **delete the title before
installing a build with another banner**, or the test shows the old one.

The banner in the first 0.4 `dkr.cia` differed from banners that work on consoles in these ways. Nobody has bisected it
on a console, so which one froze HOME is not proven; the new file has none of them and
ran without a freeze on ChrisAP's console (2026-12-25, console not named).

| | First 0.4 (froze) | Now | Seen on a console by other projects |
|---|---|---|---|
| See-through panel | 34.5 x 17.25, behind the logo, not marked translucent | none | A large one froze HOME ([pokeplatinum-3ds](https://github.com/GabeSud0/pokeplatinum-3ds/blob/main/tools/banner3d/README.md)) |
| File size | 522,440 bytes | 365,528 | Largest that worked: about 431 KB (same) |
| Logo texture | one 512x256, RGB565 | two 256x256, RGBA4 | None over 256; RGBA4 or ETC1A4 |
| Vertices / triangles | 3,834 / 2,300 | 1,700 / 1,466 | 3,052 triangles work ([ClouDS Music FA](https://github.com/Epic0522/ClouDS-Music-FA)); 4x the geometry crashed pokeplatinum-3ds |
| "Extended banner" flag with the title's own extdata | yes | no flag | Others set the flag without extdata, or leave it out |

`check_banner_cgfx.py` refuses the first four, plus broken name lookups, unnamed mesh nodes and skinning. K6:
`--selftest good.cgfx` breaks a passing file once per rule. Passing it is not a hardware test: delete the title,
restart, install, check that the logo on HOME is the 3D one (a flat picture means HOME kept the old banner and the
test doesn't count), then move the cursor on and off it at least 10 times, on an Old and a New 3DS.
