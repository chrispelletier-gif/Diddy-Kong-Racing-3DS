#!/usr/bin/env python3
"""banner.gltf -> banner.cgfx for the HOME menu, with the patches a hardware-safe banner needs.

Uses pycgfx (MIT, github.com/skyfloogle/pycgfx, pinned commit in README) for the conversion, then:
- every material unlit: the diffuse and specular combiner stages are bypassed and the specular
  lookup removed, so the picture is texture x baked vertex colour, whatever lights HOME uses
  (the same bypass the hardware-tested ClouDS Music FA banner uses for its specular stage);
- checks: textures 256x256 RGBA4 at most, model and animation named COMMON, no skinning, no bone index/weight streams, rigid
  Transform members only, decompressed size under 0x80000 (the HOME limit).
"""
import argparse, sys
from pathlib import Path

ap = argparse.ArgumentParser()
ap.add_argument("input_gltf", type=Path)
ap.add_argument("output_cgfx", type=Path)
ap.add_argument("--pycgfx-root", type=Path, required=True)
ap.add_argument("--break-check", action="store_true", help="K6: leave skinning on one set; the check must fail")
a = ap.parse_args()

sys.path.insert(0, str(a.pycgfx_root.resolve()))
import gltflib
import main as pycgfx
from cgfx.mtob import FragmentLightingFlags
from cgfx.canm import CANMBoneTransform, PrimitiveType
from cgfx.primitives import VertexAttributeUsage
from cgfx.txob import TextureFormat

gltf = gltflib.GLTF.load(str(a.input_gltf.resolve()), load_file_resources=True)
cgfx = pycgfx.convert_gltf(gltf)

def fail(msg):
    raise SystemExit("banner check FAILED: " + msg)

model = cgfx.data.models["COMMON"]
if model is None:
    fail("no COMMON model")
for name in model.materials:
    m = model.materials[name]
    for stage in (1, 2):  # 1 = x diffuse light, 2 = + specular: pass the previous stage through
        c = m.fragment_shader.texture_combiners[stage]
        c.src_rgb = 0xFFF
        c.combine_rgb = 0
    m.fragment_shader.fragment_lighting.flags = FragmentLightingFlags(0)
    m.fragment_shader.fragment_lighting_table.distribution_0_sampler = None

# rigid meshes: bind each mesh to its node (pycgfx leaves this empty)
for mesh in model.meshes.data.contents:
    mesh.mesh_node_name = "logo"

if a.break_check:
    model.shapes.data.contents[0].primitive_sets.data.contents[0].skinning_mode = 2
for shape in model.shapes.data.contents:
    for ps in shape.primitive_sets.data.contents:
        if ps.skinning_mode != 0:
            fail(f"{shape.name} uses skinning mode {ps.skinning_mode} (froze real HOME menus)")
    for attr in shape.vertex_attributes.data.contents:
        for u in (attr.vertex_streams.data.contents if hasattr(attr, "vertex_streams") else (attr,)):
            if u.usage in (VertexAttributeUsage.BoneIndex, VertexAttributeUsage.BoneWeight):
                fail(f"{shape.name} has skin attributes")

anim = cgfx.data.skeletal_animations["COMMON"]
if anim is None:
    fail("no COMMON skeletal animation")
for mname in anim.member_animations_data:
    mem = anim.member_animations_data[mname]
    if not isinstance(mem, CANMBoneTransform) or mem.primitive_type != PrimitiveType.Transform:
        fail(f"animation member {mname} is not a rigid Transform")

data = pycgfx.write(cgfx)
if len(data) >= 0x80000:
    fail(f"CGFX is {len(data)} bytes, HOME limit is {0x80000}")
for name in cgfx.data.textures:
    t = cgfx.data.textures[name]
    if t.width > 256 or t.height > 256 or t.hw_format != TextureFormat.RGBA4:
        fail(f"texture {name} is {t.width}x{t.height} {t.hw_format}; only RGBA4 up to 256x256 is proven on HOME")
a.output_cgfx.parent.mkdir(parents=True, exist_ok=True)
a.output_cgfx.write_bytes(data)
print(f"wrote {a.output_cgfx} ({len(data)} bytes, limit {0x80000}); materials unlit; "
      f"rigid members: {', '.join(anim.member_animations_data)}; frames {anim.frame_size}")
