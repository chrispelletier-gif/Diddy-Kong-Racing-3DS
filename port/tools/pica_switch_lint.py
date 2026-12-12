#!/usr/bin/env python3
"""
Command list check for shader program switches (Old 3DS GPU freezes, proposals/3ds-o3ds-gpu-freeze-root.md).

Reads the PICA200 command words a backend replay wrote (port/host/c3d_replay --words: a line a draw, the words since
the draw before in the order the GPU reads them) and follows what the shader units are told, with the one thing the
plain register model (backend_replay.py's state compare) can't see: the fourth shader unit. That unit is the geometry
shader's, and when no geometry shader is in use it shades vertices beside the other three. It has registers of its
own (0x280-0x2AF), and while GPUREG_VSH_COM_MODE is 0 and the geometry stage is off, a write to the vertex shader's
registers (0x2B0-0x2DF) is also applied to it; a write to its own registers reaches it alone. So the ORDER of writes
decides what it holds, and two lists that leave the same register values can leave it differently.

The model's assumption: the register documentation (3dbrew, GPUREG_VSH_COM_MODE) names the uniforms, the output mask,
the code and the operand descriptors as what is passed on to the fourth unit. That the input set-up
(GPUREG_VSH_INPUTBUFFER_CONFIG) is passed on too is inferred from libctru's and citro3d's order (libctru sets the
fourth unit's to one attribute, "defaults for when geostage is disabled", and citro3d's attribute set-up always
follows), and from the hardware: every race drawn with that order broken locked the console, 4 of 4.

Rules (each draw that breaks one is "unsafe"):
  unit4   At a draw without a geometry shader, the fourth unit's input set-up (GPUREG_GSH_INPUTBUFFER_CONFIG, written
          to 0xA0000000 = one attribute by libctru's shaderProgramConfigure) must have been followed by the vertex
          shader's (GPUREG_VSH_INPUTBUFFER_CONFIG, citro3d's attribute set-up), so that the fourth unit expects as many
          attributes as the other three. citro3d always writes them in that order (C3D_BindProgram marks both); the
          port's full program switch wrote the program set-up once more by itself, which is what froze the slim
          track row (race 19, run 57 race 54, Bench 14 race 4) and the two-matrix row (Bench 24 race 2).
  role    A change of the fourth unit's job (GPUREG_GEOSTAGE_CONFIG bits 0-1, GPUREG_VSH_COM_MODE) or a shader code
          upload while a draw of the same command list has not been flushed (GPUREG_FRAMEBUFFER_FLUSH, as the
          standard GL driver writes after every draw). The suspected cause of the geometry shader freeze (run 50)
          and of citro3d issues 53 and 56; unproven until GPU freeze ladder 2 has run.
  stale   (with --shbin) At a draw without a geometry shader, a float uniform the bound vertex program declares
          holds another value on the fourth unit than on the other three: it was written while a geometry shader was
          bound and never again, so a quarter of the vertices would be shaded with the old value.

  pica_switch_lint.py WORDS [--shbin shader.shbin] [--show N] [--explain K] [--no-forward]

Prints "draws N unsafe N unit4 N role N stale N switches N gs N" (switches: entry point writes after a frame's first
draw; gs: draws by a geometry shader) and the first --show unsafe draws; --explain K prints the program words of the
K-th unsafe draw. Exit 1 when a draw is unsafe. --no-forward is the model broken on purpose (rule K6: vertex shader
writes no longer reach the fourth unit), which must report every draw of a good list.
backend_replay.py's switch check (run by its ci) uses lint() on the replays of each DKR_PROG_SWITCH mode.
"""
import argparse
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

REG_FINALIZE = 0x010
REG_FB_FLUSH = 0x111
REG_GEOSTAGE_CONFIG = 0x229
REG_DRAWARRAYS = 0x22E
REG_DRAWELEMENTS = 0x22F
REG_VSH_COM_MODE = 0x244
REG_GSH_INPUT = 0x289
REG_VSH_INPUT = 0x2B9
REG_VSH_ENTRY = 0x2BA
GSH_FIRST, GSH_LAST = 0x280, 0x2AF
VSH_FIRST, VSH_LAST = 0x2B0, 0x2DF
UNIT_REGS = VSH_FIRST - GSH_FIRST  # A vertex shader register's twin on the fourth unit
# The data ports inside a unit's block, as offsets from its first register: float uniforms (index, 8 data), code
# (index, 8 data), operand descriptors (index, 8 data).
UNIF_INDEX, UNIF_DATA0, UNIF_DATA7 = 0x10, 0x11, 0x18
CODE_INDEX, CODE_DATA0, CODE_DATA7 = 0x1B, 0x1C, 0x23
OPD_INDEX, OPD_DATA0, OPD_DATA7 = 0x25, 0x26, 0x2D

NAMES = {
    0x229: "GEOSTAGE_CONFIG", 0x253: "GEOSTAGE_CONFIG2", 0x244: "VSH_COM_MODE", 0x2BA: "VSH_ENTRYPOINT",
    0x2BD: "VSH_OUTMAP_MASK", 0x24A: "VSH_OUTMAP_TOTAL1", 0x251: "VSH_OUTMAP_TOTAL2", 0x25E: "PRIMITIVE_CONFIG",
    0x04F: "SH_OUTMAP_TOTAL", 0x064: "SH_OUTATTR_MODE", 0x06F: "SH_OUTATTR_CLOCK", 0x252: "GSH_MISC0",
    0x254: "GSH_MISC1", 0x289: "GSH_INPUTBUFFER_CONFIG", 0x2B9: "VSH_INPUTBUFFER_CONFIG", 0x242: "VSH_NUM_ATTR",
    0x2BB: "VSH_ATTR_PERMUTATION_LOW", 0x2BC: "VSH_ATTR_PERMUTATION_HIGH", 0x201: "ATTRIBBUFFERS_FORMAT_LOW",
    0x202: "ATTRIBBUFFERS_FORMAT_HIGH", 0x2C0: "VSH_FLOATUNIFORM_CONFIG", 0x2B0: "VSH_BOOLUNIFORM",
    0x22F: "DRAWELEMENTS", 0x22E: "DRAWARRAYS", 0x245: "START_DRAW_FUNC0", 0x231: "VTX_FUNC",
    0x111: "FRAMEBUFFER_FLUSH", 0x110: "FRAMEBUFFER_INVALIDATE", 0x010: "FINALIZE", 0x28A: "GSH_ENTRYPOINT",
    0x28D: "GSH_OUTMAP_MASK", 0x28B: "GSH_ATTR_PERMUTATION_LOW", 0x28C: "GSH_ATTR_PERMUTATION_HIGH",
    0x280: "GSH_BOOLUNIFORM", 0x290: "GSH_FLOATUNIFORM_CONFIG",
}
for _o in range(7):
    NAMES[0x050 + _o] = "SH_OUTMAP_O%d" % _o
# What --explain prints: the registers a program set-up, an attribute set-up or a draw writes.
SHOWN = set(NAMES) | set(range(0x2C1, 0x2C9)) | set(range(0x291, 0x299))


def byte_mask(m):
    return ((0xFF if m & 1 else 0) | (0xFF00 if m & 2 else 0) | (0xFF0000 if m & 4 else 0) |
            (0xFF000000 if m & 8 else 0))


def commands(words):
    """(register, byte mask bits, value) for each register write of a run of command words."""
    i = 0
    while i + 2 <= len(words):
        header = words[i + 1]
        reg, m, extra, consecutive = header & 0x3FF, (header >> 16) & 0xF, (header >> 20) & 0xFF, header >> 31
        for k in range(extra + 1):
            if k and i + 1 + k >= len(words):
                break
            yield ((reg + k) & 0x3FF if consecutive else reg), m, (words[i] if k == 0 else words[i + 1 + k])
        i += 2 + extra + (extra & 1)


def f32_to_f24(bits):
    """A float32's bits as the PICA's 24-bit float (picasso's f32tof24)."""
    if bits & 0x7FFFFFFF == 0:
        return 0
    exp = ((bits >> 23) & 0xFF) - 127 + 63
    if exp <= 0:
        return 0
    if exp >= 0x7F:
        exp = 0x7F
    return ((bits >> 31) << 23) | (exp << 16) | ((bits >> 7) & 0xFFFF)


class Uniforms:
    """One unit's float uniform memory behind its data port: 96 rows of four 24-bit floats (w, z, y, x)."""

    def __init__(self):
        self.rows = {}
        self.index = 0
        self.f32 = False
        self.words = []

    def set_index(self, value):
        self.index = value & 0xFF
        self.f32 = (value >> 31) != 0
        self.words = []

    def data(self, value):
        self.words.append(value)
        if self.f32 and len(self.words) == 4:
            row = tuple(f32_to_f24(w) for w in self.words)
        elif not self.f32 and len(self.words) == 3:
            a, b, c = self.words
            row = (a >> 8, ((a & 0xFF) << 16) | (b >> 16), ((b & 0xFFFF) << 8) | (c >> 24), c & 0xFFFFFF)
        else:
            return
        self.rows[self.index] = row
        self.index = (self.index + 1) & 0xFF
        self.words = []


class Model:
    def __init__(self, forward=True, dvles=None):
        self.forward = forward
        self.dvles = dvles or {}
        self.regs = {}
        self.unit4 = {}          # The fourth unit's registers, by their 0x280-0x2AF numbers
        self.unif = [Uniforms(), Uniforms()]  # The first three units', the fourth's
        self.pending_draw = False  # A draw of this command list not yet flushed
        self.role_break = None
        self.switches = 0        # Entry point writes after a draw of the same frame (program switches)
        self.events = []         # (rule, text) of the draw being built

    def gs_in_use(self):
        return (self.regs.get(REG_GEOSTAGE_CONFIG, 0) & 3) != 0

    def shared(self):
        return self.forward and not self.gs_in_use() and (self.regs.get(REG_VSH_COM_MODE, 0) & 1) == 0

    def unit_write(self, reg, mask, value, units):
        """A write inside a unit's block (reg as a 0x280-0x2AF number) to the first three units, the fourth or both."""
        off = reg - GSH_FIRST
        for u in units:
            if off == UNIF_INDEX:
                self.unif[u].set_index(value)
            elif UNIF_DATA0 <= off <= UNIF_DATA7:
                self.unif[u].data(value)
        if 1 in units and not (UNIF_DATA0 <= off <= UNIF_DATA7):
            self.unit4[reg] = (self.unit4.get(reg, 0) & ~mask) | (value & mask)

    def write(self, reg, m, value):
        mask = byte_mask(m)
        old_gs, old_com = self.gs_in_use(), self.regs.get(REG_VSH_COM_MODE, 0) & 1
        if VSH_FIRST <= reg <= VSH_LAST:
            off = reg - VSH_FIRST
            if (CODE_DATA0 <= off <= CODE_DATA7 or OPD_DATA0 <= off <= OPD_DATA7) and self.pending_draw:
                self.role_break = "vertex shader code written"
            self.unit_write(reg - UNIT_REGS, mask, value, (0, 1) if self.shared() else (0,))
        elif GSH_FIRST <= reg <= GSH_LAST:
            off = reg - GSH_FIRST
            if (CODE_DATA0 <= off <= CODE_DATA7 or OPD_DATA0 <= off <= OPD_DATA7) and self.pending_draw:
                self.role_break = "geometry shader code written"
            self.unit_write(reg, mask, value, (1,))
        if reg == REG_FB_FLUSH or reg == REG_FINALIZE:
            self.pending_draw = False
        self.regs[reg] = (self.regs.get(reg, 0) & ~mask) | (value & mask)
        if self.pending_draw and (old_gs != self.gs_in_use() or old_com != (self.regs.get(REG_VSH_COM_MODE, 0) & 1)):
            self.role_break = "geometry stage %s" % ("turned on" if self.gs_in_use() or not old_com else "turned off")

    def draw(self):
        """The rules at a draw; returns [(rule, text)]."""
        found = []
        if self.role_break is not None:
            found.append(("role", "%s with a draw of the same list not flushed" % self.role_break))
            self.role_break = None
        if not self.gs_in_use():
            vs, u4 = self.regs.get(REG_VSH_INPUT), self.unit4.get(REG_GSH_INPUT)
            if vs is not None and u4 is not None and ((u4 & 0xF) != (vs & 0xF) or (u4 >> 24) != (vs >> 24)):
                found.append(("unit4", "the fourth unit is set for %d input attribute%s (0x%08x), the vertex shader "
                              "for %d (0x%08x)" % ((u4 & 0xF) + 1, "" if (u4 & 0xF) == 0 else "s", u4, (vs & 0xF) + 1,
                                                   vs)))
            dvle = self.dvles.get(self.regs.get(REG_VSH_ENTRY, 0) & 0xFFFF)
            if dvle is not None:
                stale = [row for row in dvle if self.unif[0].rows.get(row) != self.unif[1].rows.get(row)]
                if stale:
                    found.append(("stale", "float uniform%s c%s differ%s on the fourth unit" % (
                        "" if len(stale) == 1 else "s", ", c".join(str(r) for r in stale[:8]),
                        "s" if len(stale) == 1 else "")))
        self.pending_draw = True
        return found


def program_rows(shbin):
    """{entry point: the float uniform rows the vertex program declares (uniform table and constants)}."""
    import pica_sim
    sim = pica_sim.PicaShbin(shbin)
    out = {}
    with open(shbin, "rb") as f:
        blob = f.read()
    count = struct.unpack_from("<I", blob, 4)[0]
    offsets = struct.unpack_from("<%dI" % count, blob, 8)
    for dvle, off in zip(sim.dvles, offsets):
        if dvle.geo:
            continue
        rows = set()
        for start, end in dvle.uniforms.values():
            rows.update(r - 0x10 for r in range(start, end + 1) if 0x10 <= r < 0x70)
        const_off, const_count = struct.unpack_from("<II", blob, off + 0x18)
        for i in range(const_count):
            typ, reg = struct.unpack_from("<HH", blob, off + const_off + i * 20)
            if typ == 2:
                rows.add(reg - 0x10 if reg >= 0x10 else reg)
        out[dvle.main & 0xFFFF] = sorted(r for r in rows if 0 <= r < 96)
    return out


def lint(words_path, shbin=None, forward=True, show=8, explain=0):
    model = Model(forward, program_rows(shbin) if shbin else None)
    counts = {"unit4": 0, "role": 0, "stale": 0}
    draws = unsafe = gs = 0
    shown = []
    explained = None
    with open(words_path) as f:
        for line in f:
            head, _, rest = line.partition(":")
            parts = head.split()
            if len(parts) != 2 or parts[1] == "job":
                continue
            frame, draw = int(parts[0]), int(parts[1])
            words = [int(w, 16) for w in rest.split("|")[0].split()]
            trace = []
            for reg, m, value in commands(words):
                if reg == REG_VSH_ENTRY and draw > 0:
                    model.switches += 1
                if reg in SHOWN:
                    trace.append("  %03x %-26s mask %x  %08x" % (reg, NAMES.get(reg, "(uniform data)"), m, value))
                if reg in (REG_DRAWARRAYS, REG_DRAWELEMENTS) and (m & 1):
                    found = model.draw()
                    draws += 1
                    gs += model.gs_in_use()
                    if found:
                        unsafe += 1
                        for rule, text in found:
                            counts[rule] += 1
                        if len(shown) < show:
                            shown.append("frame %d draw %d: %s" % (frame, draw, "; ".join(t for _, t in found)))
                        if explain and unsafe == explain:
                            explained = ["frame %d draw %d, the words before it:" % (frame, draw)] + trace
                model.write(reg, m, value)
    return {"draws": draws, "unsafe": unsafe, "switches": model.switches, "counts": counts, "shown": shown,
            "explained": explained, "gs": gs}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("words")
    parser.add_argument("--shbin")
    parser.add_argument("--show", type=int, default=8)
    parser.add_argument("--explain", type=int, default=0)
    parser.add_argument("--no-forward", action="store_true")
    args = parser.parse_args()
    r = lint(args.words, args.shbin, not args.no_forward, args.show, args.explain)
    print("draws %d unsafe %d unit4 %d role %d stale %d switches %d gs %d" % (
        r["draws"], r["unsafe"], r["counts"]["unit4"], r["counts"]["role"], r["counts"]["stale"], r["switches"],
        r["gs"]))
    for text in r["shown"]:
        print(text)
    if r["explained"]:
        print("\n".join(r["explained"]))
    return 1 if r["unsafe"] else 0


if __name__ == "__main__":
    sys.exit(main())
