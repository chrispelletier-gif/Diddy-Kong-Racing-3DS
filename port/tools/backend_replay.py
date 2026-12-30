#!/usr/bin/env python3
"""
Backend replay harness (roadmap P56 package D): checks the 3DS backend, port/3ds/gfx_c3d.c, on the PC.

The host build records what its renderer frontend hands the backend in the frame regression scenarios
(port/host/backend_record.c); port/host/c3d_replay/ plays those records through gfx_c3d.c and the real citro3d built
for the PC, and writes down the PICA200 command words of every draw and the GPU register state at it. Two checks:

  words  the same records through this commit's backend and the previous commit's, for a New and an Old 3DS: any
         draw whose command words or vertex data differ. Fails unless the head commit's message (or $PR_BODY)
         says "backend-change: expected", for a change meant to change the words (then it reports only).
  state  this commit's backend twice, with every setting sent for every draw (DKR_STATE_CACHE=0 DKR_FAST_STATE=0) and
         with the defaults (only changed settings sent): the registers must hold the same values at every draw. Any
         difference is a state cache bug. It doesn't see ordering (which registers a draw still reads while the next
         list is written): the Crescent Island hang was that kind, texture registers written right after a draw.
  raw    (P55 S3) the records with DKR_RAW_REGS=1 DKR_RAW_REGS_CHECK=1 against the defaults: the registers must hold
         the same values at every draw (the fog colour only while fog is on), and the backend's own check, which
         makes each reused block again through citro3d, must count 0 differ.
  walk   (once the backend has DKR_WALK_VERTS, PR #563) the Old 3DS records with the walk making each draw's
         vertices (REPLAY_WALK=1 DKR_WALK_VERTS=1 DKR_WALK_VERTS_CHECK=1) against the lean draw: every draw's
         command words and vertex data must be the same, and the backend's own self-check must count 0 differ.
  prog   (once the backend has DKR_PROG_SWITCH, the Old 3DS race 19 freeze fix) the levels scenario recorded as an Old
         3DS (DKR_HOST_OLD3DS=1, so the native track's model draws are in it), replayed with the slim track shader
         (DKR_TRACK_SLIM=1) and the old full program switch (DKR_PROG_SWITCH=0) against the light one (=1): the registers
         and uniforms must be the same at every draw, the light run must write no program set-up register (GEOSTAGE,
         VSH_COM_MODE, outmaps, ...) after the first draw of a frame, and the light switch broken on purpose
         (DKR_PROG_SWITCH_BREAK=1, rule K6: no entry point) must be reported.
  kart   (once the backend has DKR_KART_CHUNK, P84 s7 #2) the bench tracks recorded as an Old 3DS with each kit kart
         as one call (DKR_KART_CHUNK=1 DKR_KART_ONE_PROG=1), replayed with chunks kept and copied (=1) and drawn the
         chunk way but never copied (=2): every draw's command words and registers must be the same and karts must
         have been copied; the backend's own check (DKR_KART_CHUNK_CHECK=1: every hit drawn live and compared) must
         compare karts and count 0 wrong, and broken on purpose (=2, rule K6: the camera offset unpatched) report wrong.
         Once the renderer has DKR_KART_PAGE (P86) the same again on a record made with the kart page
         (DKR_KART_PAGE=2: a kart is a few draws from its texture page; `kart --page`).
  once   (G5g, once the backend has DKR_RAW_ONCE) the kart record in forced 3D (DKR_STEREO3D=2) with each frame made
         once and run for both eyes (DKR_STEREO_ONCE=1): the fast frame (DKR_STEREO_FAST = DKR_RAW_ONCE, DKR_KC_ONCE,
         DKR_STEREO_LEAN, DKR_STEREO_NEAR: raw words, kart chunks, the lean draw, auto convergence noting only what
         can change it)
         against the citro3d frame made once. Raw words must leave the same registers at every draw of both eyes; the
         lean draw and the short noting the same words and registers, eye uniform included; karts copied the same
         words and registers as karts drawn; the eye uniform of the fast frame must equal the citro3d frame's at
         every draw; the backend's own raw and kart checks must count 0 wrong; and within each frame the right
         eye's run must find, at every draw, the registers the left eye's had (but the target, the eye uniform, and
         registers the draw doesn't read: the fog table with fog off, the second matrix outside its program). Broken
         on purpose (DKR_RAW_ONCE=2, rule K6: the frame's start forgets nothing) the last must report.
  switch (once the backend has DKR_GS_GUARD: GPU freeze ladder 2, proposals/3ds-o3ds-gpu-freeze-root.md)
         pica_switch_lint.py over the command words of each way a program switch is written (the prog check's record,
         slim track shader on): the light switch (DKR_PROG_SWITCH=1) and the full one in citro3d's order (=3 twice,
         =4 once) must have no unsafe draw, =3 and =4 must still write the program set-up in the middle of a frame and
         leave every register as the old full switch (=0) does, and =0, which locked the console in 4 races of 4, must
         be reported (the fourth shader unit left expecting one input attribute). The sprite geometry shader, fed by
         the harness (REPLAY_GS_PROBE: the records hold no sprite points), must be reported without DKR_GS_GUARD (the
         fourth unit's job changed right behind a draw) and clean with it. The lint's model broken on purpose (rule
         K6: vertex shader writes no longer reach the fourth unit) must report the light run.
  water  (G22b, once the backend has DKR_GX_WATER2_RAW) the bench tracks recorded as a New 3DS with shader water on
         (GX_WATER2=1), replayed with raw words (the default) against citro3d (DKR_RAW_REGS=0), in 2D and in forced 3D
         (DKR_STEREO3D=2 DKR_STEREO_ONCE=0 DKR_RAW_STEREO=1): the registers must be the same at every draw, and the backend's raw check
         (DKR_RAW_REGS_CHECK=1) must count 0 differ. Broken on purpose (DKR_GX_WATER2_RAW=0, rule K6: the water draw
         writes citro3d's stale settings over its raw block) must be reported, which also proves the water drew.
  return (once the backend has DKR_HOME_GAS) the kart record with a trip to the HOME menu and back: as many karts
         copied after it as without it, the raw words' registers those of citro3d, and the fix off (rule K6) reported.
  interp (once the backend has DKR_INTERP60_ROWS) Whale Bay and EverFrost Peak recorded as an Old 3DS with every 60 fps
         kit on and the 60 Hz picture's deltas (DKR_INTERP60=1), replayed with the screens as on the 3DS so both of a
         frame's pictures are drawn: at every draw the real picture's registers, matrices and vertices must be the ones of
         the mode off, and the in-between picture's the same but for its matrices, which must be the delta times the real
         ones (the delta read from the old way, DKR_INTERP60_ROWS=0, whose shader multiplies them). Karts must have
         been copied, the backend's own check (DKR_INTERP60_CHECK=1) must count 0 wrong, and one matrix row a frame
         lost on purpose (=4, rule K6) must be reported by it and by the comparison.
  picture (once the backend has DKR_HOME_PICTURE) the title intro with the HOME menu opened every 5 frames, both
         consoles in every screen mode, with the GPU queue and the screens as on the 3DS: the picture on screen going out
         and coming back must be the last finished frame's. Also with the renderer not
         stopped in time, and the 3D slider moved in the frame the HOME menu opens in. Breaks on purpose (rule K6)
         must be reported.
  vram   (P85, once the backend has DKR_LOAD_VRAM_BATCH) an Old 3DS levels record with the loads' VRAM copy calls
         (DKR_RECORD_TO_VRAM=1) replayed with the copies batched and started during the load: the backend's copy check
         (DKR_LOAD_VRAM_CHECK=1: each copy read back and compared with its source) must compare textures and count 0
         differ, and broken on purpose (=2, rule K6: the load's first copy job left out) must count some.
  room   (#761, once the backend has DKR_TEX_ROOM) the vram record with an Old 3DS's memory (ROOM_LINEAR_KB, two VRAM
         banks), anti-aliasing turned off and on or the 3D slider up and down among its loads: every load after must
         find memory for every texture, and every texture moved must hold its picture. The old way (DKR_TEX_ROOM=0
         DKR_TEX_RETRY=0) must fail; so must a move left out (DKR_TEX_ROOM=2, rule K6). With the old way of making room
         and DKR_TEX_RETRY=1 textures fail, but none may be missing at a load's end.

  backend_replay.py deps --dir DEPS
  backend_replay.py build --deps DEPS --port PORT_DIR --out DIR
  backend_replay.py record --exe port/build/host/dkr --rom baserom.z64 --out RECORDS
  backend_replay.py check --records RECORDS --head HEAD_REPLAY [--base BASE_REPLAY] --out DIR [--expected]
  backend_replay.py prog --exe port/build/host/dkr --rom baserom.z64 --head HEAD_REPLAY --out DIR
  backend_replay.py kart --exe port/build/host/dkr --rom baserom.z64 --head HEAD_REPLAY --out DIR [--page]
  backend_replay.py switch --exe port/build/host/dkr --rom baserom.z64 --head HEAD_REPLAY --out DIR
  backend_replay.py water --exe port/build/host/dkr --rom baserom.z64 --head HEAD_REPLAY --out DIR
  backend_replay.py vram --exe port/build/host/dkr --rom baserom.z64 --head HEAD_REPLAY --out DIR
  backend_replay.py room --exe port/build/host/dkr --rom baserom.z64 --head HEAD_REPLAY --out DIR
  backend_replay.py return --exe port/build/host/dkr --rom baserom.z64 --head HEAD_REPLAY --out DIR
  backend_replay.py interp --exe port/build/host/dkr --rom baserom.z64 --head HEAD_REPLAY --out DIR
  backend_replay.py ci --deps DEPS --exe dkr --rom baserom.z64 --work DIR [--base-port OLD/port]

`ci` does them all (the "Backend replay" step in .github/workflows/Port.yml). Writes DIR/report.md (also appended to
$GITHUB_STEP_SUMMARY), DIR/words-diff.txt, DIR/state-diff.txt, DIR/raw-diff.txt and DIR/walk-diff.txt. Exit 1 when a check fails or something breaks.
"""
import argparse
import concurrent.futures
import os
import struct
import subprocess
import sys

TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
PORT_DIR = os.path.dirname(TOOLS_DIR)
HARNESS_DIR = os.path.join(PORT_DIR, "host", "c3d_replay")
sys.path.insert(0, TOOLS_DIR)
import frame_regression  # noqa: E402  (the scenarios)

# The versions the 3DS build's devkitARM image (Port.yml's build-3ds container) ships: its pacman database says
# libctru 2.7.0-1, citro3d 1.7.1-2, picasso 2.7.2-3. Update with the image.
DEPS = {
    "libctru": ("https://github.com/devkitPro/libctru", "36fe1ada5b7ebe53ba4decda36d764a55f8fefb6"),  # v2.7.0
    "citro3d": ("https://github.com/devkitPro/citro3d", "9f21cf7b380ce6f9e01a0420f19f0763e5443ca7"),  # v1.7.1
    "picasso": ("https://github.com/devkitPro/picasso", "c0275f4697e412d6dafb19487abd342bbc111eac"),  # v2.7.2
}

# Recorded frames: every RECORD_EVERY-th frame's draws (textures and meshes always), which keeps a record ~10 KB a
# frame and a replay's words ~20 KB.
RECORD_EVERY = 3
# One thread: the walk's and the backend's calls in the same order every run. The rest are the defaults, so the GPU
# vertex maths (DKR_GPU_TRANSFORM, off by default since #406) and its model and mesh draws are not in the records.
RECORD_ENV = {"DKR_SPLIT_RENDER": "0"}
# Every replay runs with the backend's defaults (plat_old_3ds() from REPLAY_OLD3DS) unless a check sets a switch.
REPLAY_ENV = {"REPLAY_QUIET": "1"}
CONSOLES = [("New 3DS", {"REPLAY_OLD3DS": "0"}), ("Old 3DS", {"REPLAY_OLD3DS": "1"})]
STATE_FULL = {"DKR_STATE_CACHE": "0", "DKR_FAST_STATE": "0"}
WALK = {"REPLAY_OLD3DS": "1", "REPLAY_WALK": "1", "DKR_WALK_VERTS": "1", "DKR_WALK_VERTS_CHECK": "1"}
# P55 S3: settings and draws as raw register words, each reuse of a block also checked against citro3d.
RAW = {"DKR_RAW_REGS": "1", "DKR_RAW_REGS_CHECK": "1"}
MAX_SHOWN = 8
MAX_DIFF_LINES = 2000

# PICA200 register names for the state report (as /mnt/project-files/3ds/tools/pica_decode.py has them).
NAMES = {
    0x040: "CULL", 0x041: "VIEWPORT_WIDTH", 0x043: "VIEWPORT_HEIGHT", 0x04D: "DEPTHMAP_SCALE",
    0x04E: "DEPTHMAP_OFFSET", 0x065: "SCISSOR", 0x066: "SCISSOR_POS", 0x067: "SCISSOR_DIM", 0x068: "VIEWPORT_XY",
    0x06D: "DEPTHMAP_ENABLE", 0x080: "TEXUNIT_CONFIG", 0x081: "T0_BORDER", 0x082: "T0_DIM", 0x083: "T0_PARAM",
    0x084: "T0_LOD", 0x085: "T0_ADDR", 0x08E: "T0_TYPE", 0x091: "T1_BORDER", 0x092: "T1_DIM", 0x093: "T1_PARAM",
    0x094: "T1_LOD", 0x095: "T1_ADDR", 0x096: "T1_TYPE", 0x0E0: "TEXENV_BUF / FOG_MODE", 0x0E1: "FOG_COLOR",
    0x0FD: "TEXENV_BUF_COLOR", 0x100: "COLOR_OP", 0x101: "BLEND_FUNC", 0x102: "LOGIC_OP", 0x103: "BLEND_COLOR",
    0x104: "ALPHA_TEST", 0x105: "STENCIL", 0x106: "STENCIL_OP", 0x107: "DEPTH_COLOR_MASK", 0x116: "COLORBUFFER_FORMAT",
    0x117: "DEPTHBUFFER_FORMAT", 0x11C: "DEPTHBUFFER_LOC", 0x11D: "COLORBUFFER_LOC", 0x11E: "FRAMEBUFFER_DIM",
    0x200: "ATTR_BASE", 0x201: "ATTR_FMT_LO", 0x202: "ATTR_FMT_HI", 0x227: "INDEXBUFFER_CONFIG",
    0x228: "NUM_VERTICES", 0x22A: "VERTEX_OFFSET", 0x2C0: "VSH_FLOATUNIFORM_INDEX",
}
for _i, _b in enumerate([0x0C0, 0x0C8, 0x0D0, 0x0D8, 0x0F0, 0x0F8]):
    for _j, _n in enumerate(["SRC", "OP", "FUNC", "COLOR", "SCALE"]):
        NAMES[_b + _j] = "TEV%d_%s" % (_i, _n)
for _k in range(12):
    NAMES[0x203 + 3 * _k] = "BUF%d_OFFSET" % _k
    NAMES[0x204 + 3 * _k] = "BUF%d_CFG1" % _k
    NAMES[0x205 + 3 * _k] = "BUF%d_CFG2" % _k
# The replay's port memories, in replay.c's order.
PORTS = ["fog table", "proctex table", "light table", "fixed attributes", "gs uniforms", "gs code", "gs opdesc",
         "vs uniforms", "vs code", "vs opdesc"]


def key_name(key):
    if key < 0x400:
        return "reg 0x%03x %s" % (key, NAMES.get(key, ""))
    port, word = (key >> 16) - 1, key & 0xFFFF
    if PORTS[port].endswith("uniforms"):
        return "%s c%d.%s" % (PORTS[port], word // 4, "xyzw"[word % 4])
    return "%s [%d]" % (PORTS[port], word)


def run(cmd, **kw):
    print("+ " + " ".join(cmd), flush=True)
    return subprocess.run(cmd, check=True, **kw)


def fetch_deps(dest):
    """Checks out the pinned libctru, citro3d and picasso into dest and builds picasso. Reuses a checkout at the
    right commit (a cache)."""
    os.makedirs(dest, exist_ok=True)
    for name, (url, commit) in DEPS.items():
        path = os.path.join(dest, name)
        have = None
        if os.path.isdir(os.path.join(path, ".git")):
            have = subprocess.run(["git", "-C", path, "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
        if have != commit:
            if not os.path.isdir(os.path.join(path, ".git")):
                run(["git", "clone", "-q", url, path])
            if subprocess.run(["git", "-C", path, "checkout", "-q", "--detach", commit]).returncode != 0:
                run(["git", "-C", path, "fetch", "-q", "origin", commit])
                run(["git", "-C", path, "checkout", "-q", "--detach", commit])
        have = subprocess.run(["git", "-C", path, "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
        if have != commit:
            raise SystemExit("%s is at %s, not the pinned %s" % (name, have, commit))
    picasso = os.path.join(dest, "picasso", "picasso")
    if not os.path.exists(picasso):
        src = os.path.join(dest, "picasso", "source")
        run(["g++", "-O2", "-std=gnu++11", '-DPACKAGE_STRING="picasso 2.7.2"', "-o", picasso,
             os.path.join(src, "picasso_assembler.cpp"), os.path.join(src, "picasso_frontend.cpp")])


def build(deps, port, out):
    run(["make", "-s", "-C", HARNESS_DIR, "-j%d" % (os.cpu_count() or 2), "DEPS=" + os.path.abspath(deps),
         "PORT=" + os.path.abspath(port), "OUT=" + os.path.abspath(out)])
    return os.path.join(os.path.abspath(out), "c3d_replay")


def record_one(exe, rom, scenario, out_dir, every, extra_env=None, suffix=""):
    run_dir = os.path.join(out_dir, "run-" + scenario["name"] + suffix)
    os.makedirs(run_dir, exist_ok=True)
    link = os.path.join(run_dir, "baserom.z64")
    if not os.path.exists(link):
        os.symlink(os.path.abspath(rom), link)
    if "save" in scenario:
        with open(os.path.join(frame_regression.TOOLS_DIR, "testdata", scenario["save"]), "rb") as src, \
                open(os.path.join(run_dir, "eeprom.bin"), "wb") as dst:
            dst.write(src.read())
    path = os.path.join(out_dir, scenario["name"] + suffix + ".rec")
    env = dict(os.environ)
    env.update(scenario["env"])
    env.update(RECORD_ENV)
    env.update(extra_env or {})
    env.update({"DKR_LOCKSTEP": "1", "DKR_DATA_DIR": run_dir, "DKR_FRAMES": str(scenario["frames"]),
                "DKR_BACKEND_RECORD": path, "DKR_BACKEND_RECORD_EVERY": str(every)})
    with open(os.path.join(run_dir, "log.txt"), "w") as log:
        result = subprocess.run([os.path.abspath(exe)], env=env, stdout=log, stderr=subprocess.STDOUT,
                                timeout=frame_regression.TIMEOUT_SECONDS)
    if result.returncode != 0:
        raise SystemExit("recording %s: the host build exited with %d (log %s/log.txt)"
                         % (scenario["name"], result.returncode, run_dir))
    return path


def record(exe, rom, out_dir, every=RECORD_EVERY):
    frame_regression.prepare_scenarios()
    os.makedirs(out_dir, exist_ok=True)
    with concurrent.futures.ThreadPoolExecutor(max_workers=len(frame_regression.SCENARIOS)) as pool:
        jobs = [pool.submit(record_one, exe, rom, s, out_dir, every) for s in frame_regression.SCENARIOS]
        return [j.result() for j in jobs]


def failure_details(cmd, env, rec):
    """Why a replay failed (build 16, CI run 50092165973: adventure.rec "exit 2" with nothing else, as REPLAY_QUIET
    hides the harness's own reason): the record's size and first bytes, the replay's last lines run again without
    REPLAY_QUIET, and the end of the host build's log from recording it (record_one's run-NAME/log.txt)."""
    lines = []
    try:
        size = os.path.getsize(rec)
        with open(rec, "rb") as f:
            head = f.read(32)
        lines.append("record: %d bytes, first bytes %s" % (size, head.hex()))
    except OSError as e:
        lines.append("record: can't read (%s)" % e)
    loud = {k: v for k, v in env.items() if k != "REPLAY_QUIET"}
    try:
        again = subprocess.run(cmd, env=loud, capture_output=True, text=True, timeout=1800)
        tail = [l for l in again.stderr.splitlines() if l.strip()][-12:]
        lines.append("run again without REPLAY_QUIET: exit %d, last lines:" % again.returncode)
        lines += ["  " + l for l in tail]
    except subprocess.TimeoutExpired:
        lines.append("run again without REPLAY_QUIET: timed out")
    name = os.path.basename(rec)[:-len(".rec")] if rec.endswith(".rec") else ""
    log = os.path.join(os.path.dirname(rec), "run-" + name, "log.txt")
    if name and os.path.exists(log):
        with open(log, errors="replace") as f:
            tail = [l.rstrip() for l in f if l.strip()][-8:]
        lines.append("recording log (%s), last lines:" % log)
        lines += ["  " + l for l in tail]
    return "\n".join(lines)


def replay(exe, rec, env, words=None, state=None, frames=0):
    cmd = [exe, rec] + (["--words", words] if words else []) + (["--state", state] if state else [])
    cmd += ["--frames", str(frames)] if frames else []
    full_env = dict(os.environ)
    full_env.update(REPLAY_ENV)
    full_env.update(env)
    result = subprocess.run(cmd, env=full_env, capture_output=True, text=True)
    if result.returncode != 0:
        raise RuntimeError("%s %s: exit %d\n%s" % (exe, rec, result.returncode, failure_details(cmd, full_env, rec)))
    # "frames N draws N words N words/draw X jobs N"
    f = result.stdout.split()
    return {f[i]: float(f[i + 1]) for i in range(0, len(f) - 1, 2)}


def first_difference(a, b):
    wa, wb = a.split(), b.split()
    for i in range(min(len(wa), len(wb))):
        if wa[i] != wb[i]:
            return i
    return min(len(wa), len(wb))


def compare_words(base_path, head_path, label, diff_out):
    """Line by line (a draw or a GPU job a line). Returns (lines, differing, shown) with shown the first few."""
    lines = differing = 0
    shown = []
    with open(base_path) as fa, open(head_path) as fb:
        while True:
            a, b = fa.readline(), fb.readline()
            if not a and not b:
                break
            lines += 1
            if a == b:
                continue
            differing += 1
            where = (a or b).split(":")[0] if ":" in (a or b) else (a or b).split(" job")[0]
            if not a or not b:
                text = "%s: frame/draw %s only in %s" % (label, where.strip(), "head" if not a else "base")
            else:
                i = first_difference(a, b)
                wa, wb = a.split(), b.split()
                text = "%s: frame %s, first difference at word %d of %d/%d:\n  base ...%s\n  head ...%s" % (
                    label, where.strip(), i, len(wa), len(wb), " ".join(wa[max(0, i - 2):i + 8]),
                    " ".join(wb[max(0, i - 2):i + 8]))
            if len(shown) < MAX_SHOWN:
                shown.append(text)
            if differing <= MAX_DIFF_LINES:
                diff_out.write(text + "\n")
    return lines, differing, shown


def read_states(path):
    with open(path, "rb") as f:
        data = f.read()
    o = 0
    while o < len(data):
        frame, draw, n = struct.unpack_from("<3I", data, o)
        o += 12
        pairs = struct.unpack_from("<%dI" % (2 * n), data, o)
        o += 8 * n
        yield frame, draw, pairs


def compare_states(full_path, cached_path, label, diff_out, names=("all-set", "cached"), raw=False, fog_off=False):
    """At every draw, every register and port word either run has set. Returns (draws, differing, shown).
    raw (the DKR_RAW_REGS check): the fog colour (0x0E1) is left out while both runs have fog off (0x0E0's low bits
    0): citro3d writes its last fog colour with the fog mode either way, and a raw block keeps the one it was made with.
    So is the float uniform index (0x2C0), the uniform port's write position: the raw path writes each changed uniform
    by itself (and all of them at a frame's first draw), citro3d in runs; the uniforms' values are compared.
    fog_off (the once check): the fog table too is left out while both runs have fog off. In a frame made once citro3d
    writes the table with the frame's first draw, the raw path with the first draw that has fog."""
    va, vb, bad = {}, {}, set()
    draws = differing = 0
    shown = []
    ia, ib = read_states(full_path), read_states(cached_path)
    while True:
        a, b = next(ia, None), next(ib, None)
        if a is None or b is None:
            if a is not None or b is not None:
                text = "%s: the runs have different numbers of draws (after %d)" % (label, draws)
                shown.append(text)
                diff_out.write(text + "\n")
                differing += 1
            break
        if a[:2] != b[:2]:
            text = "%s: draw %d is frame %d draw %d in one run, frame %d draw %d in the other" % (
                label, draws, a[0], a[1], b[0], b[1])
            shown.append(text)
            diff_out.write(text + "\n")
            differing += 1
            break
        for vals, pairs in ((va, a[2]), (vb, b[2])):
            for i in range(0, len(pairs), 2):
                vals[pairs[i]] = pairs[i + 1]
        for k in set(a[2][0::2]) | set(b[2][0::2]) | (bad if raw else set()):
            if raw and (k == 0x2C0 or ((k == 0x0E1 or (fog_off and k >> 16 == 1)) and
                                       va.get(0x0E0, 0) & 7 == 0 and vb.get(0x0E0, 0) & 7 == 0)):
                bad.discard(k)
                continue
            if va.get(k, 0) != vb.get(k, 0):
                bad.add(k)
            else:
                bad.discard(k)
        draws += 1
        if bad:
            differing += 1
            text = "%s: frame %d draw %d: %s" % (label, a[0], a[1], "; ".join(
                "%s %s 0x%08x, %s 0x%08x" % (key_name(k), names[0], va.get(k, 0), names[1], vb.get(k, 0))
                for k in sorted(bad)[:6]))
            if len(shown) < MAX_SHOWN:
                shown.append(text)
            if differing <= MAX_DIFF_LINES:
                diff_out.write(text + "\n")
    return draws, differing, shown


def check(records, head, base, out_dir, expected):
    """Runs both checks over every record; writes the report. Returns True when both pass."""
    os.makedirs(out_dir, exist_ok=True)
    report = ["## Backend replay (3DS backend on the PC, P56 D)", ""]
    ok = True
    jobs = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 2) as pool:
        for rec in records:
            name = os.path.basename(rec)[:-len(".rec")]
            for console, env in CONSOLES:
                tag = "%s-%s" % (name, env["REPLAY_OLD3DS"])
                jobs[("head", tag)] = pool.submit(replay, head, rec, env, os.path.join(out_dir, tag + ".head.words"),
                                                  os.path.join(out_dir, tag + ".cached.state"))
                full = dict(env)
                full.update(STATE_FULL)
                jobs[("full", tag)] = pool.submit(replay, head, rec, full, None,
                                                  os.path.join(out_dir, tag + ".full.state"))
                if base:
                    jobs[("base", tag)] = pool.submit(replay, base, rec, env,
                                                      os.path.join(out_dir, tag + ".base.words"))
                raw = dict(env)
                raw.update(RAW)
                jobs[("raw", tag)] = pool.submit(replay, head, rec, raw, None, os.path.join(out_dir, tag + ".raw.state"))
                if env["REPLAY_OLD3DS"] == "1":
                    jobs[("walk", tag)] = pool.submit(replay, head, rec, WALK, os.path.join(out_dir, tag + ".walk.words"))
        results = {}
        for k, j in jobs.items():
            try:
                results[k] = j.result()
            except RuntimeError as e:
                results[k] = None
                report.append("- replay failed (%s %s):\n\n```\n%s\n```" % (k[0], k[1], e))
                if k[0] != "base":
                    ok = False

    walk_rows, walk_shown, walk_bad, walk_none = [], [], 0, False
    with open(os.path.join(out_dir, "walk-diff.txt"), "w") as wd:
        for rec in records:
            name = os.path.basename(rec)[:-len(".rec")]
            tag = "%s-1" % name
            h, w = results.get(("head", tag)), results.get(("walk", tag))
            if h is None or w is None:
                continue
            if "walk_none" in w:
                walk_none = True
                continue
            lines, diff, shown = compare_words(os.path.join(out_dir, tag + ".head.words"),
                                               os.path.join(out_dir, tag + ".walk.words"), name + ", walk", wd)
            differ = int(w.get("walk_differ", 0))
            walk_bad += diff + differ
            walk_shown += shown
            walk_rows.append("| %s | %d | %d | %d | %d | %d |" % (name, w["draws"], w.get("walk_drawn", 0), diff,
                                                                  w.get("walk_checked", 0), differ))

    raw_rows, raw_shown, raw_bad, raw_none = [], [], 0, False
    with open(os.path.join(out_dir, "raw-diff.txt"), "w") as rd:
        for rec in records:
            name = os.path.basename(rec)[:-len(".rec")]
            for console, env in CONSOLES:
                tag = "%s-%s" % (name, env["REPLAY_OLD3DS"])
                h, r = results.get(("head", tag)), results.get(("raw", tag))
                if h is None or r is None:
                    continue
                if "raw_draws" not in r:
                    raw_none = True
                    continue
                draws, diff, shown = compare_states(os.path.join(out_dir, tag + ".cached.state"),
                                                    os.path.join(out_dir, tag + ".raw.state"), "%s, %s" % (name, console),
                                                    rd, ("citro3d", "raw"), raw=True)
                differ = int(r.get("raw_differ", 0))
                raw_bad += diff + differ
                raw_shown += shown
                raw_rows.append("| %s, %s | %d | %d | %d | %d | %.1f | %.1f |" % (
                    name, console, draws, diff, r["raw_hits"], differ, h["words/draw"], r["words/draw"]))

    words_rows, state_rows = [], []
    words_shown, state_shown = [], []
    words_bad = state_bad = 0
    with open(os.path.join(out_dir, "words-diff.txt"), "w") as wd, \
            open(os.path.join(out_dir, "state-diff.txt"), "w") as sd:
        for rec in records:
            name = os.path.basename(rec)[:-len(".rec")]
            for console, env in CONSOLES:
                tag = "%s-%s" % (name, env["REPLAY_OLD3DS"])
                label = "%s, %s" % (name, console)
                h, f = results.get(("head", tag)), results.get(("full", tag))
                if base and h is not None and results.get(("base", tag)) is not None:
                    b = results[("base", tag)]
                    lines, diff, shown = compare_words(os.path.join(out_dir, tag + ".base.words"),
                                                       os.path.join(out_dir, tag + ".head.words"), label, wd)
                    words_bad += diff
                    words_shown += shown
                    words_rows.append("| %s | %d | %d | %d | %.1f | %.1f |" % (
                        label, b["draws"], h["draws"], diff, b["words/draw"], h["words/draw"]))
                if h is not None and f is not None:
                    draws, diff, shown = compare_states(os.path.join(out_dir, tag + ".full.state"),
                                                        os.path.join(out_dir, tag + ".cached.state"), label, sd)
                    state_bad += diff
                    state_shown += shown
                    state_rows.append("| %s | %d | %d | %.1f | %.1f |" % (
                        label, draws, diff, f["words/draw"], h["words/draw"]))

    report.append("### Words: this commit's backend against the previous commit's, same records")
    report.append("")
    if not base:
        report.append("No previous commit's backend to compare with (it doesn't build here, or this is the first).")
    else:
        report.append("| record | draws before | draws now | draws differing | words/draw before | words/draw now |")
        report.append("|---|---|---|---|---|---|")
        report += words_rows
        report.append("")
        if words_bad:
            if expected:
                report.append("**%d draws differ; expected (\"backend-change: expected\"), so reported only.**"
                              % words_bad)
            else:
                report.append("**%d draws differ.** If the change is meant to change the command words, put "
                              "\"backend-change: expected\" in the commit message (or the PR description)." % words_bad)
                ok = False
            report.append("")
            report.append("```")
            report += words_shown[:MAX_SHOWN]
            report.append("```")
        else:
            report.append("Every draw's command words and vertex data are the same.")
    report.append("")
    report.append("### State: only changed settings sent (the defaults) against everything sent for every draw")
    report.append("")
    report.append("| record | draws | draws whose registers differ | words/draw all set | words/draw cached |")
    report.append("|---|---|---|---|---|")
    report += state_rows
    report.append("")
    if state_bad:
        ok = False
        report.append("**%d draws see different GPU registers: a state cache bug.**" % state_bad)
        report.append("")
        report.append("```")
        report += state_shown[:MAX_SHOWN]
        report.append("```")
    else:
        report.append("The GPU registers are the same at every draw. (Ordering against the GPU, such as texture "
                      "registers written right after a draw, is not modelled.)")
    report.append("")
    report.append("### Raw words (DKR_RAW_REGS, P55 S3) against citro3d, the defaults otherwise")
    report.append("")
    if raw_none or not raw_rows:
        report.append("This backend has no DKR_RAW_REGS: not checked.")
    else:
        report.append("| record | draws | draws whose registers differ | blocks reused (each self-checked) | "
                      "self-check differ | words/draw citro3d | words/draw raw |")
        report.append("|---|---|---|---|---|---|---|")
        report += raw_rows
        report.append("")
        if raw_bad:
            ok = False
            report.append("**The raw words leave different GPU registers, or the self-check found a stale block (%d).**"
                          % raw_bad)
            report.append("")
            report.append("```")
            report += raw_shown[:MAX_SHOWN]
            report.append("```")
        else:
            report.append("The GPU registers and uniforms are the same at every draw (the fog colour is left out while "
                          "fog is off, the uniform write position always), and every reused block matched what citro3d "
                          "makes of the draw.")
    report.append("")
    report.append("### Walk: Old 3DS, the walk making the vertices (DKR_WALK_VERTS) against the lean draw")
    report.append("")
    if walk_none or not walk_rows:
        report.append("This backend has no DKR_WALK_VERTS (PR #563): not checked.")
    else:
        report.append("| record | draws | made by the walk | draws whose words or data differ | self-checked | "
                      "self-check differ |")
        report.append("|---|---|---|---|---|---|")
        report += walk_rows
        report.append("")
        if walk_bad:
            ok = False
            report.append("**The walk's draws differ from the lean draw's (%d).**" % walk_bad)
            report.append("")
            report.append("```")
            report += walk_shown[:MAX_SHOWN]
            report.append("```")
        else:
            report.append("Every draw the walk made has the lean draw's command words and vertex data, and the "
                          "self-check found no difference.")
    text = "\n".join(report) + "\n"
    with open(os.path.join(out_dir, "report.md"), "w") as f:
        f.write(text)
    if os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as f:
            f.write(text)
    print(text)
    return ok


# The prog check (DKR_PROG_SWITCH): the program set-up registers shaderProgramConfigure writes (libctru 2.7.0) besides
# the entry point; the light switch must write none of them in the middle of a frame. GEOSTAGE_CONFIG and
# GEOSTAGE_CONFIG2 count only when written with the set-up's byte mask (3): citro3d's draws write other bytes of them.
PROG_SETUP_REGS = {
    0x229: "GEOSTAGE_CONFIG", 0x253: "GEOSTAGE_CONFIG2", 0x244: "VSH_COM_MODE", 0x2BD: "VSH_OUTMAP_MASK",
    0x24A: "VSH_OUTMAP_TOTAL1", 0x251: "VSH_OUTMAP_TOTAL2", 0x04F: "SH_OUTMAP_TOTAL", 0x064: "SH_OUTATTR_MODE",
    0x06F: "SH_OUTATTR_CLOCK",
}
for _o in range(7):
    PROG_SETUP_REGS[0x050 + _o] = "SH_OUTMAP_O%d" % _o
PROG_MASKED = (0x229, 0x253)
PROG_ENTRY = 0x2BA
PROG_RECORD_ENV = {"DKR_HOST_OLD3DS": "1"}
PROG_REPLAY = {"REPLAY_OLD3DS": "1", "DKR_TRACK_SLIM": "1"}


def written_regs(words):
    """The (register, byte mask) pairs a run of command words (value, header, extra..., pad) writes."""
    regs = set()
    i = 0
    while i + 2 <= len(words):
        header = words[i + 1]
        reg, extra, consecutive = header & 0x3FF, (header >> 20) & 0xFF, (header >> 31) != 0
        mask = (header >> 16) & 0xF
        for k in range(extra + 1):
            regs.add(((reg + k) & 0x3FF if consecutive else reg, mask))
        i += 2 + extra + (extra & 1)
    return regs


def scan_setup(words_path):
    """Per run: (draws after a frame's first whose words write a program set-up register, entry point writes after a
    frame's first draw, the first few such draws)."""
    setup = entries = 0
    shown = []
    with open(words_path) as f:
        for line in f:
            head, _, rest = line.partition(":")
            parts = head.split()
            if len(parts) != 2 or parts[1] == "job":
                continue
            draw = int(parts[1])
            words = [int(w, 16) for w in rest.split("|")[0].split()]
            regs = written_regs(words)
            if draw == 0:
                continue  # The frame's first draw: the frame start's full bind may land before it
            if any(r == PROG_ENTRY for r, _ in regs):
                entries += 1
            bad = sorted(set(r for r, m in regs if r in PROG_SETUP_REGS and (r not in PROG_MASKED or m == 3)))
            if bad:
                setup += 1
                if len(shown) < MAX_SHOWN:
                    shown.append("frame %s draw %d: %s" % (parts[0], draw, ", ".join(PROG_SETUP_REGS[r] for r in bad)))
    return setup, entries, shown


def check_prog(head, rec, out_dir):
    """The prog check (see the top). Returns (ok, report lines)."""
    os.makedirs(out_dir, exist_ok=True)
    lines = ["### Program switch (DKR_PROG_SWITCH): the light switch against the full one, slim track shader, Old 3DS",
             ""]
    runs = {"full": {"DKR_PROG_SWITCH": "0"}, "light": {"DKR_PROG_SWITCH": "1"},
            "broken": {"DKR_PROG_SWITCH": "1", "DKR_PROG_SWITCH_BREAK": "1"}}
    res = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
        jobs = {}
        for name, env in runs.items():
            e = dict(PROG_REPLAY)
            e.update(env)
            jobs[name] = pool.submit(replay, head, rec, e, os.path.join(out_dir, "prog-%s.words" % name),
                                     os.path.join(out_dir, "prog-%s.state" % name))
        for name, j in jobs.items():
            try:
                res[name] = j.result()
            except RuntimeError as e:
                lines.append("- replay failed (%s):\n\n```\n%s\n```" % (name, e))
                return False, lines
    with open(os.path.join(out_dir, "prog-diff.txt"), "w") as d:
        draws, diff, shown = compare_states(os.path.join(out_dir, "prog-full.state"),
                                            os.path.join(out_dir, "prog-light.state"), "levels, Old 3DS", d,
                                            ("full", "light"))
        bdraws, bdiff, bshown = compare_states(os.path.join(out_dir, "prog-full.state"),
                                               os.path.join(out_dir, "prog-broken.state"), "broken on purpose", d,
                                               ("full", "broken"))
    full_setup, full_entries, _ = scan_setup(os.path.join(out_dir, "prog-full.words"))
    light_setup, light_entries, light_shown = scan_setup(os.path.join(out_dir, "prog-light.words"))
    ok = diff == 0 and light_setup == 0 and bdiff > 0 and full_setup > 0 and light_entries > 0
    lines.append("| run | draws | draws whose registers differ from the full switch | draws after a frame's first with "
                 "program set-up words | ... with an entry point write | words/draw |")
    lines.append("|---|---|---|---|---|---|")
    lines.append("| full (0) | %d | - | %d | %d | %.1f |" % (draws, full_setup, full_entries, res["full"]["words/draw"]))
    lines.append("| light (1) | %d | %d | %d | %d | %.1f |" % (draws, diff, light_setup, light_entries,
                                                             res["light"]["words/draw"]))
    lines.append("| light, broken on purpose (K6) | %d | %d | - | - | %.1f |" % (bdraws, bdiff,
                                                                              res["broken"]["words/draw"]))
    lines.append("")
    if full_setup == 0 or light_entries == 0:
        lines.append("**No program switches in the record: the check saw nothing (the slim track shader didn't draw).**")
    if diff:
        lines.append("**The light switch leaves different registers or uniforms (%d draws).**" % diff)
        lines += ["```"] + shown[:MAX_SHOWN] + ["```"]
    if light_setup:
        lines.append("**The light switch wrote program set-up registers mid-frame (%d draws).**" % light_setup)
        lines += ["```"] + light_shown + ["```"]
    if bdiff == 0:
        lines.append("**The check broken on purpose (no entry point) was not reported: the check is blind.**")
    if ok:
        lines.append("The light switch leaves the same registers and uniforms as the full one at every draw, writes no "
                     "program set-up register after a frame's first draw, and the broken run was reported (%d draws)."
                     % bdiff)
    for name in runs:
        for ext in (".words", ".state"):
            path = os.path.join(out_dir, "prog-%s%s" % (name, ext))
            if os.path.exists(path):
                os.remove(path)
    return ok, lines


# The switch check (GPU freeze ladder 2). The sprite geometry shader's runs: a plain levels record (no GPU vertex maths
# in it, which the geometry shader's vertex format can't take) as an Old 3DS with GPU maths off, the harness feeding the
# backend a sprite point batch after every seventh textured draw; the first 300 frames are enough.
SWITCH_GS_REPLAY = {"REPLAY_OLD3DS": "1", "DKR_NATIVE_GPU": "0", "DKR_NATIVE_TRACK": "0", "DKR_SPRITE_GS": "2",
                    "REPLAY_GS_PROBE": "7"}
SWITCH_GS_FRAMES = 300


def lint_words(job):
    """(for a process pool) pica_switch_lint.lint's counts for one words file."""
    import pica_switch_lint
    path, shbin, forward = job
    r = pica_switch_lint.lint(path, shbin, forward)
    return {"draws": r["draws"], "unsafe": r["unsafe"], "switches": r["switches"], "gs": r["gs"],
            "unit4": r["counts"]["unit4"], "role": r["counts"]["role"], "stale": r["counts"]["stale"],
            "shown": r["shown"]}


def check_switch(head, rec, plain_rec, out_dir):
    """The switch check (see the top). rec: the prog check's Old 3DS levels record; plain_rec: the plain levels
    record. Returns (ok, report lines)."""
    os.makedirs(out_dir, exist_ok=True)
    lines = ["### Program switch order (pica_switch_lint.py): the fourth shader unit at every draw", ""]
    shbin = os.path.join(os.path.dirname(head), "shader", "shader.shbin")
    shbin = shbin if os.path.exists(shbin) else None
    runs = {"old": (rec, dict(PROG_REPLAY, DKR_PROG_SWITCH="0"), 0),
            "light": (rec, dict(PROG_REPLAY, DKR_PROG_SWITCH="1"), 0),
            "fixed": (rec, dict(PROG_REPLAY, DKR_PROG_SWITCH="3"), 0),
            "once": (rec, dict(PROG_REPLAY, DKR_PROG_SWITCH="4"), 0),
            "gs": (plain_rec, dict(SWITCH_GS_REPLAY, DKR_GS_GUARD="0"), SWITCH_GS_FRAMES),
            "gs-guard": (plain_rec, dict(SWITCH_GS_REPLAY, DKR_GS_GUARD="1"), SWITCH_GS_FRAMES)}
    words = {name: os.path.join(out_dir, "switch-%s.words" % name) for name in runs}
    state = {name: os.path.join(out_dir, "switch-%s.state" % name) for name in ("old", "fixed", "once")}
    with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
        jobs = {name: pool.submit(replay, head, r, env, words[name], state.get(name), frames)
                for name, (r, env, frames) in runs.items()}
        for name, j in jobs.items():
            try:
                j.result()
            except RuntimeError as e:
                lines.append("- replay failed (%s):\n\n```\n%s\n```" % (name, e))
                return False, lines
    order = ["old", "light", "once", "fixed", "gs", "gs-guard", "broken"]
    lint_jobs = [(words[name], shbin, True) for name in order[:6]] + [(words["light"], None, False)]
    with concurrent.futures.ProcessPoolExecutor(max_workers=min(4, os.cpu_count() or 2)) as pool:
        res = dict(zip(order, pool.map(lint_words, lint_jobs)))
    full = {"fixed": "DKR_PROG_SWITCH=3", "once": "DKR_PROG_SWITCH=4"}
    setup, draws, differ = {}, 0, {}
    with open(os.path.join(out_dir, "switch-diff.txt"), "w") as d:
        for name in full:
            draws, diff, shown = compare_states(state["old"], state[name], "levels, Old 3DS, %s" % full[name], d,
                                                ("old full", name))
            differ[name] = (diff, shown)
            setup[name], _, _ = scan_setup(words[name])
    names = {"old": "old full switch (DKR_PROG_SWITCH 0; must be reported)", "light": "light switch (1)",
             "once": "full switch in citro3d's order, once (4)",
             "fixed": "full switch in citro3d's order, twice (3)",
             "gs": "sprite geometry shader, no guard (must be reported)",
             "gs-guard": "sprite geometry shader with DKR_GS_GUARD",
             "broken": "light switch, the lint's model broken on purpose (K6; must be reported)"}
    lines.append("| run | draws | unsafe | fourth unit's input count | job change behind a draw | stale uniforms | "
                 "switches | geometry shader draws |")
    lines.append("|---|---|---|---|---|---|---|---|")
    for name in order:
        r = res[name]
        lines.append("| %s | %d | %d | %d | %d | %d | %d | %d |" % (names[name], r["draws"], r["unsafe"], r["unit4"],
                                                                r["role"], r["stale"], r["switches"], r["gs"]))
    lines.append("")
    problems = []
    if res["old"]["unit4"] == 0:
        problems.append("The old full switch, which locked the console in 4 races of 4, was not reported: the check is "
                        "blind (or the record has no program switches).")
    for name in ("light", "once", "fixed"):
        if res[name]["unsafe"]:
            problems.append("The %s has %d unsafe draws:" % (names[name], res[name]["unsafe"]))
            problems += ["```"] + res[name]["shown"] + ["```"]
        if res[name]["switches"] == 0:
            problems.append("The %s run has no program switch: the check saw nothing." % names[name])
    for name in full:
        if setup[name] == 0:
            problems.append("%s wrote no program set-up after a frame's first draw: it is not the full switch."
                            % full[name])
        if differ[name][0]:
            problems.append("%s leaves different registers or uniforms than the old full switch (%d draws):"
                            % (full[name], differ[name][0]))
            problems += ["```"] + differ[name][1][:MAX_SHOWN] + ["```"]
    if res["gs"]["role"] == 0 or res["gs"]["gs"] == 0:
        problems.append("The sprite geometry shader without the guard was not reported (%d geometry shader draws): "
                        "the check is blind." % res["gs"]["gs"])
    if res["gs-guard"]["unsafe"] or res["gs-guard"]["gs"] == 0:
        problems.append("The sprite geometry shader with DKR_GS_GUARD: %d unsafe draws, %d geometry shader draws:"
                        % (res["gs-guard"]["unsafe"], res["gs-guard"]["gs"]))
        problems += ["```"] + res["gs-guard"]["shown"] + ["```"]
    if res["broken"]["unsafe"] == 0:
        problems.append("The lint's model broken on purpose was not reported: the check is blind.")
    if problems:
        lines += ["**%s**" % problems[0]] + problems[1:]
    else:
        lines.append("The light switch and the full switch in citro3d's order (written once or twice) have no unsafe "
                     "draw; the full ones write the program set-up after a frame's first draw (%d draws) and leave "
                     "every register as the old full switch does at all %d draws. The old full switch is reported at "
                     "%d draws (the fourth unit left expecting one input attribute), the unguarded geometry shader at "
                     "%d, and the broken model at %d." % (setup["fixed"], draws, res["old"]["unit4"],
                                                          res["gs"]["role"], res["broken"]["unsafe"]))
    for path in list(words.values()) + list(state.values()):
        if os.path.exists(path):
            os.remove(path)
    return not problems, lines


def has_switch_lint(port_dir):
    with open(os.path.join(port_dir, "3ds", "gfx_c3d.c")) as f:
        return "DKR_GS_GUARD" in f.read()


# (DKR_KART_PAGE=0: the page is the Old 3DS default since Bench 33 run 113; this record is the kit's own draws)
KART_RECORD_ENV = {"DKR_HOST_OLD3DS": "1", "DKR_KART_CHUNK": "1", "DKR_KART_ONE_PROG": "1", "DKR_KART_PAGE": "0"}


KART_PAGE_RECORD_ENV = dict(KART_RECORD_ENV, DKR_KART_PAGE="2")


def check_kart(head, rec, out_dir, page=False):
    """The kart check (see the top). page (P86): the record was made with DKR_KART_PAGE=2, so each kart is a few draws
    from its texture page; the same must hold. Returns (ok, report lines)."""
    os.makedirs(out_dir, exist_ok=True)
    lines = ["### Kart chunks (DKR_KART_CHUNK)%s: copied against drawn, Old 3DS, bench tracks"
             % (" with the kart page (DKR_KART_PAGE=2)" if page else ""), ""]
    # (DKR_KC_PRIM 0 said: build 13 makes the colour patch the Old 3DS default; an older backend ignores it)
    runs = {"copied": {"DKR_KART_CHUNK": "1", "DKR_KC_PRIM": "0"}, "live": {"DKR_KART_CHUNK": "2", "DKR_KC_PRIM": "0"},
            "check": {"DKR_KART_CHUNK": "1", "DKR_KART_CHUNK_CHECK": "1", "DKR_KC_PRIM": "0"},
            "broken": {"DKR_KART_CHUNK": "1", "DKR_KART_CHUNK_CHECK": "2", "DKR_KC_PRIM": "0"}}
    with open(head, "rb") as f:
        prim = b"DKR_KC_PRIM" in f.read()
    if prim:
        # Build 12, DKR_KC_PRIM: the kart's colour out of the chunk's key and patched into the copied words. The
        # registers at every draw must be the ones without it; the chunk check must find 0 wrong with it; and with the
        # patch left out on purpose (=2, rule K6) both the registers and the check must say so.
        runs.update({"colour": {"DKR_KART_CHUNK": "1", "DKR_KC_PRIM": "1"},
                     "colour check": {"DKR_KART_CHUNK": "1", "DKR_KC_PRIM": "1", "DKR_KART_CHUNK_CHECK": "1"},
                     "colour broken": {"DKR_KART_CHUNK": "1", "DKR_KC_PRIM": "2"},
                     "colour broken check": {"DKR_KART_CHUNK": "1", "DKR_KC_PRIM": "2", "DKR_KART_CHUNK_CHECK": "1"}})
    res = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        jobs = {}
        for name, env in runs.items():
            e = {"REPLAY_OLD3DS": "1"}
            e.update(env)
            out = name in ("copied", "live")
            state = out or name in ("colour", "colour broken")
            jobs[name] = pool.submit(replay, head, rec, e, os.path.join(out_dir, "kart-%s.words" % name) if out else None,
                                     os.path.join(out_dir, "kart-%s.state" % name) if state else None)
        for name, j in jobs.items():
            try:
                res[name] = j.result()
            except RuntimeError as e:
                lines.append("- replay failed (%s):\n\n```\n%s\n```" % (name, e))
                return False, lines
    with open(os.path.join(out_dir, "kart-diff.txt"), "w") as d:
        wlines, wdiff, wshown = compare_words(os.path.join(out_dir, "kart-live.words"),
                                              os.path.join(out_dir, "kart-copied.words"), "kart words", d)
        draws, sdiff, sshown = compare_states(os.path.join(out_dir, "kart-live.state"),
                                              os.path.join(out_dir, "kart-copied.state"), "kart registers", d,
                                              ("drawn", "copied"), raw=True)
    hits = int(res["copied"].get("kc_hits", 0))
    checked, wrong = int(res["check"].get("kc_checked", 0)), int(res["check"].get("kc_wrong", 0))
    bchecked, bwrong = int(res["broken"].get("kc_checked", 0)), int(res["broken"].get("kc_wrong", 0))
    ok = wdiff == 0 and sdiff == 0 and hits > 0 and checked > 0 and wrong == 0 and bwrong > 0
    if prim:
        with open(os.path.join(out_dir, "kart-colour-diff.txt"), "w") as d:
            pdraws, pdiff, pshown = compare_states(os.path.join(out_dir, "kart-live.state"),
                                                   os.path.join(out_dir, "kart-colour.state"), "kart colour registers",
                                                   d, ("drawn", "colour patched"), raw=True)
            _, pbdiff, _ = compare_states(os.path.join(out_dir, "kart-live.state"),
                                          os.path.join(out_dir, "kart-colour broken.state"),
                                          "kart colour registers, broken", d, ("drawn", "colour unpatched"), raw=True)
        phits = int(res["colour"].get("kc_hits", 0))
        pchecked, pwrong = int(res["colour check"].get("kc_checked", 0)), int(res["colour check"].get("kc_wrong", 0))
        pbwrong = int(res["colour broken check"].get("kc_wrong", 0))
        prim_ok = pdiff == 0 and phits >= hits and pchecked > 0 and pwrong == 0 and pbdiff > 0 and pbwrong > 0
        ok = ok and prim_ok
    lines.append("| run | karts copied | kept | drawn live | compared | wrong | words/draw |")
    lines.append("|---|---|---|---|---|---|---|")
    for name in runs:
        r = res[name]
        lines.append("| %s | %d | %d | %d | %d | %d | %.1f |" % (
            name, r.get("kc_hits", 0), r.get("kc_kept", 0), r.get("kc_live", 0), r.get("kc_checked", 0),
            r.get("kc_wrong", 0), r.get("words/draw", 0)))
    lines.append("")
    lines.append("Copied against drawn: %d draw lines, %d with other words; %d draws, %d with other registers."
                 % (wlines, wdiff, draws, sdiff))
    if hits == 0:
        lines.append("**No kart was copied: the check saw nothing (no kit karts in the record, or chunks never kept).**")
    if wdiff or sdiff:
        lines.append("**Copied karts wrote other words or left other registers than drawn ones.**")
        lines += ["```"] + (wshown + sshown)[:MAX_SHOWN] + ["```"]
    if checked == 0 or wrong:
        lines.append("**The backend's chunk check compared %d karts, %d wrong.**" % (checked, wrong))
    if bwrong == 0:
        lines.append("**The check broken on purpose (camera offset unpatched) reported nothing: the check is blind.**")
    if ok:
        lines.append("Copied karts write the same words and leave the same registers as drawn ones (%d copied); the "
                     "check compared %d karts, 0 wrong, and broken on purpose reported %d of %d." % (
                         hits, checked, bwrong, bchecked))
    if prim:
        lines.append("")
        if prim_ok:
            lines.append("Colour patched (DKR_KC_PRIM=1): %d draws, 0 with other registers than drawn; %d karts copied "
                         "(%d without it); the check compared %d karts, 0 wrong. Left unpatched on purpose (=2): %d "
                         "draws with other registers, and the check reported %d." % (
                             pdraws, phits, hits, pchecked, pbdiff, pbwrong))
        else:
            lines.append("**Colour patched (DKR_KC_PRIM=1): %d of %d draws with other registers than drawn; %d karts "
                         "copied (%d without it); the check compared %d karts, %d wrong. Left unpatched on purpose "
                         "(=2): %d draws with other registers (0: the compare is blind), the check reported %d (0: the "
                         "check is blind).**" % (pdiff, pdraws, phits, hits, pchecked, pwrong, pbdiff, pbwrong))
            lines += ["```"] + pshown[:MAX_SHOWN] + ["```"]
    for name in runs:
        for ext in (".words", ".state"):
            path = os.path.join(out_dir, "kart-%s%s" % (name, ext))
            if os.path.exists(path):
                os.remove(path)
    return ok, lines


# (DKR_STEREO_FAST 0 and DKR_ONCE_JOIN 0 said: builds 11 and 12 make the fast frame and one list the Old 3DS defaults)
ONCE_3D = {"REPLAY_OLD3DS": "1", "DKR_STEREO3D": "2", "DKR_STEREO_ONCE": "1", "DKR_STEREO_FAST": "0",
           "DKR_ONCE_JOIN": "0"}
ONCE_FAST = {"DKR_STEREO_FAST": "1"}  # DKR_RAW_ONCE, DKR_KC_ONCE, DKR_STEREO_LEAN and DKR_STEREO_NEAR together
EYE_UNIFORM = 0  # shader.v.pica / transform*.v.pica: "eye" is c0 in every program a 3D frame draws with
MTX2_UNIFORMS = range(65, 69)  # transform2.v.pica's second matrix
VS_UNIFORMS_PORT = PORTS.index("vs uniforms") + 1
FOG_TABLE_PORT = PORTS.index("fog table") + 1


def eyes_compare(path, label, diff_out):
    """A stereo frame made once: its draws come twice in the state file, the left eye's run then the right's. At every
    draw of the right eye's run the registers must be the left's, except the render target (0x11C, 0x11D), the uniform
    write position (0x2C0), the early depth clear trigger (0x063), the eye uniform, and what the draw can't read: the
    fog table and colour while fog is off,
    and the second matrix under an entry point no draw has written it under (the karts' program writes it before
    its draws). Returns (draw pairs, differing, shown, odd frames)."""
    state, mtx2_entries = {}, set()
    pairs = differing = odd = 0
    shown = []

    def harmless(k, left):
        if k in (0x11C, 0x11D, 0x2C0, 0x063):  # 0x063 EARLYDEPTH_CLEAR: a trigger, not a setting
            return True
        if k >> 16 == VS_UNIFORMS_PORT:
            c = (k & 0xFFFF) // 4
            if c == EYE_UNIFORM:
                return True
            if c in MTX2_UNIFORMS:
                return state.get(0x2BA) not in mtx2_entries and left.get(0x2BA) not in mtx2_entries
        if k == 0x0E1 or k >> 16 == FOG_TABLE_PORT:
            return left.get(0x0E0, 0) & 7 == 0 and state.get(0x0E0, 0) & 7 == 0
        return False

    def one_frame(frame, draws):
        nonlocal pairs, differing, odd
        if len(draws) % 2:
            odd += 1
        half = len(draws) // 2
        snaps = []
        for i, p in enumerate(draws):
            for k in range(0, len(p), 2):
                state[p[k]] = p[k + 1]
                if p[k] >> 16 == VS_UNIFORMS_PORT and (p[k] & 0xFFFF) // 4 in MTX2_UNIFORMS:
                    mtx2_entries.add(state.get(0x2BA))
            if i < half:
                snaps.append(dict(state))
                continue
            left = snaps[i - half]
            bad = sorted(k for k in set(left) | set(state)
                         if left.get(k, 0) != state.get(k, 0) and not harmless(k, left))
            pairs += 1
            if bad:
                differing += 1
                text = "%s: frame %d draw %d: %s" % (label, frame, i - half, "; ".join(
                    "%s left 0x%08x, right 0x%08x" % (key_name(k), left.get(k, 0), state.get(k, 0)) for k in bad[:6]))
                if len(shown) < MAX_SHOWN:
                    shown.append(text)
                if differing <= MAX_DIFF_LINES:
                    diff_out.write(text + "\n")

    cur, draws = None, []
    for frame, _draw, p in read_states(path):
        if frame != cur:
            if draws:
                one_frame(cur, draws)
            cur, draws = frame, []
        draws.append(p)
    if draws:
        one_frame(cur, draws)
    return pairs, differing, shown, odd


def eye_uniform_compare(path_a, path_b):
    """The eye uniform (auto convergence's answer) at every draw of two runs. Returns (draws, differing)."""
    va, vb = {}, {}
    draws = differing = 0
    for a, b in zip(read_states(path_a), read_states(path_b)):
        for vals, pairs in ((va, a[2]), (vb, b[2])):
            for i in range(0, len(pairs), 2):
                if pairs[i] >> 16 == VS_UNIFORMS_PORT and (pairs[i] & 0xFFFF) // 4 == EYE_UNIFORM:
                    vals[pairs[i]] = pairs[i + 1]
        draws += 1
        differing += va != vb
    return draws, differing


def fast_jobs(res):
    return res["fast"].get("lists", 0)


def check_once(head, rec, out_dir):
    """The once check (see the top). Returns (ok, report lines)."""
    os.makedirs(out_dir, exist_ok=True)
    lines = ["### 3D frames made once with the 2D frame's fast paths (DKR_RAW_ONCE, DKR_KC_ONCE, DKR_STEREO_LEAN, "
             "DKR_STEREO_NEAR): Old 3DS, bench tracks, forced 3D", ""]
    runs = {"2D": {"REPLAY_OLD3DS": "1"},
            "each eye": {"REPLAY_OLD3DS": "1", "DKR_STEREO3D": "2", "DKR_STEREO_ONCE": "0"},
            "once": dict(ONCE_3D),
            "once raw": dict(ONCE_3D, DKR_RAW_ONCE="1"),
            "once lean near": dict(ONCE_3D, DKR_STEREO_LEAN="1", DKR_STEREO_NEAR="1"),
            "fast": dict(ONCE_3D, **ONCE_FAST),
            "fast live": dict(ONCE_3D, DKR_KART_CHUNK="2", **ONCE_FAST),
            "fast check": dict(ONCE_3D, DKR_KART_CHUNK_CHECK="1", DKR_RAW_REGS_CHECK="1", **ONCE_FAST),
            "broken": dict(ONCE_3D, DKR_RAW_ONCE="2", **ONCE_FAST),
            # Build 11, DKR_ONCE_JOIN: the frame as one command list, and rule K6's break (no right eye's words)
            "fast join": dict(ONCE_3D, DKR_ONCE_JOIN="1", **ONCE_FAST),
            "join broken": dict(ONCE_3D, DKR_ONCE_JOIN="2", **ONCE_FAST),
            "join no room": dict(ONCE_3D, DKR_ONCE_JOIN="3", **ONCE_FAST)}  # (the four lists after the words kept)
    files = {"once", "once raw", "once lean near", "fast", "fast live", "broken", "fast join", "join broken",
             "join no room"}
    res = {}

    def path(name, ext):
        return os.path.join(out_dir, "once-%s.%s" % (name.replace(" ", "-"), ext))

    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 2) as pool:
        jobs = {name: pool.submit(replay, head, rec, env, path(name, "words") if name in files else None,
                                  path(name, "state") if name in files else None) for name, env in runs.items()}
        for name, j in jobs.items():
            try:
                res[name] = j.result()
            except RuntimeError as e:
                lines.append("- replay failed (%s):\n\n```\n%s\n```" % (name, e))
                return False, lines
    with open(os.path.join(out_dir, "once-diff.txt"), "w") as d:
        rdraws, rdiff, rshown = compare_states(path("once", "state"), path("once raw", "state"), "once raw registers",
                                               d, ("citro3d", "raw"), raw=True, fog_off=True)
        _, lwdiff, lwshown = compare_words(path("once", "words"), path("once lean near", "words"), "lean near words", d)
        _, lsdiff, lsshown = compare_states(path("once", "state"), path("once lean near", "state"),
                                            "lean near registers", d, ("full", "lean near"))
        _, kwdiff, kwshown = compare_words(path("fast live", "words"), path("fast", "words"), "once kart words", d)
        _, ksdiff, ksshown = compare_states(path("fast live", "state"), path("fast", "state"), "once kart registers",
                                            d, ("drawn", "copied"), raw=True)
        edraws, ediff = eye_uniform_compare(path("once", "state"), path("fast", "state"))
        jdraws, jsdiff, _ = compare_states(path("fast", "state"), path("fast join", "state"), "one list registers", d,
                                           ("four lists", "one list"), raw=True)
        _, jndiff, _ = compare_states(path("fast", "state"), path("join no room", "state"),
                                      "one list registers (no room)", d, ("four lists", "no room"), raw=True)
        _, jbdiff, jbshown = compare_states(path("fast", "state"), path("join broken", "state"),
                                            "one list registers (broken)", d, ("four lists", "one list"), raw=True)
        eyes = {name: eyes_compare(path(name, "state"), "eyes (%s)" % name, d)
                for name in ("once", "once raw", "fast", "broken", "fast join")}
    fast, chk = res["fast"], res["fast check"]
    hits = int(fast.get("kc_hits", 0))
    kchecked, kwrong = int(chk.get("kc_checked", 0)), int(chk.get("kc_wrong", 0))
    rchecked, rwrong = int(chk.get("raw_checked", 0)), int(chk.get("raw_differ", 0))
    eyes_ok = all(eyes[n][1] == 0 and eyes[n][3] == 0 and eyes[n][0] > 0
                  for n in ("once", "once raw", "fast", "fast join"))
    join, twod = res["fast join"], res["2D"]
    # (every 3D frame of the record has room for the copy: one list each where the fast frame hands over four)
    join_ok = (jsdiff == 0 and jdraws > 0 and jbdiff > 0 and jndiff == 0 and
               res["join no room"].get("lists", 0) == fast_jobs(res) and
               join.get("lists", 0) > 0 and join.get("lists", 0) * 4 == fast_jobs(res))
    ok = (rdiff == 0 and lwdiff == 0 and lsdiff == 0 and kwdiff == 0 and ksdiff == 0 and ediff == 0 and edraws > 0 and
          hits > 0 and fast.get("raw_draws", 0) > 0 and kchecked > 0 and kwrong == 0 and rchecked > 0 and
          rwrong == 0 and eyes_ok and eyes["broken"][1] > 0 and join_ok)
    lines.append("| run | draws | words | raw draws | karts copied | GPU jobs |")
    lines.append("|---|---|---|---|---|---|")
    for name in runs:
        r = res[name]
        lines.append("| %s | %d | %d | %d | %d | %d |" % (name, r.get("draws", 0), r.get("words", 0),
                                                         r.get("raw_draws", 0), r.get("kc_hits", 0), r.get("jobs", 0)))
    lines.append("")
    lines.append("Raw against citro3d, frame made once: %d draws, %d with other registers. Lean draw and short noting "
                 "against the full draw: %d draw lines with other words, %d draws with other registers. Karts copied "
                 "against drawn: %d and %d. Eye uniform, fast against citro3d: %d of %d draws differ."
                 % (rdraws, rdiff, lwdiff, lsdiff, kwdiff, ksdiff, ediff, edraws))
    lines.append("Right eye's run against the left's: " + "; ".join(
        "%s %d of %d draws differ" % (n, eyes[n][1], eyes[n][0]) for n in ("once", "once raw", "fast", "broken")) + ".")
    lines.append("The backend's own checks in the fast frame: raw blocks %d compared, %d differ; karts %d compared, "
                 "%d wrong." % (rchecked, rwrong, kchecked, kwrong))
    lines.append("One command list (DKR_ONCE_JOIN) against four: %d of %d draws with other registers, %d command "
                 "lists against %d (2D: %d); with no room for the copy %d draws with other registers in %d "
                 "lists; with the right eye's words left out on purpose %d draws were reported%s."
                 % (jsdiff, jdraws, join.get("lists", 0), fast_jobs(res), twod.get("lists", 0), jndiff,
                    res["join no room"].get("lists", 0), jbdiff,
                    " (first: %s)" % jbshown[0] if jbshown else ""))
    if not join_ok:
        lines.append("**The frame as one list is not the frame as four, or its break was not reported.**")
    shown = rshown + lwshown + lsshown + kwshown + ksshown
    for n in ("once", "once raw", "fast"):
        shown += eyes[n][2]
    if hits == 0 or fast.get("raw_draws", 0) == 0:
        lines.append("**The fast frame copied no kart or drew nothing raw: the check saw nothing.**")
    if not eyes_ok or rdiff or lwdiff or lsdiff or kwdiff or ksdiff or ediff:
        lines.append("**The fast 3D frame is not the citro3d frame made once.**")
        lines += ["```"] + shown[:MAX_SHOWN] + ["```"]
    if eyes["broken"][1] == 0:
        lines.append("**Broken on purpose (DKR_RAW_ONCE=2: nothing forgotten at the frame's start) the eyes compare "
                     "reported nothing: the check is blind.**")
    if ok:
        lines.append("The fast 3D frame leaves the registers of the citro3d frame made once for both eyes; broken on "
                     "purpose the eyes compare reported %d draws (first: %s)."
                     % (eyes["broken"][1], eyes["broken"][2][0] if eyes["broken"][2] else "-"))
    for name in files:
        for ext in ("words", "state"):
            if os.path.exists(path(name, ext)):
                os.remove(path(name, ext))
    return ok, lines


def has_raw_once(port_dir):
    with open(os.path.join(port_dir, "3ds", "gpu_raw.inc")) as f:
        return "DKR_RAW_ONCE" in f.read()


# DKR_LOAD_VRAM_STAGE (#742: 7-11 buffers of 256 KB held at once lost textures): 2 buffers of at most 256 KB. Checked
# with VRAM allocated from one bank first (REPLAY_VRAM_PACK), the worst case: in turns between the banks, as on the
# console, a load's textures are hardly ever neighbours and staging buffers stay tiny. The break (rule K6: no cap on
# held buffers) shows in how many are held, as this record's buffers are too small to pass the budget in KB.
STAGE_PEAK_BUDGET_KB = 512
STAGE_HELD_MAX = 2
VRAM_RECORD_ENV = {"DKR_HOST_OLD3DS": "1", "DKR_RECORD_TO_VRAM": "1", "DKR_LOAD_VRAM_EARLY": "1"}


def check_vram(head, rec, out_dir):
    """P85 (DKR_LOAD_VRAM_BATCH / _EARLY / _CHECK): the Old 3DS levels record's loads, their VRAM copies batched and
    started during the load; the backend's copy check (each copy read back and compared with its source) must count 0
    differ, and broken on purpose (the load's first copy job's VRAM filled with a pattern, rule K6) must count some. Returns (ok, lines)."""
    os.makedirs(out_dir, exist_ok=True)
    lines = ["### Load VRAM copies (DKR_LOAD_VRAM_BATCH, _EARLY, _CHECK): Old 3DS, level loads", ""]
    base_env = {"REPLAY_OLD3DS": "1", "DKR_LOAD_VRAM_BATCH": "1", "DKR_LOAD_VRAM_EARLY": "1"}
    # (Since run 98 BATCH and EARLY are Old 3DS defaults: the old ways are named with 0.)
    runs = {"one by one": {"REPLAY_OLD3DS": "1", "DKR_LOAD_VRAM_BATCH": "0", "DKR_LOAD_VRAM_EARLY": "0"},
            "batched at the end": {"REPLAY_OLD3DS": "1", "DKR_LOAD_VRAM_BATCH": "1", "DKR_LOAD_VRAM_EARLY": "0"},
            "batched": dict(base_env),
            "check": dict(base_env, DKR_LOAD_VRAM_CHECK="1"), "broken": dict(base_env, DKR_LOAD_VRAM_CHECK="2"),
            "staged": dict(base_env, DKR_LOAD_VRAM_STAGE="1", REPLAY_VRAM_PACK="1"),
            "staged check": dict(base_env, DKR_LOAD_VRAM_STAGE="1", DKR_LOAD_VRAM_CHECK="1", REPLAY_VRAM_PACK="1"),
            "staged broken": dict(base_env, DKR_LOAD_VRAM_STAGE="1", DKR_LOAD_VRAM_CHECK="2", REPLAY_VRAM_PACK="1"),
            # 2026-12-17 (#742): the staging buffers' peak must stay within STAGE_PEAK_BUDGET_KB; K6: held without a cap
            "staged uncapped": dict(base_env, DKR_LOAD_VRAM_STAGE="1", DKR_LOAD_VRAM_STAGE_HELD="8",
                                    REPLAY_VRAM_PACK="1"),
            "cpu": dict(base_env, DKR_LOAD_VRAM_CPU="1"),
            "cpu check": dict(base_env, DKR_LOAD_VRAM_CPU="1", DKR_LOAD_VRAM_CHECK="1"),
            "cpu broken": dict(base_env, DKR_LOAD_VRAM_CPU="1", DKR_LOAD_VRAM_CHECK="2")}
    res = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        jobs = {name: pool.submit(replay, head, rec, env) for name, env in runs.items()}
        for name, j in jobs.items():
            try:
                res[name] = j.result()
            except RuntimeError as e:
                lines.append("- replay failed (%s):\n\n```\n%s\n```" % (name, e))
                return False, lines
    copies = int(res["batched"].get("lv_copies", 0))
    early = int(res["batched"].get("lv_early", 0))
    checked, wrong = int(res["check"].get("lv_checked", 0)), int(res["check"].get("lv_wrong", 0))
    bwrong = int(res["broken"].get("lv_wrong", 0))
    schecked, swrong = int(res["staged check"].get("lv_checked", 0)), int(res["staged check"].get("lv_wrong", 0))
    sbwrong = int(res["staged broken"].get("lv_wrong", 0))
    ok = copies > 0 and checked > 0 and wrong == 0 and bwrong > 0 and int(res["batched at the end"].get("lv_copies", 0)) > 0
    ok = ok and schecked > 0 and swrong == 0 and sbwrong > 0
    speak = int(res["staged"].get("lv_stage_peak_kb", -1))
    upeak = int(res["staged uncapped"].get("lv_stage_peak_kb", -1))
    held, uheld = (int(res[name].get("lv_stages_held", 0)) for name in ("staged", "staged uncapped"))
    ok = ok and 0 < speak <= STAGE_PEAK_BUDGET_KB and 0 < held <= STAGE_HELD_MAX < uheld
    cchecked, cwrong = int(res["cpu check"].get("lv_checked", 0)), int(res["cpu check"].get("lv_wrong", 0))
    cbwrong = int(res["cpu broken"].get("lv_wrong", 0))
    cjobs = int(res["cpu"].get("lv_jobs", 0))
    ok = ok and cchecked > 0 and cwrong == 0 and cbwrong > 0 and cjobs == 0
    lines.append("| run | textures copied | GPU jobs | started early | compared | differ |")
    lines.append("|---|---|---|---|---|---|")
    for name in runs:
        r = res[name]
        lines.append("| %s | %d | %d | %d | %d | %d |" % (name, r.get("lv_copies", 0), r.get("lv_jobs", 0),
                                                         r.get("lv_early", 0), r.get("lv_checked", 0),
                                                         r.get("lv_wrong", 0)))
    lines.append("")
    if copies == 0:
        lines.append("**No texture was copied in a batch: the check saw nothing (no loads, or no textures for VRAM).**")
    if checked == 0 or wrong:
        lines.append("**The copy check compared %d textures, %d differ.**" % (checked, wrong))
    if bwrong == 0:
        lines.append("**The check broken on purpose (first copy job's VRAM filled with a pattern) reported nothing: the check is blind.**")
    if not (0 < speak <= STAGE_PEAK_BUDGET_KB and 0 < held <= STAGE_HELD_MAX):
        lines.append("**%d staging buffers held at once, peak %d KB (at most %d, %d KB): linear memory at a load "
                     "(#742).**"
                     % (held, speak, STAGE_HELD_MAX, STAGE_PEAK_BUDGET_KB))
    if uheld <= STAGE_HELD_MAX:
        lines.append("**Broken on purpose (no cap on held staging buffers) %d were held at once: the check is blind.**"
                     % uheld)
    else:
        lines.append("Staging: %d buffers held at once, peak %d KB (at most %d, %d KB); with no cap (K6) %d held, "
                     "%d KB, reported." % (held, speak, STAGE_HELD_MAX, STAGE_PEAK_BUDGET_KB, uheld, upeak))
    if schecked == 0 or swrong or sbwrong == 0:
        lines.append("**Staged copies (DKR_LOAD_VRAM_STAGE): compared %d, %d differ; broken on purpose %d.**"
                     % (schecked, swrong, sbwrong))
    if cchecked == 0 or cwrong or cbwrong == 0 or cjobs:
        lines.append("**CPU copies (DKR_LOAD_VRAM_CPU): %d GPU jobs, compared %d, %d differ; broken on purpose %d.**"
                     % (cjobs, cchecked, cwrong, cbwrong))
    if ok:
        lines.append("CPU copies: 0 GPU jobs; compared %d, 0 differ, broken on purpose reported %d." % (cchecked, cbwrong))
        lines.append("Staged copies: %d GPU jobs (batched %d); compared %d, 0 differ, broken on purpose reported %d."
                     % (int(res["staged"].get("lv_jobs", 0)), int(res["batched"].get("lv_jobs", 0)), schecked, sbwrong))
        lines.append("Batched copies (%d textures, %d started during the load) hold their sources' bytes: the check "
                     "compared %d, 0 differ, and broken on purpose reported %d." % (copies, early, checked, bwrong))
    return ok, lines


# An Old 3DS's linear memory as the backend sees it: with a level loaded ~1.4 MB is left (#745, #759-#761: 1404-1446
# KB), and a load dips to a few hundred KB.
ROOM_LINEAR_KB = 9750
ROOM_CASES = {
    # A bench races with anti-aliasing off, then its end puts the player's 2x back just before the next load (#761)
    "bench exit": ["load3+5:aa0,load5+20:aa2", "load8+5:aa0,load10+20:aa2", "load9+5:aa0,load11+20:aa2",
                   "load12+5:aa0,load14+20:aa2"],
    # Settings: played with it off, then turned on
    "anti-aliasing on in Settings": ["load5+5:aa0,load8+3:aa2", "load9+5:aa0,load10+3:aa2",
                                     "load13+5:aa0,load14+3:aa2"],
    # 3D has anti-aliasing off on an Old 3DS. The slider alone never lost a texture (207 runs, 2026-12-23): the two
    # eyes' targets take the 2x target's own holes and give them back. It did when 2x is turned on while 3D is up.
    "anti-aliasing turned on in 3D, then 2D": ["load1+1:aa0,load5+5:3d1,load7+20:aa2,load7+25:3d0",
                                               "load1+1:aa0,load8+5:3d1,load9+20:aa2,load9+25:3d0",
                                               "load1+1:aa0,load9+5:3d1,load11+20:aa2,load11+25:3d0"],
}
# Where the old way loses nothing: only the fixed way is run
ROOM_SAFE_CASES = {
    "3D slider up, then down": ["load3+5:3d1,load5+20:3d0", "load8+5:3d1,load10+20:3d0", "load12+5:3d1,load14+20:3d0"],
}
# 4x on an Old 3DS: its target takes 3 of the 6 MB. A texture may find no memory at first, but none may be missing in a
# frame drawn, and where 4x has no room 2x must come instead: the record decides whether it has (4 of 45 changes on
# 2026-12-23), so one case takes either and the other has no hole for it. (changes, more settings, the anti-aliasing
# at the end: 1 4x, 2 2x)
ROOM_4X = {
    "4x turned on": (["load3+20:aa1", "load6+20:aa1", "load7+3:aa1", "load7+20:aa1", "load11+20:aa1",
                      "load8+20:aa1", "load5+5:aa0,load7+20:aa1", "load9+5:aa0,load11+20:aa1"], {}, (1, 2)),
    "4x turned on, no room for it": (["load8+20:aa1", "load10+3:aa1", "load14+3:aa1"],
                                     {"REPLAY_VRAM_LARGEST_KB": "1000"}, (2,)),
}


def check_room(head, rec, out_dir):
    """#761 (DKR_TEX_ROOM, DKR_TEX_RETRY): render targets made again among an Old 3DS's textures, then more loads.
    Returns (ok, lines)."""
    os.makedirs(out_dir, exist_ok=True)
    ways = {"fixed": ("1", "1"), "old way": ("0", "0"), "room only": ("1", "0"), "retry only": ("0", "1"),
            "a move left out": ("2", "1")}
    lines = ["### Textures when render targets are made again (DKR_TEX_ROOM, DKR_TEX_RETRY): Old 3DS memory", "",
             "| case | way | textures failed | missing at a load's end | missing in a frame drawn | pictures "
             "compared | wrong | wanted target at the end |", "|---|---|---|---|---|---|---|---|"]
    keys = ("tex_failed", "tex_missing_worst", "tex_missing_shown", "tex_checked", "tex_wrong")
    total = {way: [0] * 6 for way in ways}
    base = {"REPLAY_OLD3DS": "1", "REPLAY_LINEAR_KB": str(ROOM_LINEAR_KB)}
    old_failed = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        jobs = [(case, way, [pool.submit(replay, head, rec, dict(base, REPLAY_MODES=m, DKR_TEX_ROOM=room,
                                                                 DKR_TEX_RETRY=retry)) for m in modes])
                for case, modes in ROOM_CASES.items() for way, (room, retry) in ways.items()]
        for case, way, runs in jobs:
            try:
                res = [j.result() for j in runs]
            except RuntimeError as e:
                lines.append("\nreplay failed (%s, %s):\n\n```\n%s\n```" % (case, way, e))
                return False, lines
            row = [int(sum(r[k] for r in res)) for k in keys]
            row.append(sum(1 for r in res if r["aa_end"] == 2))
            if way == "old way":
                old_failed[case] = row[0]
            total[way] = [a + b for a, b in zip(total[way], row)]
            lines.append("| %s | %s | %d | %d | %d | %d | %d | %d of %d |" % (case, way, *row, len(res)))
        fixed = dict(base, DKR_TEX_ROOM="1", DKR_TEX_RETRY="1")
        problems = []
        old = dict(base, DKR_TEX_ROOM="0", DKR_TEX_RETRY="0")
        for case, way, env, modes, aa in [(c, "fixed", fixed, m, (2,)) for c, m in ROOM_SAFE_CASES.items()] + [
                (c, way, dict(env, **more), m, aa) for c, (m, more, aa) in ROOM_4X.items()
                for way, env in (("fixed", fixed), ("old way", old))]:
            try:
                res = [j.result() for j in [pool.submit(replay, head, rec, dict(env, REPLAY_MODES=m)) for m in modes]]
            except RuntimeError as e:
                lines.append("\nreplay failed (%s, %s):\n\n```\n%s\n```" % (case, way, e))
                return False, lines
            row = [int(sum(r[k] for r in res)) for k in keys]
            back = sum(1 for r in res if r["aa_end"] in aa)
            lines.append("| %s | %s | %d | %d | %d | %d | %d | %d of %d |" % (case, way, *row, back, len(res)))
            if way == "old way":
                # Rule K6's break for the 4x rows
                if row[2] == 0 or back == len(res):
                    problems.append("the old way lost no texture or no target in \"%s\": the check is blind there"
                                    % case)
            elif row[1] or row[2] or row[4] or not row[3] or back != len(res):
                problems.append("%s: %d textures missing at a load's end, %d in a frame drawn, %d of %d pictures "
                                "wrong, the target wanted came in %d of %d runs"
                                % (case, row[1], row[2], row[4], row[3], back, len(res)))
    lines.append("")
    count = sum(len(m) for m in ROOM_CASES.values())
    for way in ("fixed", "room only"):
        failed, missing, shown, checked, wrong, aa = total[way]
        if failed or missing or shown or wrong or not checked or aa != count:
            problems.append("%s: %d textures failed, %d missing, %d of %d pictures wrong, 2x came back in %d of %d runs"
                            % (way, failed, missing, wrong, checked, aa, count))
    if total["retry only"][0] == 0 or total["retry only"][1]:
        problems.append("retry only: %d failed (some must), %d still missing at a load's end (none may)"
                        % tuple(total["retry only"][:2]))
    for case, failed in old_failed.items():
        if failed == 0:
            problems.append("the old way lost no texture in \"%s\": the check is blind there" % case)
    if total["a move left out"][4] == 0:
        problems.append("a move left out on purpose was not reported: the picture compare is blind")
    lines += ["**%s**" % p for p in problems]
    if not problems:
        lines.append("No texture was missing in a frame drawn after any change (the old way lost %d at 2x); a move "
                     "left out on purpose: %d wrong pictures reported."
                     % (total["old way"][0], total["a move left out"][4]))
    return not problems, lines


def check_home(head, rec, out_dir):
    """DKR_HOME_SAFE (plat_3ds.c): the HOME menu asked for in the middle of a load's GPU copies to VRAM (the title
    screen's scenes load textures at every camera cut). After the n-th copy job no other copy may be handed to the GPU
    before the renderer stops for it (the frame being drawn may end) (replay stubs: REPLAY_AWAY_AT_COPY); the load then finishes with the same copies, and the copy
    check still finds every texture right. Broken on purpose (rule K6): DKR_HOME_SAFE=0 must report a job let through.
    Returns (ok, lines)."""
    os.makedirs(out_dir, exist_ok=True)
    lines = ["### HOME menu during a load's GPU copies (DKR_HOME_SAFE): Old 3DS, level loads", ""]
    base = {"REPLAY_OLD3DS": "1", "DKR_LOAD_VRAM_BATCH": "1", "DKR_LOAD_VRAM_EARLY": "1"}
    runs = {"batched, no HOME": dict(base),
            "batched, HOME after copy 1": dict(base, REPLAY_AWAY_AT_COPY="1"),
            "batched, HOME after copy 40": dict(base, REPLAY_AWAY_AT_COPY="40", DKR_LOAD_VRAM_CHECK="1"),
            "batched, HOME after copy 90": dict(base, REPLAY_AWAY_AT_COPY="90"),
            "staged, HOME after copy 20": dict(base, DKR_LOAD_VRAM_STAGE="1", REPLAY_AWAY_AT_COPY="20"),
            "one by one, HOME after copy 5": {"REPLAY_OLD3DS": "1", "DKR_LOAD_VRAM_BATCH": "0",
                                              "DKR_LOAD_VRAM_EARLY": "0", "REPLAY_AWAY_AT_COPY": "5"},
            "broken (DKR_HOME_SAFE=0), HOME after copy 40": dict(base, REPLAY_AWAY_AT_COPY="40", DKR_HOME_SAFE="0"),
            # A3 (DKR_HOME_QUEUE): HOME while textures still move to VRAM frame by frame (promote_textures): the frame
            # after the stop must not queue copies the stopped GPU queue then drops.
            "moves, HOME at a frame's top": {"REPLAY_OLD3DS": "1", "DKR_LOAD_VRAM_BATCH": "0",
                                             "DKR_LOAD_VRAM_EARLY": "0", "REPLAY_AWAY_AT_PROMOTE": "3"},
            "broken (DKR_HOME_QUEUE=0), moves, HOME at a frame's top": {
                "REPLAY_OLD3DS": "1", "DKR_LOAD_VRAM_BATCH": "0", "DKR_LOAD_VRAM_EARLY": "0",
                "REPLAY_AWAY_AT_PROMOTE": "3", "DKR_HOME_QUEUE": "0"}}
    res = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        jobs = {name: pool.submit(replay, head, rec, env) for name, env in runs.items()}
        for name, j in jobs.items():
            try:
                res[name] = j.result()
            except RuntimeError as e:
                lines.append("- replay failed (%s):\n\n```\n%s\n```" % (name, e))
                return False, lines
    lines.append("| run | GPU copies | renderer stopped | copies let through before it stopped | copies the GPU queue "
                 "dropped | textures copied | compared | differ | verdict |")
    lines.append("|---|---|---|---|---|---|---|---|---|")
    ok = True
    plain = int(res["batched, no HOME"].get("lv_copies", 0))
    for name in runs:
        r = res[name]
        asked = "home_wrong" in r
        wrong = int(r.get("home_wrong", 0))
        broken = name.startswith("broken")
        dropped = int(r.get("home_dropped", 0))
        if not asked:
            verdict = "no HOME asked"
        elif "DKR_HOME_QUEUE" in name:
            verdict = "reported (as it must)" if dropped else "**NOT reported: the check is blind**"
            ok = ok and dropped > 0
        elif "frame's top" in name:
            verdict = "right" if not dropped and r.get("home_stopped", 0) else "**WRONG**"
            ok = ok and dropped == 0 and int(r.get("home_stopped", 0)) == 1
        elif broken:
            verdict = "reported (as it must)" if wrong else "**NOT reported: the check is blind**"
            ok = ok and wrong == 1
        else:
            verdict = "right" if not wrong and not dropped else "**WRONG**"
            ok = ok and wrong == 0 and dropped == 0 and \
                int(r.get("home_copies", 0)) >= int(r.get("home_asked_after_copy", 1))
        if asked and not broken and name.startswith(("batched", "staged")):
            ok = ok and int(r.get("lv_copies", 0)) == plain and int(r.get("lv_wrong", 0)) == 0
        lines.append("| %s | %d | %s | %d | %d | %d | %d | %d | %s |" % (
            name, r.get("home_copies", 0), ("yes" if r.get("home_stopped", 0) else "no") if asked else "-",
            r.get("home_jobs_before_stop", 0), r.get("home_dropped", 0), r.get("lv_copies", 0),
            r.get("lv_checked", 0), r.get("lv_wrong", 0), verdict))
    lines.append("")
    if plain == 0:
        lines.append("**No texture was copied to VRAM in a batch: the record has no loads to ask the HOME menu in.**")
        ok = False
    if ok:
        lines.append("Asked in the middle of a load's copies, the renderer stopped before handing the GPU another copy "
                     "every time, and the load then copied the same %d textures (compared after a stop: 0 differ). "
                     "Broken on purpose (DKR_HOME_SAFE=0) reported the copies let through. Asked at a frame's top while "
                     "textures still moved to VRAM, the GPU queue dropped no copy; broken on purpose "
                     "(DKR_HOME_QUEUE=0) reported the copies it dropped." % plain)
    return ok, lines


FLAG_GAS = 1 << 18  # citro3d's C3DiF_Gas
RETURN_EARLY, RETURN_RACE = "100", "350"  # The kart record's frames the HOME menu is opened at: menus, mid-race


def check_home_return(head, rec, out_dir):
    """DKR_HOME_GAS (gfx_c3d.c): a trip to the HOME menu and back (REPLAY_HOME_AT: every APT hook in libctru's order,
    citro3d's own included) must cost the frames after it nothing. Kart record: as many karts copied as without the
    trip, before and after it; no gas flag left; the raw words' registers at every draw those of citro3d after the same
    trip; the backend's raw and kart checks 0 wrong. The lid's hooks (sleep) must leave the flag alone without the fix.
    Broken on purpose (rule K6): DKR_HOME_GAS=0 must leave the flag, and copy no kart after a trip in the menus.
    Returns (ok, lines)."""
    os.makedirs(out_dir, exist_ok=True)
    lines = ["### Back from the HOME menu (DKR_HOME_GAS): bench tracks", ""]
    old, new = {"REPLAY_OLD3DS": "1", "DKR_KART_CHUNK": "1"}, {"REPLAY_OLD3DS": "0", "DKR_RAW_REGS": "1"}
    early, race = {"REPLAY_HOME_AT": RETURN_EARLY}, {"REPLAY_HOME_AT": RETURN_RACE}
    broken = {"DKR_HOME_GAS": "0"}
    checks = {"DKR_RAW_REGS_CHECK": "1", "DKR_KART_CHUNK_CHECK": "1"}
    runs = {"Old, no HOME": dict(old),
            "Old, HOME in the menus": dict(old, **early),
            "Old, HOME in a race": dict(old, **race),
            "Old, HOME in a race, checks on": dict(old, **race, **checks),
            "Old, HOME in a race, karts drawn": dict(old, **dict(race, DKR_KART_CHUNK="2")),
            # (Without the kart chunks' pool: with it only in one of the two, the buffers' addresses differ)
            "Old, HOME in a race, no chunks": dict(old, **dict(race, DKR_KART_CHUNK="0")),
            "Old, HOME in a race, no chunks, citro3d": dict(old, **dict(race, DKR_KART_CHUNK="0", DKR_RAW_REGS="0")),
            "Old, lid in a race, no fix": dict(old, **race, **broken, REPLAY_HOME_LID="1"),
            "Old, broken, HOME in the menus": dict(old, **early, **broken),
            "Old, broken, HOME in a race": dict(old, **race, **broken),
            "New, HOME in a race": dict(new, **race),
            "New, HOME in a race, checks on": dict(new, **race, DKR_RAW_REGS_CHECK="1"),
            "New, HOME in a race, citro3d": dict(new, **race, DKR_RAW_REGS="0"),
            "New, broken, HOME in a race": dict(new, **race, **broken)}
    pairs = [("Old, HOME in a race, no chunks, citro3d", "Old, HOME in a race, no chunks"),
             ("Old, HOME in a race, karts drawn", "Old, HOME in a race"),
             ("New, HOME in a race, citro3d", "New, HOME in a race")]
    states = {n: os.path.join(out_dir, "return-%s.state" % n.replace(", ", "-").replace(" ", "_"))
              for pair in pairs for n in pair}
    res = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        jobs = {name: pool.submit(replay, head, rec, env, None, states.get(name)) for name, env in runs.items()}
        for name, j in jobs.items():
            try:
                res[name] = j.result()
            except RuntimeError as e:
                lines.append("- replay failed (%s):\n\n```\n%s\n```" % (name, e))
                return False, lines
    ok = True
    shown = []
    plain = int(res["Old, no HOME"].get("kc_hits", 0))
    lines.append("| run | gas flag after | karts copied before | after | raw blocks compared, wrong | karts compared, "
                 "wrong | verdict |")
    lines.append("|---|---|---|---|---|---|---|")
    for name, r in res.items():
        gas = bool(int(r.get("return_flags", 0)) & FLAG_GAS)
        before, after = int(r.get("return_hits_before", 0)), int(r.get("return_hits_after", 0))
        raw, kart = (int(r.get("raw_checked", 0)), int(r.get("raw_differ", 0))), \
            (int(r.get("kc_checked", 0)), int(r.get("kc_wrong", 0)))
        if name == "Old, no HOME":
            good, verdict = plain > 0, "no HOME"
            after = plain
        elif "broken" in name:
            good = r.get("return_done", 0) == 1 and gas
            if name == "Old, broken, HOME in the menus":
                good = good and after == 0
            elif name.startswith("Old"):
                good = good and before + after < plain
            verdict = "reported (as it must)" if good else "**NOT reported: the check is blind**"
        else:
            good = r.get("return_done", 0) == 1 and not gas and raw[1] == 0 and kart[1] == 0
            if "checks on" in name:
                good = good and raw[0] > 0 and (kart[0] > 0 or name.startswith("New"))
            elif name in ("Old, HOME in the menus", "Old, HOME in a race", "Old, lid in a race, no fix"):
                good = good and before + after == plain and after > 0
            if name == "Old, HOME in a race":
                good = good and before > 0
            verdict = "right" if good else "**WRONG**"
        ok = ok and good
        lines.append("| %s | %s | %d | %d | %d, %d | %d, %d | %s |" % (
            (name, "yes" if gas else "no", before, after) + raw + kart + (verdict,)))
    lines.append("")
    with open(os.path.join(out_dir, "home-return-diff.txt"), "w") as d:
        for want, got in pairs:
            draws, differ, more = compare_states(states[want], states[got], got, d, ("expected", "got"), raw=True)
            shown += more
            ok = ok and draws > 0 and differ == 0
            lines.append("- %s, against %s: %d draws, %d with other registers." % (got, want, draws, differ))
    if shown:
        lines += ["```"] + shown[:MAX_SHOWN] + ["```"]
    for path in states.values():
        os.remove(path)
    return ok, lines


def check_home_picture(head, rec, out_dir):
    """DKR_HOME_PICTURE (gfx_c3d.c): the HOME menu opened every 5 frames of the title intro, in turn at a frame's top and
    at its end, with the GPU queue, the VRAM allocator and the screens as on the 3DS (stubs_ctru.c, REPLAY_SCREENS).
    Going out, the HOME menu's picture of the game must be the last finished frame, also once the system has copied the
    pictures on screen into VRAM; coming back, that picture must stay until a new frame's transfer is done; no picture
    is ever shown before its transfer, and no GPU job is lost. Broken on purpose (rule K6): DKR_HOME_PICTURE=0 must
    report the way out (3D slider raised after a 2D start), a HOME hook that doesn't wait for the GPU the lost jobs, and
    a swap without a transfer the way back. Returns (ok, lines)."""
    os.makedirs(out_dir, exist_ok=True)
    lines = ["### The picture on the way to the HOME menu and back (DKR_HOME_PICTURE): title intro", ""]
    old, new = {"REPLAY_OLD3DS": "1"}, {"REPLAY_OLD3DS": "0"}
    narrow, up = {"BENCH_WIDE800": "0"}, {"REPLAY_SLIDER_AT": "12"}
    runs = {"New, 800 pixels, 4x": dict(new, DKR_AA="1"), "New, 800 pixels, 2x": dict(new, DKR_AA="2"),
            "New, 4x": dict(new, **narrow, DKR_AA="1"), "New, 2x": dict(new, **narrow, DKR_AA="2"),
            "New, 3D from the start": dict(new, REPLAY_SLIDER_AT="1"),
            "New, 800 pixels, then 3D": dict(new, **up, DKR_AA="1"),
            "New, 4x, then 3D": dict(new, **up, **narrow, DKR_AA="1"),
            "New, 2x, then 3D": dict(new, **up, **narrow, DKR_AA="2"),
            "Old, 2x": dict(old, DKR_AA="2"), "Old, 4x": dict(old, DKR_AA="1"), "Old, no anti-aliasing": dict(old, DKR_AA="0"),
            "Old, 800 pixels": dict(old, BENCH_WIDE800="1"), "Old, 3D": dict(old, DKR_STEREO3D="2"),
            # The slider moved in the very frame the HOME menu opens in: the picture shown is the last mode's
            "New, 800 pixels, slider up and down": dict(new, DKR_AA="1", REPLAY_SLIDER_EVERY="10"),
            "New, 4x, slider up and down": dict(new, **narrow, DKR_AA="1", REPLAY_SLIDER_EVERY="10"),
            "Old, 2x, slider up and down": dict(old, DKR_AA="2", REPLAY_SLIDER_EVERY="10"),
            # The renderer not stopped in its 2 s: the trip between a frame's start and its end
            "New, 800 pixels, late renderer": dict(new, DKR_AA="1", REPLAY_HOME_LATE="1"),
            "New, 4x, then 3D, late renderer": dict(new, **up, **narrow, DKR_AA="1", REPLAY_HOME_LATE="1"),
            "Old, 2x, late renderer": dict(old, DKR_AA="2", REPLAY_HOME_LATE="1"),
            "Old, 3D, late renderer": dict(old, DKR_STEREO3D="2", REPLAY_HOME_LATE="1"),
            "broken (DKR_HOME_PICTURE=0), New, 4x, then 3D, late renderer":
                dict(new, **up, **narrow, DKR_AA="1", REPLAY_HOME_LATE="1", DKR_HOME_PICTURE="0"),
            "broken (DKR_HOME_PICTURE=0), New, 800 pixels, then 3D": dict(new, **up, DKR_AA="1", DKR_HOME_PICTURE="0"),
            # DKR_HOME_VRAM_CHECK (gpu_home_check.inc): its marker spoiled, and VRAM really lost over the trip
            "broken (marker spoiled), New, 4x": dict(new, **narrow, DKR_AA="1", DKR_HOME_VRAM_CHECK="2"),
            "broken (marker spoiled), Old, 2x": dict(old, DKR_AA="2", DKR_HOME_VRAM_CHECK="2"),
            "broken (VRAM lost), New, 4x": dict(new, **narrow, DKR_AA="1", REPLAY_SCREENS_BREAK="3"),
            "broken (VRAM lost), Old, 2x": dict(old, DKR_AA="2", REPLAY_SCREENS_BREAK="3"),
            "broken (GPU jobs not waited for), Old, 2x": dict(old, DKR_AA="2", REPLAY_SCREENS_BREAK="2"),
            "broken (a swap on the way back), New, 800 pixels, 4x": dict(new, DKR_AA="1", REPLAY_SCREENS_BREAK="1"),
            "broken (a swap on the way back), Old, 2x": dict(old, DKR_AA="2", REPLAY_SCREENS_BREAK="1")}
    model = {"REPLAY_SCREENS": "1", "REPLAY_HOME_EVERY": "5"}
    res = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        jobs = {name: pool.submit(replay, head, rec, dict(env, **model)) for name, env in runs.items()}
        for name, j in jobs.items():
            try:
                res[name] = j.result()
            except RuntimeError as e:
                lines.append("- replay failed (%s):\n\n```\n%s\n```" % (name, e))
                return False, lines
    ok = True
    lines += ["| run | trips | pictures shown | shown unfinished | GPU jobs lost | wrong going out | wrong coming back | "
              "wrong memory bits | VRAM markers read, lost | first picture misreported | verdict |",
              "|---|---|---|---|---|---|---|---|---|---|---|"]
    for name, r in res.items():
        n = [int(r.get("screens_" + k, 0)) for k in ("homes", "new", "unfinished", "lost_jobs", "home_wrong", "back_wrong",
                                                    "mode_wrong")]
        read, lost, first = [int(r.get("check_" + k, 0)) for k in ("read", "lost", "first_wrong")]
        if "marker" in name or "VRAM lost" in name:
            good = read > 0 and lost == read
            verdict = "reported (as it must)" if good else "**NOT reported: the check is blind**"
        elif name.startswith("broken"):
            good = n[0] > 0 and n[4 if "PICTURE" in name else 3 if "jobs" in name else 5] > 0
            verdict = "reported (as it must)" if good else "**NOT reported: the check is blind**"
        else:
            # (No marker with a late renderer: the check says so)
            good = n[0] > 0 and n[1] > n[0] and not any(n[2:]) and lost == first == 0 and (read > 0) != ("late" in name)
            verdict = "right" if good else "**WRONG**"
        ok = ok and good
        lines.append("| %s | %s | %d, %d | %d | %s |" % (name, " | ".join(str(v) for v in n), read, lost, first,
                                                         verdict))
    lines.append("")
    return ok, lines


# DKR_INTERP60: the kits of the 60 fps mode on in the record, so their draws are in both pictures.
# In widescreen, as the console's races are: in 4:3 the walk's camera check passed what it refused there (run 128).
INTERP_RECORD_ENV = {
    "DKR_HOST_OLD3DS": "1", "DKR_WIDESCREEN": "2", "DKR_INTERP60": "1", "DKR_KART_CHUNK": "1",
    "DKR_HUD_BATCH": "1", "DKR_SPRITE_LANE": "1",
    "DKR_GPU_LEFTOVERS": "14", "DKR_TRACK_KEEP": "1", "DKR_BOX_QUICK": "1", "DKR_WATER_KIT": "1",
    "DKR_BOX_SCREEN": "3", "DKR_KART_WHEELS": "1", "DKR_KIT_FAST": "3", "DKR_KIT_IDS": "1", "DKR_KART_ANIM30": "3",
    "DKR_KART_SHADOW_ALT": "1", "DKR_SHADOW_STILL": "1", "DKR_OBJ_LISTS": "3", "DKR_FX_JOIN": "1",
    "DKR_TRACK_KIT": "3", "DKR_KIT_CORE1": "3"}
# replay.c's PairDraw: run, chain, prog, at, data, regs, then the matrix, the second one, the delta (4 rows of w z y x)
# and ipk.
PAIR = struct.Struct("<4I2Q48f4f")
INTERP_NEAR = 1e-5


def has_interp_rows(port_dir):
    with open(os.path.join(port_dir, "3ds", "gpu_interp.inc")) as f:
        return "DKR_INTERP60_ROWS" in f.read()


def record_interp(exe, rom, out_dir, every=RECORD_EVERY):
    scenario = {"name": "interp-tracks", "frames": 450 + 180 * 2,
                "env": {"DKR_WARP": "8,13", "DKR_WARP_SECONDS": "5"}}
    return record_one(exe, rom, scenario, out_dir, every, INTERP_RECORD_ENV)


def read_pairs(path, two):
    """The frames in a REPLAY_PAIRS file: (the in-between picture's draws or None, the real one's draws). two: how many
    frames the backend drew twice; the last one's second run may come after the record's end, and is then left out."""
    runs = []
    with open(path, "rb") as f:
        data = f.read()
    for d in PAIR.iter_unpack(data):
        if not runs or runs[-1][0][0] != d[0]:
            runs.append([])
        runs[-1].append(d)
    frames, i = [], 0
    while i < len(runs):
        if i + 1 < len(runs) and runs[i][0][1] != 2 and runs[i + 1][0][1] == 2:
            frames.append((runs[i], runs[i + 1]))
            i += 2
        else:
            frames.append((None, runs[i]))
            i += 1
    if sum(1 for mid, _ in frames if mid) < two and frames and frames[-1][0] is None:
        frames.pop()
    return frames


def rows_far(got, want):
    scale = max(abs(v) for v in want) + 1e-9
    return max(abs(a - b) for a, b in zip(got, want)) > INTERP_NEAR * scale


def moved_rows(delta, m):
    """delta times m, both as rows of w z y x."""
    return [sum(delta[r * 4 + 3 - k] * m[k * 4 + c] for k in range(4)) for r in range(4) for c in range(4)]


def interp_compare(off, rows, shader):
    """(draws in pairs, moved ones, real ones wrong, in-between ones wrong, what is wrong with the first few)"""
    draws = moved = real_wrong = mid_wrong = 0
    shown = []
    for n, ((_, o), (mid, real), (_, old)) in enumerate(zip(off, rows, shader)):
        if len(o) != len(real) or len(old) != len(real) or (mid is not None and len(mid) != len(real)):
            real_wrong += 1
            shown.append("frame %d: %d draws, %d with the mode off" % (n, len(real), len(o)))
            continue
        for i, r in enumerate(real):
            # (every word but the run, its number and where its vertices lie; the delta's rows aren't this program's)
            if o[i][2] != r[2] or o[i][4:38] != r[4:38]:
                real_wrong += 1
                shown.append("frame %d draw %d: the real picture's draw isn't the one of the mode off" % (n, i))
            if mid is None:
                continue
            m, delta = mid[i], old[i][38:54]
            draws += 1
            moved += m[6:22] != r[6:22]
            if (m[2] != r[2] or m[4:6] != r[4:6] or rows_far(m[6:22], moved_rows(delta, r[6:22])) or
                    (any(r[22:38]) and rows_far(m[22:38], moved_rows(delta, r[22:38])))):
                mid_wrong += 1
                shown.append("frame %d draw %d: the in-between picture's draw isn't the real one moved" % (n, i))
    return draws, moved, real_wrong, mid_wrong, shown[:MAX_SHOWN]


def check_interp(head, rec, out_dir):
    """The interp check (see the top). Returns (ok, report lines)."""
    os.makedirs(out_dir, exist_ok=True)
    lines = ["### Smoothed 60 (DKR_INTERP60, DKR_INTERP60_ROWS): both pictures of a frame, Old 3DS", ""]
    base = {"REPLAY_OLD3DS": "1", "REPLAY_SCREENS": "1", "DKR_KART_CHUNK": "1"}
    runs = {"off": {"DKR_INTERP60": "0"}, "rows": {"DKR_INTERP60": "1"},
            "old way": {"DKR_INTERP60": "1", "DKR_INTERP60_ROWS": "0"},
            "check": {"DKR_INTERP60": "1", "DKR_INTERP60_CHECK": "1"},
            "broken": {"DKR_INTERP60": "1", "DKR_INTERP60_CHECK": "4"}}
    res, pairs = {}, {}
    paths = {name: os.path.join(out_dir, "interp-%s.pairs" % name.replace(" ", "-")) for name in runs}
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        jobs = {name: pool.submit(replay, head, rec, dict(base, REPLAY_PAIRS=paths[name], **env))
                for name, env in runs.items()}
        for name, j in jobs.items():
            try:
                res[name] = j.result()
            except RuntimeError as e:
                lines.append("- replay failed (%s):\n\n```\n%s\n```" % (name, e))
                return False, lines
    for name in runs:
        if name != "check":
            pairs[name] = read_pairs(paths[name], int(res[name].get("in_two", 0)))
        os.remove(paths[name])
    if len({len(pairs[n]) for n in ("rows", "old way", "broken")}) != 1 or len(pairs["off"]) < len(pairs["rows"]):
        lines.append("**Other numbers of frames: %s.**" % ", ".join("%s %d" % (n, len(p)) for n, p in pairs.items()))
        return False, lines
    draws, moved, real_wrong, mid_wrong, shown = interp_compare(pairs["off"], pairs["rows"], pairs["old way"])
    _, _, breal, bmid, _ = interp_compare(pairs["off"], pairs["broken"], pairs["old way"])
    two, one = int(res["rows"].get("in_two", 0)), int(res["rows"].get("in_one", 0))
    hits, old_hits = int(res["rows"].get("kc_hits", 0)), int(res["off"].get("kc_hits", 0))
    checked, wrong = int(res["check"].get("in_checked", 0)), int(res["check"].get("in_wrong", 0))
    bchecked, bwrong = int(res["broken"].get("in_checked", 0)), int(res["broken"].get("in_wrong", 0))
    second = sum(1 for _, real in pairs["rows"] for d in real if any(d[22:38]))
    ok = (two > one * 10 and draws > 0 and moved > 0 and second > 0 and hits > 0 and real_wrong == 0 and
          mid_wrong == 0 and checked > 0 and wrong == 0 and bwrong > 0 and breal + bmid > 0)
    lines.append("%d frames as two pictures, %d as one; most matrix rows in a frame %d; karts copied %d (mode off %d)."
                 % (two, one, int(res["rows"].get("in_rows_max", 0)), hits, old_hits))
    lines.append("%d draws in both pictures, %d of them moved, %d by two matrices: %d real ones and %d in-between ones "
                 "wrong." % (draws, moved, second, real_wrong, mid_wrong))
    lines.append("The backend's check read %d frames back, %d wrong. One row a frame lost on purpose: it reported %d "
                 "of %d frames, the comparison %d draws." % (checked, wrong, bwrong, bchecked, breal + bmid))
    if shown:
        lines += ["```"] + shown + ["```"]
    if not ok:
        lines.append("**FAILED: too few frames or draws of a kind seen, something wrong, or a break not reported.**")
    return ok, lines


def has_home_picture(port_dir):
    with open(os.path.join(port_dir, "3ds", "gfx_c3d.c")) as f:
        return "DKR_HOME_PICTURE" in f.read()


def has_home_gas(port_dir):
    with open(os.path.join(port_dir, "3ds", "gfx_c3d.c")) as f:
        return "DKR_HOME_GAS" in f.read()


def has_home_safe(port_dir):
    with open(os.path.join(port_dir, "3ds", "gfx_c3d.c")) as f:
        return "plat_3ds_away_requested" in f.read()


def has_load_vram_batch(port_dir):
    with open(os.path.join(port_dir, "3ds", "gfx_c3d.c")) as f:
        return "DKR_LOAD_VRAM_BATCH" in f.read()


def has_tex_room(port_dir):
    with open(os.path.join(port_dir, "3ds", "gfx_c3d.c")) as f:
        return "gpu_tex_room.inc" in f.read()


def record_vram(exe, rom, out_dir, every=RECORD_EVERY):
    frame_regression.prepare_scenarios()
    scenario = [s for s in frame_regression.SCENARIOS if s["name"] == "levels"][0]
    return record_one(exe, rom, scenario, out_dir, every, VRAM_RECORD_ENV, "-vram")


WATER2_RECORD_ENV = {"GX_WATER2": "1"}


def check_water2(head, rec, out_dir):
    """G22b (DKR_GX_WATER2_RAW): the bench tracks with shader water, raw words against citro3d (2D and forced 3D), the
    backend's raw check, and the fix broken on purpose (K6). Returns (ok, lines)."""
    os.makedirs(out_dir, exist_ok=True)
    lines = ["### Shader water (GX_WATER2) under raw words (DKR_GX_WATER2_RAW): New 3DS, bench tracks", ""]
    n3ds = {"REPLAY_OLD3DS": "0"}
    # (Each eye drawn on its own: a stereo frame made once stays on citro3d unless DKR_RAW_ONCE.)
    stereo = dict(n3ds, DKR_STEREO3D="2", DKR_STEREO_ONCE="0", DKR_RAW_STEREO="1")
    runs = {"raw": n3ds, "citro3d": dict(n3ds, DKR_RAW_REGS="0"), "check": dict(n3ds, DKR_RAW_REGS_CHECK="1"),
            "broken": dict(n3ds, DKR_GX_WATER2_RAW="0"), "raw 3D": stereo,
            "citro3d 3D": dict(stereo, DKR_RAW_REGS="0")}
    paths = {name: os.path.join(out_dir, "water2-%s.state" % name.replace(" ", "-")) for name in runs}
    res = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        jobs = {name: pool.submit(replay, head, rec, env, None, paths[name]) for name, env in runs.items()}
        for name, j in jobs.items():
            try:
                res[name] = j.result()
            except RuntimeError as e:
                lines.append("- replay failed (%s):\n\n```\n%s\n```" % (name, e))
                return False, lines
    shown = []
    table = {}
    with open(os.path.join(out_dir, "water2-diff.txt"), "w") as diff:
        for label, a, b in (("raw", "citro3d", "raw"), ("raw 3D", "citro3d 3D", "raw 3D"),
                            ("broken", "citro3d", "broken")):
            draws, differing, sh = compare_states(paths[a], paths[b], "water " + label, diff, names=(a, b), raw=True)
            table[label] = (draws, differing)
            if label != "broken":
                shown += sh
    cdiffer, cchecked = int(res["check"].get("raw_differ", 0)), int(res["check"].get("raw_checked", 0))
    ok = (table["raw"][0] > 0 and table["raw"][1] == 0 and table["raw 3D"][0] > 0 and table["raw 3D"][1] == 0 and
          table["broken"][1] > 0 and cchecked > 0 and cdiffer == 0)
    lines.append("| comparison | draws | draws whose registers differ |")
    lines.append("|---|---|---|")
    lines.append("| raw words against citro3d | %d | %d |" % table["raw"])
    lines.append("| raw words against citro3d, forced 3D | %d | %d |" % table["raw 3D"])
    lines.append("| broken on purpose (DKR_GX_WATER2_RAW=0) against citro3d | %d | %d |" % table["broken"])
    lines.append("")
    lines.append("The backend's raw check: %d blocks compared, %d differ." % (cchecked, cdiffer))
    lines.append("")
    if table["broken"][1] == 0:
        lines.append("**Broken on purpose reported nothing: no shader water was drawn, or the comparison is blind.**")
    if table["raw"][1] or table["raw 3D"][1] or cdiffer or cchecked == 0:
        lines.append("**Shader water leaves other GPU registers under raw words than under citro3d.**")
        lines.append("")
        lines.append("```")
        lines += shown[:MAX_SHOWN]
        lines.append("```")
    if ok:
        lines.append("With shader water on, raw words leave the same registers as citro3d at every draw (2D and 3D), "
                     "and broken on purpose reported %d draws." % table["broken"][1])
    return ok, lines


def has_water2_raw(port_dir):
    with open(os.path.join(port_dir, "3ds", "gfx_c3d.c")) as f:
        return "DKR_GX_WATER2_RAW" in f.read()


def record_water2(exe, rom, out_dir, every=RECORD_EVERY):
    frame_regression.prepare_scenarios()
    scenario = [s for s in frame_regression.SCENARIOS if s["name"] == "bench-tracks"][0]
    return record_one(exe, rom, scenario, out_dir, every, WATER2_RECORD_ENV, "-water2")


def has_kart_chunk(port_dir):
    return os.path.exists(os.path.join(port_dir, "3ds", "gpu_kart_chunk.inc"))


def record_kart(exe, rom, out_dir, every=RECORD_EVERY, page=False):
    frame_regression.prepare_scenarios()
    scenario = [s for s in frame_regression.SCENARIOS if s["name"] == "bench-tracks"][0]
    return record_one(exe, rom, scenario, out_dir, every, KART_PAGE_RECORD_ENV if page else KART_RECORD_ENV,
                      "-kartpage" if page else "-kart")


def has_kart_page(port_dir):
    with open(os.path.join(port_dir, "src", "gfx", "gfx_rdp.c")) as f:
        return "DKR_KART_PAGE" in f.read()


def has_prog_switch(port_dir):
    with open(os.path.join(port_dir, "3ds", "gfx_c3d.c")) as f:
        return "DKR_PROG_SWITCH" in f.read()


def record_prog(exe, rom, out_dir, every=RECORD_EVERY):
    frame_regression.prepare_scenarios()
    scenario = [s for s in frame_regression.SCENARIOS if s["name"] == "levels"][0]
    return record_one(exe, rom, scenario, out_dir, every, PROG_RECORD_ENV, "-old3ds")


def record_plain(exe, rom, out_dir, every=RECORD_EVERY):
    frame_regression.prepare_scenarios()
    scenario = [s for s in frame_regression.SCENARIOS if s["name"] == "levels"][0]
    return record_one(exe, rom, scenario, out_dir, every)


def expected_change():
    text = os.environ.get("PR_BODY", "")
    try:
        text += subprocess.run(["git", "-C", PORT_DIR, "log", "-1", "--format=%B"], capture_output=True,
                               text=True).stdout
    except OSError:
        pass
    return "backend-change: expected" in text


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("deps")
    p.add_argument("--dir", required=True)
    p = sub.add_parser("build")
    p.add_argument("--deps", required=True)
    p.add_argument("--port", default=PORT_DIR)
    p.add_argument("--out", required=True)
    p = sub.add_parser("record")
    p.add_argument("--exe", required=True)
    p.add_argument("--rom", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--every", type=int, default=RECORD_EVERY)
    p = sub.add_parser("check")
    p.add_argument("--records", required=True)
    p.add_argument("--head", required=True)
    p.add_argument("--base")
    p.add_argument("--out", required=True)
    p.add_argument("--expected", action="store_true")
    p = sub.add_parser("prog")
    p.add_argument("--exe", required=True)
    p.add_argument("--rom", required=True)
    p.add_argument("--head", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--record", help="an Old 3DS levels record made before (else one is made)")
    p = sub.add_parser("kart")
    p.add_argument("--exe", required=True)
    p.add_argument("--rom", required=True)
    p.add_argument("--head", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--record", help="a kart record made before (else one is made)")
    p.add_argument("--every", type=int, default=RECORD_EVERY)
    p.add_argument("--page", action="store_true", help="P86: recorded with the kart page (DKR_KART_PAGE=2)")
    p = sub.add_parser("once")
    p.add_argument("--exe", required=True)
    p.add_argument("--rom", required=True)
    p.add_argument("--head", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--record", help="a kart record made before (else one is made)")
    p.add_argument("--every", type=int, default=RECORD_EVERY)
    p = sub.add_parser("switch")
    p.add_argument("--exe", required=True)
    p.add_argument("--rom", required=True)
    p.add_argument("--head", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--record", help="an Old 3DS levels record made before (else one is made)")
    p.add_argument("--plain", help="a plain levels record made before (else one is made)")
    p = sub.add_parser("home")
    p.add_argument("--exe", required=True)
    p.add_argument("--rom", required=True)
    p.add_argument("--head", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--record", help="a vram record made before (else one is made)")
    p.add_argument("--every", type=int, default=RECORD_EVERY)
    p = sub.add_parser("picture")
    p.add_argument("--head", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--record", required=True, help="the intro record (record's or ci's)")
    p = sub.add_parser("return")
    p.add_argument("--exe", required=True)
    p.add_argument("--rom", required=True)
    p.add_argument("--head", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--record", help="a kart record made before (else one is made)")
    p.add_argument("--every", type=int, default=RECORD_EVERY)
    p = sub.add_parser("vram")
    p.add_argument("--exe", required=True)
    p.add_argument("--rom", required=True)
    p.add_argument("--head", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--record", help="a vram record made before (else one is made)")
    p.add_argument("--every", type=int, default=RECORD_EVERY)
    p = sub.add_parser("room")
    p.add_argument("--exe", required=True)
    p.add_argument("--rom", required=True)
    p.add_argument("--head", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--record", help="a vram record made before (else one is made)")
    p.add_argument("--every", type=int, default=RECORD_EVERY)
    p = sub.add_parser("water")
    p.add_argument("--exe", required=True)
    p.add_argument("--rom", required=True)
    p.add_argument("--head", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--record", help="a shader water record made before (else one is made)")
    p.add_argument("--every", type=int, default=RECORD_EVERY)
    p = sub.add_parser("interp")
    p.add_argument("--exe", required=True)
    p.add_argument("--rom", required=True)
    p.add_argument("--head", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--record", help="an interp record made before (else one is made)")
    p.add_argument("--every", type=int, default=RECORD_EVERY)
    p = sub.add_parser("ci")
    p.add_argument("--deps", required=True)
    p.add_argument("--exe", required=True)
    p.add_argument("--rom", required=True)
    p.add_argument("--work", required=True)
    p.add_argument("--base-port")
    p.add_argument("--every", type=int, default=RECORD_EVERY)
    args = ap.parse_args()

    if args.cmd == "deps":
        fetch_deps(args.dir)
    elif args.cmd == "build":
        print(build(args.deps, args.port, args.out))
    elif args.cmd == "record":
        for r in record(args.exe, args.rom, args.out, args.every):
            print(r, os.path.getsize(r))
    elif args.cmd == "check":
        recs = sorted(os.path.join(args.records, n) for n in os.listdir(args.records) if n.endswith(".rec"))
        sys.exit(0 if check(recs, args.head, args.base, args.out, args.expected or expected_change()) else 1)
    elif args.cmd == "prog":
        rec = args.record or record_prog(args.exe, args.rom, os.path.join(args.out, "records"))
        ok, lines = check_prog(args.head, rec, args.out)
        print("\n".join(lines))
        sys.exit(0 if ok else 1)
    elif args.cmd == "kart":
        rec = args.record or record_kart(args.exe, args.rom, os.path.join(args.out, "records"), args.every, args.page)
        ok, lines = check_kart(args.head, rec, args.out, args.page)
        print("\n".join(lines))
        sys.exit(0 if ok else 1)
    elif args.cmd == "once":
        rec = args.record or record_kart(args.exe, args.rom, os.path.join(args.out, "records"), args.every)
        ok, lines = check_once(args.head, rec, args.out)
        print("\n".join(lines))
        sys.exit(0 if ok else 1)
    elif args.cmd == "switch":
        rec = args.record or record_prog(args.exe, args.rom, os.path.join(args.out, "records"))
        plain = args.plain or record_plain(args.exe, args.rom, os.path.join(args.out, "records"))
        ok, lines = check_switch(args.head, rec, plain, args.out)
        print("\n".join(lines))
        sys.exit(0 if ok else 1)
    elif args.cmd == "home":
        rec = args.record or record_vram(args.exe, args.rom, os.path.join(args.out, "records"), args.every)
        ok, lines = check_home(args.head, rec, args.out)
        print("\n".join(lines))
        sys.exit(0 if ok else 1)
    elif args.cmd == "picture":
        ok, lines = check_home_picture(args.head, args.record, args.out)
        print("\n".join(lines))
        sys.exit(0 if ok else 1)
    elif args.cmd == "return":
        rec = args.record or record_kart(args.exe, args.rom, os.path.join(args.out, "records"), args.every)
        ok, lines = check_home_return(args.head, rec, args.out)
        print("\n".join(lines))
        sys.exit(0 if ok else 1)
    elif args.cmd == "vram":
        rec = args.record or record_vram(args.exe, args.rom, os.path.join(args.out, "records"), args.every)
        ok, lines = check_vram(args.head, rec, args.out)
        print("\n".join(lines))
        sys.exit(0 if ok else 1)
    elif args.cmd == "room":
        rec = args.record or record_vram(args.exe, args.rom, os.path.join(args.out, "records"), args.every)
        ok, lines = check_room(args.head, rec, args.out)
        print("\n".join(lines))
        sys.exit(0 if ok else 1)
    elif args.cmd == "water":
        rec = args.record or record_water2(args.exe, args.rom, os.path.join(args.out, "records"), args.every)
        ok, lines = check_water2(args.head, rec, args.out)
        print("\n".join(lines))
        sys.exit(0 if ok else 1)
    elif args.cmd == "interp":
        rec = args.record or record_interp(args.exe, args.rom, os.path.join(args.out, "records"), args.every)
        ok, lines = check_interp(args.head, rec, args.out)
        print("\n".join(lines))
        sys.exit(0 if ok else 1)
    else:
        fetch_deps(args.deps)
        head = build(args.deps, PORT_DIR, os.path.join(args.work, "replay-head"))
        base = None
        if args.base_port:
            try:
                base = build(args.deps, args.base_port, os.path.join(args.work, "replay-base"))
            except subprocess.CalledProcessError:
                print("::warning::The previous commit's backend doesn't build in the replay; words not compared.")
        recs = record(args.exe, args.rom, os.path.join(args.work, "records"), args.every)
        out = os.path.join(args.work, "out")
        ok = check(recs, head, base, out, expected_change())
        intro = [r for r in recs if os.path.basename(r) == "intro.rec"]
        if has_home_picture(PORT_DIR) and intro:
            picture_ok, lines = check_home_picture(head, intro[0], out)
            text = "\n".join(lines) + "\n"
            with open(os.path.join(out, "report.md"), "a") as f:
                f.write("\n" + text)
            if os.environ.get("GITHUB_STEP_SUMMARY"):
                with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as f:
                    f.write("\n" + text)
            print(text)
            ok = ok and picture_ok
        if has_prog_switch(PORT_DIR):
            rec = record_prog(args.exe, args.rom, os.path.join(args.work, "records"), args.every)
            prog_ok, lines = check_prog(head, rec, out)
            text = "\n".join(lines) + "\n"
            with open(os.path.join(out, "report.md"), "a") as f:
                f.write("\n" + text)
            if os.environ.get("GITHUB_STEP_SUMMARY"):
                with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as f:
                    f.write("\n" + text)
            print(text)
            ok = ok and prog_ok
            if has_switch_lint(PORT_DIR):
                plain = [r for r in recs if os.path.basename(r) == "levels.rec"]
                switch_ok, lines = check_switch(head, rec, plain[0], out) if plain else (False, [
                    "### Program switch order", "", "**No plain levels record: the switch check did not run.**"])
                text = "\n".join(lines) + "\n"
                with open(os.path.join(out, "report.md"), "a") as f:
                    f.write("\n" + text)
                if os.environ.get("GITHUB_STEP_SUMMARY"):
                    with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as f:
                        f.write("\n" + text)
                print(text)
                ok = ok and switch_ok
        if has_kart_chunk(PORT_DIR):
            rec = record_kart(args.exe, args.rom, os.path.join(args.work, "records"), args.every)
            kart_ok, lines = check_kart(head, rec, out)
            text = "\n".join(lines) + "\n"
            with open(os.path.join(out, "report.md"), "a") as f:
                f.write("\n" + text)
            if os.environ.get("GITHUB_STEP_SUMMARY"):
                with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as f:
                    f.write("\n" + text)
            print(text)
            ok = ok and kart_ok
            if has_home_gas(PORT_DIR):
                return_ok, lines = check_home_return(head, rec, out)
                text = "\n".join(lines) + "\n"
                with open(os.path.join(out, "report.md"), "a") as f:
                    f.write("\n" + text)
                if os.environ.get("GITHUB_STEP_SUMMARY"):
                    with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as f:
                        f.write("\n" + text)
                print(text)
                ok = ok and return_ok
            if has_raw_once(PORT_DIR):
                once_ok, lines = check_once(head, rec, out)  # G5g: the same record in forced 3D
                text = "\n".join(lines) + "\n"
                with open(os.path.join(out, "report.md"), "a") as f:
                    f.write("\n" + text)
                if os.environ.get("GITHUB_STEP_SUMMARY"):
                    with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as f:
                        f.write("\n" + text)
                print(text)
                ok = ok and once_ok
        if has_kart_chunk(PORT_DIR) and has_kart_page(PORT_DIR):
            rec = record_kart(args.exe, args.rom, os.path.join(args.work, "records"), args.every, True)
            kart_ok, lines = check_kart(head, rec, out, True)
            text = "\n".join(lines) + "\n"
            with open(os.path.join(out, "report.md"), "a") as f:
                f.write("\n" + text)
            if os.environ.get("GITHUB_STEP_SUMMARY"):
                with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as f:
                    f.write("\n" + text)
            print(text)
            ok = ok and kart_ok
        if has_load_vram_batch(PORT_DIR):
            rec = record_vram(args.exe, args.rom, os.path.join(args.work, "records"), args.every)
            vram_ok, lines = check_vram(head, rec, out)
            if has_home_safe(PORT_DIR):
                home_ok, more = check_home(head, rec, out)
                lines += [""] + more
                vram_ok = vram_ok and home_ok
            if has_tex_room(PORT_DIR):
                room_ok, more = check_room(head, rec, out)
                lines += [""] + more
                vram_ok = vram_ok and room_ok
            text = "\n".join(lines) + "\n"
            with open(os.path.join(out, "report.md"), "a") as f:
                f.write("\n" + text)
            if os.environ.get("GITHUB_STEP_SUMMARY"):
                with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as f:
                    f.write("\n" + text)
            print(text)
            ok = ok and vram_ok
        if has_water2_raw(PORT_DIR):
            rec = record_water2(args.exe, args.rom, os.path.join(args.work, "records"), args.every)
            water_ok, lines = check_water2(head, rec, out)
            text = "\n".join(lines) + "\n"
            with open(os.path.join(out, "report.md"), "a") as f:
                f.write("\n" + text)
            if os.environ.get("GITHUB_STEP_SUMMARY"):
                with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as f:
                    f.write("\n" + text)
            print(text)
            ok = ok and water_ok
        if has_interp_rows(PORT_DIR):
            rec = record_interp(args.exe, args.rom, os.path.join(args.work, "records"), args.every)
            interp_ok, lines = check_interp(head, rec, out)
            text = "\n".join(lines) + "\n"
            with open(os.path.join(out, "report.md"), "a") as f:
                f.write("\n" + text)
            if os.environ.get("GITHUB_STEP_SUMMARY"):
                with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as f:
                    f.write("\n" + text)
            print(text)
            ok = ok and interp_ok
        # The replays' outputs are hundreds of MB; the report and the diffs stay.
        for name in os.listdir(out):
            if name.endswith(".words") or name.endswith(".state"):
                os.remove(os.path.join(out, name))
        sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
