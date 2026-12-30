#!/usr/bin/env python3
"""The order the Old 3DS build lays the game core's functions out in (port/3ds/hot_order.ld, make HOT_ORDER=1).

  hot_order.py build  --work DIR --devkitarm DIR                 the game as ARM code for the PC (arm_host.mk)
  hot_order.py record --work DIR --qemu QEMU --plugin SO --rom R.z64   records the races on three tracks
  hot_order.py search --work DIR --nm-3ds FILE [--seconds 240]   searches the order and writes 3ds/hot_order.ld
  hot_order.py check  ELF [--nm NM]                              is the ELF laid out in 3ds/hot_order.ld's order?

README.md in this folder has the whole recipe. --nm-3ds: `nm -n -S` of a 3DS debug build, for its functions'
names and sizes.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
PORT = os.path.normpath(os.path.join(HERE, "..", ".."))
ORDER_FILE = os.path.join(PORT, "3ds", "hot_order.ld")
ARCH = "-march=armv6k+vfpv2 -mtune=mpcore -mfloat-abi=hard -marm -mtp=soft -fno-pie"
TRACKS = {"whale_bay": 8, "jungle_falls": 4, "everfrost_peak": 13}
BENCH_ROW = 2  # "everything together" in the 60 fps bench
FIRST_FRAME, FRAMES = 1200, 300
SEARCH_FIRST, SEARCH_FRAMES = 60, 8  # Of the recorded frames, those the search runs on (on all three tracks)
# A function only one of the two threads runs tells which recording is which.
THREADS = {"walk": "native_record", "game": "obj_update"}

# Where -ffunction-sections puts a function: as it is, and what GCC takes for rarely or often run.
SECTIONS = (".text.{0}", ".text.{0}.*", ".text.unlikely.{0}", ".text.unlikely.{0}.*", ".text.hot.{0}", ".text.hot.{0}.*")

# In the backend's own stretch (plat.h PLAT_HOT, one section), so the link can't place them one by one.
IN_BACKEND = ("prof_enabled", "tile_same")

HEADER = """/*
 * The game core's functions in the order that costs a 16 KB instruction cache the fewest misses in recorded races
 * (Whale Bay, Jungle Falls, EverFrost Peak). For ld's --section-ordering-file, make HOT_ORDER=1. Written by
 * port/tools/hot_order/hot_order.py: don't edit by hand. The first two lines keep the program's entry at its start.
 */
"""


def run(cmd, **kw):
    return subprocess.run(cmd, check=True, **kw)


def base(name):
    """native_find.constprop.0 -> native_find: GCC numbers its copies differently from build to build."""
    return name.split(".")[0]


def read_nm(text):
    """[(address, size, name)] of the functions in `nm -n -S` output."""
    out = []
    for line in text.splitlines():
        p = line.split()
        if len(p) == 4 and p[2] in "tT":
            out.append((int(p[0], 16), int(p[1], 16), p[3]))
    return out


def build(a):
    out = os.path.join(a.work, "build")
    ld_dir = os.path.join(a.work, "ld")
    os.makedirs(ld_dir, exist_ok=True)
    link = os.path.join(ld_dir, "ld")
    if not os.path.exists(link):
        os.symlink(shutil.which("arm-linux-gnueabihf-ld"), link)
    gcc = os.path.join(a.devkitarm, "bin", "arm-none-eabi-gcc")
    make = ["make", "-f", os.path.join(HERE, "arm_host.mk"), "TARGET=host", "BUILD_DIR=" + out, "ARCH=" + ARCH,
            "LD_DIR=" + ld_dir, "EXTRA_DEFINES=-DPORT_POOL_IN_BSS=1"]
    run(make + ["CC=" + gcc, "-j4", "game_objs"], cwd=PORT)
    run(make + ["CC=arm-linux-gnueabihf-gcc", "LTO=0", "-j4", "sys_objs"], cwd=PORT)
    run(make + ["CC=" + gcc, "link"], cwd=PORT)
    nm = run(["arm-linux-gnueabihf-nm", "-n", "-S", os.path.join(out, "dkr")], capture_output=True, text=True).stdout
    with open(os.path.join(a.work, "nm.txt"), "w") as f:
        f.write("\n".join(l for l in nm.splitlines() if len(l.split()) == 4 and l.split()[2] in "tT") + "\n")


def threads_of(directory, nm):
    """{"walk": trace file, "game": trace file} of one recording."""
    addr = {base(n): (at, size) for at, size, n in nm if base(n) in THREADS.values()}
    entry = {}
    with open(os.path.join(directory, "blocks.txt")) as f:
        for line in f:
            i, at, _, _ = line.split()
            for what, name in THREADS.items():
                if int(at, 16) == addr[name][0]:
                    entry[int(i)] = what
    found = {}
    for name in sorted(os.listdir(directory)):
        if re.fullmatch(r"t\d+\.bin", name):
            path = os.path.join(directory, name)
            with open(path, "rb") as f:
                ids = memoryview(f.read(40000000)).cast("I")
            for i in ids:
                if i in entry:
                    found.setdefault(entry[i], path)
                    break
    return found


def record(a):
    data = os.path.join(a.work, "data")
    os.makedirs(data, exist_ok=True)
    shutil.copyfile(a.rom, os.path.join(data, "baserom.z64"))
    with open(os.path.join(a.work, "nm.txt")) as f:
        nm = read_nm(f.read())
    start = [at for at, _, n in nm if base(n) == "render_scene"][0]
    jobs = []
    for track, level in TRACKS.items():
        out = os.path.join(a.work, track)
        shutil.rmtree(out, ignore_errors=True)
        os.makedirs(out)
        env = dict(os.environ, DKR_DATA_DIR=data, DKR_LOCKSTEP="1", DKR_HOST_BAND="2", DKR_HOST_OLD3DS="1",
                   DKR_NULL_RENDER="1", DKR_AUTORUN_SWITCH="2", DKR_AUTORUN_SWITCH_TRACKS=str(level),
                   DKR_AUTORUN_SWITCH_CONFIGS=str(BENCH_ROW), DKR_AUTORUN_RESTART="1",
                   DKR_FRAMES=str(FIRST_FRAME + FRAMES + 1100))
        jobs.append((out, subprocess.Popen(
            [a.qemu, "-L", "/usr/arm-linux-gnueabihf", "-cpu", "max", "-plugin",
             "{},start={:x},skip={},count={},dir={}".format(a.plugin, start, FIRST_FRAME, FRAMES, out),
             os.path.join(a.work, "build", "dkr")], env=env, stdout=open(os.path.join(out, "log.txt"), "w"),
            stderr=subprocess.STDOUT)))
    lists = {"walk": [], "game": []}
    for out, job in jobs:
        if job.wait() != 0:
            sys.exit("the race in {} failed, see its log.txt".format(out))
        for what, path in threads_of(out, nm).items():
            lists[what].append(path)
    for what, paths in lists.items():
        if len(paths) != len(TRACKS):
            sys.exit("no {} thread in one of the recordings".format(what))
        for name, first, count in ((what + ".txt", SEARCH_FIRST, SEARCH_FRAMES), (what + "_all.txt", 0, FRAMES)):
            with open(os.path.join(a.work, name), "w") as f:
                for p in paths:
                    f.write("{} {} {} {} {}\n".format(os.path.join(os.path.dirname(p), "blocks.txt"), p, FRAMES, first,
                                                      count))


def search(a):
    tool = os.path.join(a.work, "icache")
    nm = os.path.join(a.work, "nm.txt")
    run(["gcc", "-O3", "-march=native", "-o", tool, os.path.join(HERE, "icache.c"), "-lm"])
    with open(nm) as f, open(a.nm_3ds) as g:
        ours, theirs = read_nm(f.read()), {}
        for _, size, name in read_nm(g.read()):
            theirs.setdefault(base(name), []).append(size)
    sizes = os.path.join(a.work, "sizes.txt")
    with open(sizes, "w") as f:
        for _, size, name in ours:
            # Not the PC's own system parts, nor GCC's helpers (__divsi3...), whose sections the link can't place
            if base(name) in theirs and base(name) not in IN_BACKEND and not name.startswith("__"):
                f.write("{} {}\n".format(min(theirs[base(name)], key=lambda s: abs(s - size)), name))
    fixed = "-"
    # The walk first, then the game's own code behind it (what both run is placed for the walk).
    for what in ("walk", "game"):
        races = os.path.join(a.work, what + ".txt")
        jobs = []
        for seed in range(1, 4):
            out = os.path.join(a.work, "{}_{}.txt".format(what, seed))
            jobs.append((out, subprocess.Popen([tool, "order", nm, races, str(a.seconds), str(seed), out, fixed, sizes],
                                               stdout=subprocess.PIPE, text=True)))
        best = None
        for out, job in jobs:
            text = job.communicate()[0]
            if job.returncode != 0:
                sys.exit("icache order failed")
            print(out + ":\n" + text, end="")
            misses = float(re.search(r"ordered: (\d+)", text).group(1))
            if best is None or misses < best[0]:
                best = (misses, out)
        fixed = best[1]
    names = []
    with open(fixed) as f:
        for line in f:
            name = base(line.split()[1])
            if name not in names:
                names.append(name)
    with open(ORDER_FILE, "w") as f:
        f.write(HEADER + ".text : {\n\tKEEP( *(.crt0) )\n\tKEEP( *(.init) )\n")
        f.write("".join("\t. = ALIGN(32); *({})\n".format(" ".join(p.format(n) for p in SECTIONS)) for n in names) + "}\n")
    print("{}: {} functions".format(ORDER_FILE, len(names)))


def compare(nm):
    """(order, gone, wrong, start, end): 3ds/hot_order.ld's names, those the ELF's functions (read_nm) lack, those that
    lie elsewhere, and the ordered stretch. The names must lie in the file's order, in one piece from the first on."""
    with open(ORDER_FILE) as f:
        order = re.findall(r"^\t\. = ALIGN\(32\); \*\(\.text\.(\S+) ", f.read(), re.M)
    rank = {n: i for i, n in enumerate(order)}
    here = {base(name) for _, _, name in nm}
    first = next((n for n in order if n in here), None)
    placed, last, start, end = set(), -1, None, 0
    for at, size, name in nm:
        r = rank.get(base(name))
        if start is None:
            if first is None or base(name) != first:
                continue
            start = at
        elif r is None or r < last:
            break  # Past the ordered stretch, or out of order: what comes later counts as misplaced
        last = r
        placed.add(base(name))
        end = at + size
    return order, [n for n in order if n not in here], [n for n in order if n in here and n not in placed], start or 0, end


def fits(order, gone, wrong):
    """Too many misplaced (one in twenty) and the link didn't follow the file. A missing function only closes the gap: a
    player's build lacks the debug tools' (21 of 342), but one in ten gone means the order is stale: search again."""
    return len(order) > 0 and len(wrong) * 20 <= len(order) and len(gone) * 10 <= len(order)


def follows(nm):
    """Is an ELF with these functions laid out by the order file? (hot_size.py)"""
    if not os.path.exists(ORDER_FILE):
        return False
    order, gone, wrong, _, _ = compare(nm)
    return fits(order, gone, wrong)


def check(a):
    nm = read_nm(run([a.nm, "-n", "-S", a.elf], capture_output=True, text=True).stdout)
    order, gone, wrong, start, end = compare(nm)
    print("hot order: {} of {} functions in order, 0x{:x}..0x{:x} ({:,} bytes)".format(
        len(order) - len(gone) - len(wrong), len(order), start, end, end - start))
    if gone:
        print("not in this ELF (inlined, renamed or removed): " + ", ".join(gone))
    if wrong:
        print("not where the order puts them: " + ", ".join(wrong), file=sys.stderr)
    if fits(order, gone, wrong):
        return 0
    print("the order does not fit this ELF: of {} functions {} are gone, {} misplaced".format(
        len(order), len(gone), len(wrong)), file=sys.stderr)
    return 1


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="verb", required=True)
    for verb in ("build", "record", "search"):
        s = sub.add_parser(verb)
        s.add_argument("--work", required=True, type=os.path.abspath)
        if verb == "build":
            s.add_argument("--devkitarm", default="/opt/devkitpro/devkitARM")
        elif verb == "record":
            s.add_argument("--qemu", required=True)
            s.add_argument("--plugin", required=True, type=os.path.abspath)
            s.add_argument("--rom", required=True)
        else:
            s.add_argument("--seconds", type=int, default=240)
            s.add_argument("--nm-3ds", required=True)
    s = sub.add_parser("check")
    s.add_argument("elf")
    s.add_argument("--nm", default="arm-none-eabi-nm")
    a = p.parse_args()
    return {"build": build, "record": record, "search": search, "check": check}[a.verb](a)


if __name__ == "__main__":
    sys.exit(main())
