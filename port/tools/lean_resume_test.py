#!/usr/bin/env python3
"""A Lean full test that is cut off must still be lean when it resumes (DKR_AUTORUN_LEAN_RESUME, port_autorun.c).

  lean_resume_test.py --exe port/build/host/dkr --rom baserom.z64 [--break]

Starts a full test the way its button does (DKR_AUTORUN_REQUEST), kills the host build in race 1 as a freeze would,
starts it again with nothing asked for, and kills that in race 2. The resumed race, and the state file it writes, must
be lean as the first one was. The same with the usual full test, which must stay not lean. (#758: a resumed lean run
raced 144 races with the full profiler.)

Rule K6: --break resumes with DKR_AUTORUN_LEAN_RESUME=0 (the old way) and must report the lean run. It exits 0 when the
break was reported. Without it, exit 0 when every resume is right.
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile
import time

LIMIT_S = 240  # A launch that has not got to its race by then has failed


def state(folder):
    try:
        with open(os.path.join(folder, "autorun_state.txt")) as f:
            return dict(line.strip().split("=", 1) for line in f if "=" in line)
    except OSError:
        return {}


def race_and_kill(exe, folder, race, extra):
    """Runs until the state file and the log both say `race` (1-based) is under way, then kills it."""
    env = {k: v for k, v in os.environ.items() if not k.startswith("DKR_")}
    env.update({"DKR_DATA_DIR": folder, "DKR_AUTORUN_TRACKS": "8"}, **extra)  # (the tracks are part of the run's hash)
    path = os.path.join(folder, "log%d.txt" % race)
    with open(path, "wb") as out:
        game = subprocess.Popen([exe], cwd=folder, env=env, stdout=out, stderr=subprocess.STDOUT)
        try:
            end = time.time() + LIMIT_S
            while time.time() < end and game.poll() is None:
                time.sleep(0.2)
                with open(path, errors="replace") as f:
                    log = f.read()
                now = state(folder)
                # "SD writes" comes after the line that says whether the race is lean
                if (re.search(r"autorun: race %d/\d+:.*autorun: SD writes" % race, log, re.S) and
                        now.get("running") == str(race - 1) and "lean" in now):
                    return "autorun: race %d is lean" % race in log, now["lean"] == "1"
        finally:
            game.kill()
            game.wait()
    sys.exit("lean_resume_test: race %d never started (see %s)" % (race, path))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--exe", required=True)
    parser.add_argument("--rom", required=True)
    parser.add_argument("--break", dest="broken", action="store_true")
    args = parser.parse_args()
    exe = os.path.abspath(args.exe)
    wrong = 0
    for name, button, lean in (("lean full test", "11", True), ("full test", "1", False)):
        folder = tempfile.mkdtemp(prefix="lean_resume_")
        os.symlink(os.path.abspath(args.rom), os.path.join(folder, "baserom.z64"))
        first = race_and_kill(exe, folder, 1, {"DKR_AUTORUN_REQUEST": button})
        if first != (lean, lean):
            sys.exit("lean_resume_test: the %s did not start %s (race, state file: %s)" %
                     (name, "lean" if lean else "not lean", first))
        again = race_and_kill(exe, folder, 2, {"DKR_AUTORUN_LEAN_RESUME": "0"} if args.broken else {})
        ok = again == (lean, lean)
        wrong += not ok
        print("%s: race 1 lean %d, killed; resumed race 2 lean %d, state file lean %d: %s" %
              (name, first[0], again[0], again[1], "ok" if ok else "WRONG"))
    if args.broken:
        print("broken on purpose (DKR_AUTORUN_LEAN_RESUME=0): %d wrong, %s" %
              (wrong, "reported" if wrong == 1 else "NOT REPORTED AS EXPECTED"))
        return wrong != 1
    print("lean_resume_test: %d wrong" % wrong)
    return wrong != 0


if __name__ == "__main__":
    sys.exit(main())
