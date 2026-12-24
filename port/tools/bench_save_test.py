#!/usr/bin/env python3
"""
DKR_AUTORUN_SAVE_GUARD: a test run must leave the player's saves as they were, in the file and in memory.

On the host build, with a complete save: Bench 31's last kind of stop, a hub entered with all the progress given
(review lead B1: it ended by putting that progress in save slot 1), and a Quick test race, which sets track records.
A second after each run ends the game saves its records and settings, as it might for a player who plays on
(DKR_AUTORUN_SAVE_GUARD_CHECK=1). dkr.eep must then still be the save it started with, byte for byte. Rule K6: with
DKR_AUTORUN_SAVE_GUARD=0 both must differ.

  bench_save_test.py --rom baserom.z64 --exe port/build/host/dkr --out DIR

Takes a few minutes, as the runs play in real time. Exit status 0 when it comes out as it should.
"""
import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import time

TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
SAVE = os.path.join(TOOLS_DIR, "testdata", "eeprom_complete.bin")
RUNS = {
    "hub": {"DKR_AUTORUN_SWITCH": "1", "DKR_AUTORUN_SWITCH_BATCH": "1", "DKR_AUTORUN_SWITCH_CONFIGS": "0",
            "DKR_AUTORUN_SWITCH_TRACKS": "0", "DKR_HOST_OLD3DS": "1"},
    "race": {"DKR_AUTORUN_QUICK": "1", "DKR_AUTORUN_QUICK_TRACKS": "8", "DKR_AUTORUN_QUICK_PASSES": "1"},
}
DONE = b"save guard check, saving now"
TIMEOUT_SECONDS = 600
EEPROM_BLOCK = 40  # A save slot's bytes, from the file's start


def play(exe, rom, out, env, until):
    full = dict(os.environ, DKR_DATA_DIR=out, **env)
    path = os.path.join(out, "log.txt")
    with open(path, "wb") as log:
        process = subprocess.Popen([os.path.abspath(exe)], env=full, stdout=log, stderr=subprocess.STDOUT)
        try:
            start = time.time()
            while time.time() - start < TIMEOUT_SECONDS and process.poll() is None:
                time.sleep(1)
                with open(path, "rb") as f:
                    if until in f.read():
                        time.sleep(4)  # The timed save, half a second after the last change
                        return True
            return False
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()


def one(exe, rom, out, env, guard):
    """Returns (the save before, the save after the run), or None if it didn't get there."""
    shutil.rmtree(out, ignore_errors=True)
    os.makedirs(out)
    os.symlink(os.path.abspath(rom), os.path.join(out, "baserom.z64"))
    shutil.copy(SAVE, os.path.join(out, "eeprom.bin"))
    eep = os.path.join(out, "dkr.eep")
    # The save to compare with: the old save file converted, and the records and settings saved once with no run.
    if not play(exe, rom, out, {"DKR_AUTORUN_SAVE_GUARD_CHECK": "2"}, until=DONE) or not os.path.exists(eep):
        return None
    before = open(eep, "rb").read()
    if not play(exe, rom, out, dict(env, DKR_AUTORUN_SAVE_GUARD=guard, DKR_AUTORUN_SAVE_GUARD_CHECK="1"), until=DONE):
        return None
    return before, open(eep, "rb").read()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--rom", required=True)
    parser.add_argument("--exe", required=True)
    parser.add_argument("--out", required=True)
    args = parser.parse_args()
    ok = True
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        jobs = {(name, guard): pool.submit(one, args.exe, args.rom, os.path.join(args.out, "%s-%s" % (name, guard)),
                                           env, guard) for name, env in RUNS.items() for guard in "10"}
    for (name, guard), job in jobs.items():
        saves = job.result()
        if saves is None:
            print("%s, guard %s: WRONG, the run did not end (see its log.txt)" % (name, guard))
            ok = False
            continue
        changed = [i for i, (a, b) in enumerate(zip(*saves)) if a != b]
        good = bool(changed) == (guard == "0")
        ok &= good
        print("%s, guard %s: %d of %d bytes of the save changed%s: %s" %
              (name, "on" if guard == "1" else "off (broken on purpose)", len(changed), len(saves[0]),
               ", save slot 1 among them" if changed and changed[0] < EEPROM_BLOCK else "", "ok" if good else "WRONG"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
