# 3D HOME menu banner (banner.cgfx)

`port/3ds/cia/banner.cgfx` is the .cia's HOME menu banner: the title logo as a solid 3D model that rocks gently from
side to side (4 s loop) and shows depth with the 3D slider. It is made from the hand-drawn vector logo (the same art
as `src/plat/logo_vector_data.h`); nothing comes from the ROM. `make cia` packs it with bannertool
(`makebanner -ci`); `make cia BANNER3D=0` goes back to the flat `banner.png`. CI needs nothing new: only the finished
`banner.cgfx` is used there. Rebuild it by hand when the art changes.

## Files

| File | What |
|---|---|
| `front.svg` | The vector logo without its two drawn extrusion layers (the model's side walls replace them), with 4 units of margin. |
| `render.js` | Renders an SVG with Chromium (Playwright): `node render.js in.svg out.png width height`. |
| `make_banner_gltf.py` | Logo picture -> glTF scene: front cap (triangulated outline, textured), side walls in the logo's own orange step and dark extrusion colours with baked shading, dark back cap. Node `world` carries a rigid rock (+/-16 degrees) and bob. |
| `convert_banner_cgfx.py` | glTF -> CGFX with pycgfx, then the patches below, then the checks. |

## Rebuild

```sh
pip install gltflib pillow numpy opencv-python-headless mapbox-earcut     # PC only, not CI
git clone https://github.com/skyfloogle/pycgfx /tmp/pycgfx && git -C /tmp/pycgfx checkout 1f78850086f3a77c41e07162e842f97a5bf3c18a
cd port/tools/banner3d
node render.js front.svg /tmp/front_8x.png 1344 576
python3 make_banner_gltf.py /tmp/front_8x.png /tmp/banner --tex 512x256 --width 34.5 --yc 1.0 --slot 34.5,17.25,0,1.0,-2.0
python3 convert_banner_cgfx.py /tmp/banner/banner.gltf ../../3ds/cia/banner.cgfx --pycgfx-root /tmp/pycgfx
python3 check_exbanner_tex.py --pycgfx-root /tmp/pycgfx      # the console's extended banner texture vs pycgfx
```

## Extended banner slot (banner B)

`--slot w,h,cx,cy,z` adds a panel on its own node under `world` (it rocks with the logo) whose 256x128 RGBA4 texture
`DKRRacers` is fully transparent, so the banner looks like the logo alone. The console writes
`/ExBanner/COMMON.bin` in the title's extdata (`3ds/exbanner_3ds.c`, header + texture in `3ds/exbanner_tex.h`), and
HOME swaps that texture in by name (3dbrew "Extended Banner"; Mii Maker does the same). Step 1 is a hardware probe:
Test run > HOME banner test writes a magenta test picture (white up arrow, cyan bar on the right) or removes it.
`check_exbanner_tex.py` builds the console's tiler with gcc and compares it with pycgfx's RGBA4 encoder
(`--break-check`, rule K6, swaps two Z-order bits and must fail).

pycgfx is MIT licensed (Floogle); it is not vendored here.

## Patches after pycgfx, and why

- **Unlit.** The diffuse and specular combiner stages are passed through and the specular lookup removed, so the colours
  are texture x baked vertex colour whatever lights the HOME menu uses (pycgfx's PBR specular washes models white on
  HOME; the hardware-tested ClouDS Music FA banner bypasses the same stage).
- **Full-size texture.** pycgfx shrinks textures over 256 px and stores RGBA4, which bands the logo's gradients. The
  front texture is 512x256: RGB8 if the file stays under the HOME limit, else RGB565 with a 4x4 ordered dither
  (currently RGB565; side by side with RGB8 at 4x zoom it shows no banding). RGBA8 doesn't work on HOME.
- **Rigid mesh nodes.** Each mesh is bound to its node (`mesh_node_name`), as hardware-tested banners do.

## Checks (the script fails the build on any)

- model and animation named `COMMON`; animation members are rigid Transforms only;
- no skinned primitive sets and no bone index/weight streams (soft-skinned banners froze real HOME menus while
  working in emulators);
- size under 0x80000 bytes, the HOME limit for a banner's CGFX (now 452,392).

K6: `--break-check` turns skinning on in one primitive set; the script must stop with
`banner check FAILED: logo_logo_back uses skinning mode 2` (checked 2026-12-10).

## The .cia's SMDH

With `BANNER3D=1` the .cia gets its own copy of the SMDH (`dkr_cia.smdh`) with the "allow 3D" (0x4) and
"extended banner" (0x20) flags added, as the hardware-tested 3D banners set them; the .3dsx keeps smdhtool's flags.
`CIA_SMDH_FLAGS=0` leaves them out.

## Not yet checked on a console

Whether HOME shows it in 3D on Old and New 3DS, and how long the first load takes. If it shows nothing, rebuild with
`BANNER3D=0` (flat banner) and report what HOME showed.
