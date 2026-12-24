#!/usr/bin/env python3
"""
DKR_NMAT_RETRY: a texture that finds no memory while a material is captured must come back once there is memory.

Plays the start of a Whale Bay race on the host build, as an Old 3DS (whose textures go by material), in lockstep:
once as it is, once with every texture decode of 30 frames at the race's load failing (DKR_NMAT_RETRY_CHECK=565), and
once like that with the fix off (DKR_NMAT_RETRY=0). While the decodes fail the picture must differ, or nothing was
tested. Soon after, the fixed run's frames must be the untouched run's (up to MAX_PIXELS pixels, off by a shade). Rule
K6: with the fix off the next STILL_WRONG dumped frames must be wrong (it lasts until something else has the
materials captured again: frame 740 on build 22's tree, past frame 980 on older ones).

  decode_fail_test.py --rom baserom.z64 --exe port/build/host/dkr --out DIR

Exit status 0 when it comes out as it should.
"""
import argparse
import concurrent.futures
import os
import sys

from PIL import Image, ImageChops

import frame_regression

SCENARIO = {"name": "decode-fail", "frames": 1000, "every": 20, "env": {"DKR_WARP": "8", "DKR_WARP_SECONDS": "30"}}
FAIL_FROM, FAIL_FRAMES = 565, 30  # The race is loaded at frame 568; 30 is gfx_rdp.c's DECODE_FAIL_FRAMES
FAILING = 580  # A dumped frame inside those
MAX_PIXELS = 4
STILL_WRONG = 6  # Dumped frames, 120 frames of the race
RUNS = {"untouched": {}, "fixed": {"DKR_NMAT_RETRY_CHECK": str(FAIL_FROM)},
        "broken": {"DKR_NMAT_RETRY_CHECK": str(FAIL_FROM), "DKR_NMAT_RETRY": "0"}}


def differing(out, name, frame):
    """The frame's pixels that differ from the untouched run's, and by how much at most."""
    a, b = (Image.open(os.path.join(out, run, "frames", "frame_%05d.png" % frame)).convert("RGB")
            for run in ("untouched", name))
    diff = ImageChops.difference(a, b)
    r, g, b = diff.split()
    most = ImageChops.lighter(ImageChops.lighter(r, g), b)
    return a.width * a.height - most.histogram()[0], most.getextrema()[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--rom", required=True)
    parser.add_argument("--exe", required=True)
    parser.add_argument("--out", required=True)
    args = parser.parse_args()
    os.makedirs(args.out, exist_ok=True)
    with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
        jobs = {name: pool.submit(frame_regression.run, args.exe, args.rom, SCENARIO, os.path.join(args.out, name),
                                  dict(env, DKR_HOST_OLD3DS="1")) for name, env in RUNS.items()}
        for name, job in jobs.items():
            ok, message, _ = job.result()
            if not ok:
                print("%s run: %s" % (name, message))
                return 1
    after = range(FAIL_FROM + FAIL_FRAMES + 5, SCENARIO["frames"], SCENARIO["every"])
    failing = differing(args.out, "fixed", FAILING)[0]
    fixed = [differing(args.out, "fixed", f) for f in after]
    broken = [differing(args.out, "broken", f)[0] for f in after][:STILL_WRONG]
    print("while decodes fail (frame %d): %d pixels differ" % (FAILING, failing))
    print("after them, %d frames: at most %d pixels differ, by at most %d of 255" %
          (len(fixed), max(f[0] for f in fixed), max(f[1] for f in fixed)))
    print("with the fix off: %d to %d pixels differ in each of the first %d" % (min(broken), max(broken), len(broken)))
    ok = failing > 1000 and all(f[0] <= MAX_PIXELS for f in fixed)
    reported = min(broken) > 1000
    print("OK" if ok and reported else "WRONG: the break was not reported" if ok else "WRONG")
    return 0 if ok and reported else 1


if __name__ == "__main__":
    sys.exit(main())
