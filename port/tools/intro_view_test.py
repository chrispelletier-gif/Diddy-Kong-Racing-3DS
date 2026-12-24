#!/usr/bin/env python3
"""The title intro must be drawn from where its cameras are (DKR_CAM_HIDE_WALLS, src/tracks.c).

  intro_view_test.py --exe port/build/host/dkr --rom baserom.z64 [--break]

Plays the whole intro at 30 and 60 fps with DKR_CAM_PATH_CHECK, which reports every frame whose view moved more than a
unit differently from its camera's path. (Builds 13 to 21 stepped the view past walls, and the racers jumped.) None may
be reported, and the two walls of Banjo's shot must be hidden once and drawn again once.

Rule K6: --break runs with DKR_CAM_HIDE_WALLS=0 (the old step) and must report jumps. It exits 0 when it did.
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile

RUNS = (("30 fps", {"DKR_FRAMES": "2450"}, 2000), ("60 fps", {"DKR_60FPS": "1", "DKR_FRAMES": "4700"}, 4000))


def start(exe, rom, extra):
    folder = tempfile.mkdtemp(prefix="intro_view_")
    os.symlink(os.path.abspath(rom), os.path.join(folder, "baserom.z64"))
    env = {k: v for k, v in os.environ.items() if not k.startswith("DKR_")}
    env.update({"DKR_DATA_DIR": folder, "DKR_LOCKSTEP": "1", "DKR_WIDESCREEN": "2", "DKR_CAM_PATH_CHECK": "1"}, **extra)
    out = open(os.path.join(folder, "out.txt"), "wb")
    return subprocess.Popen([exe], cwd=folder, env=env, stdout=out, stderr=subprocess.STDOUT), out.name


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--exe", required=True)
    parser.add_argument("--rom", required=True)
    parser.add_argument("--break", dest="broken", action="store_true")
    args = parser.parse_args()
    exe = os.path.abspath(args.exe)
    games = [(name, least, start(exe, args.rom, dict(extra, **({"DKR_CAM_HIDE_WALLS": "0"} if args.broken else {}))))
             for name, extra, least in RUNS]
    wrong = 0
    for name, least, (game, path) in games:
        status = game.wait(timeout=900)
        with open(path, errors="replace") as f:
            log = f.read()
        jumps = len(re.findall(r"cam path check: JUMP", log))
        views = max([int(n) for n in re.findall(r"cam path check: (\d+) views", log)] + [0])
        hidden = len(re.findall(r"intro walls: hidden", log))
        again = len(re.findall(r"intro walls: drawn again", log))
        if status != 0 or views < least:
            sys.exit("intro_view_test: %s: the intro did not play (exit %d, %d views checked)" % (name, status, views))
        ok = jumps == 0 and hidden == 1 and again == 1
        wrong += not ok
        print("%s: at least %d views, %d jumps, walls hidden %d and drawn again %d times: %s" %
              (name, views, jumps, hidden, again, "ok" if ok else "WRONG"))
        if args.broken and jumps == 0:
            sys.exit("broken on purpose (DKR_CAM_HIDE_WALLS=0): NO JUMP REPORTED")
    if args.broken:
        print("broken on purpose (DKR_CAM_HIDE_WALLS=0): reported")
        return 0
    print("intro_view_test: %d wrong" % wrong)
    return wrong != 0


if __name__ == "__main__":
    sys.exit(main())
