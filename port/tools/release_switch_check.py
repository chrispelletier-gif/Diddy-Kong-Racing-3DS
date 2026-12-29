#!/usr/bin/env python3
"""
Player's build check: a RELEASE=1 build must draw with the same defaults as the debug build every bench ran.

Why: a player's build (make RELEASE=1, -DPORT_RELEASE) leaves the debug tools out, by #ifndef PORT_RELEASE blocks
and by swapping port_autorun.c, port_profile.c and port_recorder.c for src/release/debug_stubs.c. Twice a default
went out with them unnoticed (found 2026-12-10 on b0bfa08): the renderer's kc_read_switches() call sat inside an
#ifndef PORT_RELEASE, so the Old 3DS's kart chunks (DKR_KART_CHUNK) were never on in a player's build, and the stub of
port_native_track() returned 0, so its track was drawn the old way. No bench or CI step ran a player's build.

What it does, on the PC, for a New 3DS and an Old 3DS (DKR_HOST_OLD3DS / REPLAY_OLD3DS):
  game side      the host build, debug and RELEASE=1, runs the same short races (DKR_WARP) and records what it hands
                 the backend (DKR_BACKEND_RECORD). Both records go through one backend replay: the frames, draws,
                 command words must be the same, the GPU job, raw word and kart chunk counts within 1%. (Not
                 byte for byte: a few hundred bytes of vertex data differ between the two builds.)
  renderer side  the debug record through the backend replay built as a debug build and as a player's build
                 (BACKEND_EXTRA=-DPORT_RELEASE=1): every draw's command words must be the same.
  switches       every switch each of the four programs reads (DKR_SWITCH_LIST / REPLAY_SWITCH_LIST): a switch only
                 the debug build reads must be a self-check (*_CHECK) or in DEBUG_ONLY below with its reason, and a
                 switch both read must have the same default and value.

  release_switch_check.py --rom baserom.z64 --deps DEPS --work DIR [--port PORT_DIR] [--jobs N]

DEPS is backend_replay.py's (backend_replay.py deps --dir DEPS). Builds PORT_DIR's host build twice (build/host and
build/host-release) and the replay twice (under DIR). Writes DIR/report.md; exit 1 when a check fails.

Rule K6 (2026-12-10): run on a tree with the kc_read_switches() call back inside the #ifndef it reported the renderer
side (Old 3DS words differ) and "DKR_KART_CHUNK read by the debug build only"; with the stub returning 0 again it
reported the game side (Old 3DS draws and words differ). See the commit message for the numbers.
"""
import argparse
import os
import subprocess
import sys

TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))

# Switches a player's build is meant not to read, and why. Anything else read by the debug build only fails.
DEBUG_ONLY = {
    # Game side (port_profile.c is not in a player's build; debug_stubs.c stands in)
    "DKR_NATIVE_MESH": "switch bench cost row, default 0; the stub returns 0",
    "DKR_SKIP_GAME_KINDS": "switch bench cost rows, default 0; the stub returns 0",
    "DKR_SHADOW_COUNT": "profiler count, default 0; the stub returns 0",
    "DKR_LATE_PARTS": "profiler timing, default 0; the stub returns 0",
    "DKR_PMU_SECTIONS": "profiler count (cache misses by section, P93), default 0; port_profile.c only",
    "DKR_PROF_SHARED_CORE": "profiler display only",
    "DKR_PROF_CORE_PAGE": "profiler display only",
    "DKR_PROF_CORES": "profiler: per-core timing",
    "DKR_WALK_BY8": "profiler timing (P87, the walk by frame of 8), default 0; the profiler is not in a player's build",
    "DKR_KIT_CHECK_LATE": "part of the DKR_KART_KIT_CHECK self-check (karts the game shades during the compare are left out); off with the check",
    "DKR_SHADOWS_FIRST": "the stub returns the switch's default (plat_old_3ds()); the game side compare covers it",
    # Renderer side
    "DKR_FLASH_WATCH": "debug diagnostic",
    "DKR_FRAME_HISTORY": "bug report frame history",
    "DKR_HISTORY_CORE": "bug report frame history",
    "DKR_PROF_LEAN": "profiler",
}
# Switches whose default is meant to differ: name -> reason.
DEFAULT_DIFFERS = {
    "DKR_TTBEST_CHECK": "a self-check, on by default in debug builds only",
}
SCENARIO = {"DKR_WARP": "8,20", "DKR_WARP_SECONDS": "6", "DKR_FRAMES": "1300", "DKR_LOCKSTEP": "1",
            "DKR_SPLIT_RENDER": "0", "DKR_BACKEND_RECORD_EVERY": "3"}
CONSOLES = [("New 3DS", "new", {}, "0"), ("Old 3DS", "old", {"DKR_HOST_OLD3DS": "1"}, "1")]
STAT_KEYS = ["frames", "draws", "words", "jobs", "raw_draws", "raw_hits", "kc_hits", "kc_kept", "kc_live", "kc_declined"]
# The two host builds' records are not the same byte for byte (a few hundred bytes of vertex data), which moves a
# kart chunk or raw block hit or two (and a texture copy job from run to run): these counts may differ by 1%, the
# rest must be equal.
LOOSE_KEYS = {"jobs", "raw_draws", "raw_hits", "kc_hits", "kc_kept", "kc_live", "kc_declined"}


def stat_differs(key, a, b):
    if key not in LOOSE_KEYS or not (a.isdigit() and b.isdigit()):
        return a != b
    return abs(int(a) - int(b)) > max(4, int(a) // 100)


def run(cmd, **kw):
    print("+ " + " ".join(cmd), flush=True)
    subprocess.run(cmd, check=True, **kw)


def read_list(path):
    """name -> set of (fallback, value)"""
    out = {}
    if os.path.exists(path):
        with open(path) as f:
            for line in f:
                p = line.split()
                if len(p) == 3:
                    out.setdefault(p[0], set()).add((p[1], p[2]))
    return out


def compare_lists(label, debug, release, lines):
    bad = 0
    for name in sorted(set(debug) - set(release)):
        if name.endswith("_CHECK") or name in DEBUG_ONLY:
            continue
        lines.append("- **FAIL** %s: `%s` is read by the debug build only (default/value %s). A player's build "
                     "never reads it: move the read out of the debug-only code, or add it to DEBUG_ONLY with the "
                     "reason." % (label, name, ", ".join("%s/%s" % fv for fv in sorted(debug[name]))))
        bad += 1
    for name in sorted(set(debug) & set(release)):
        if debug[name] != release[name] and name not in DEFAULT_DIFFERS:
            lines.append("- **FAIL** %s: `%s` default/value differs: debug %s, player's build %s" % (
                label, name, ", ".join("%s/%s" % fv for fv in sorted(debug[name])),
                ", ".join("%s/%s" % fv for fv in sorted(release[name]))))
            bad += 1
    only_debug = len(set(debug) - set(release))
    lines.append("- %s: %d switches read by the debug build, %d by the player's build, %d by the debug build only "
                 "(self-checks and listed debug tools)%s" % (label, len(debug), len(release), only_debug,
                                                            "" if not bad else ", **%d not accounted for**" % bad))
    return bad


def replay_stats(exe, rec, old, words=None, switch_list=None):
    env = dict(os.environ, REPLAY_QUIET="1", REPLAY_OLD3DS=old)
    if switch_list:
        if os.path.exists(switch_list):
            os.remove(switch_list)
        env["REPLAY_SWITCH_LIST"] = switch_list
    cmd = [exe, rec] + (["--words", words] if words else [])
    r = subprocess.run(cmd, env=env, capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit("%s %s: exit %d\n%s" % (exe, rec, r.returncode, r.stderr[-2000:]))
    f = r.stdout.split()
    stats = {f[i]: f[i + 1] for i in range(0, len(f) - 1, 2)}
    return {k: stats.get(k, "?") for k in STAT_KEYS}


def first_word_difference(a_path, b_path):
    with open(a_path) as a, open(b_path) as b:
        n = 0
        while True:
            la, lb = a.readline(), b.readline()
            n += 1
            if la != lb:
                if not la and not lb:
                    return None
                head = (la or lb).split(":")[0]
                return "line %d (frame and draw %s)" % (n, head)
            if not la:
                return None


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--rom", required=True)
    ap.add_argument("--deps", required=True, help="backend_replay.py's deps directory")
    ap.add_argument("--work", required=True)
    ap.add_argument("--port", default=os.path.dirname(TOOLS_DIR), help="the port directory to check (default: this one)")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 2)
    args = ap.parse_args()
    port = os.path.abspath(args.port)
    work = os.path.abspath(args.work)
    os.makedirs(work, exist_ok=True)
    harness = os.path.join(port, "host", "c3d_replay")

    run(["make", "-s", "-C", port, "TARGET=host", "-j%d" % args.jobs], stdout=subprocess.DEVNULL)
    run(["make", "-s", "-C", port, "TARGET=host", "RELEASE=1", "-j%d" % args.jobs], stdout=subprocess.DEVNULL)
    exes = {"debug": os.path.join(port, "build", "host", "dkr"), "release": os.path.join(port, "build", "host-release", "dkr")}
    replays = {}
    for kind, extra in (("debug", []), ("release", ["BACKEND_EXTRA=-DPORT_RELEASE=1"])):
        out = os.path.join(work, "replay-" + kind)
        run(["make", "-s", "-C", harness, "-j%d" % args.jobs, "DEPS=" + os.path.abspath(args.deps), "PORT=" + port,
             "OUT=" + out] + extra, stdout=subprocess.DEVNULL)
        replays[kind] = os.path.join(out, "c3d_replay")

    data = os.path.join(work, "data")
    os.makedirs(data, exist_ok=True)
    link = os.path.join(data, "baserom.z64")
    if not os.path.lexists(link):
        os.symlink(os.path.abspath(args.rom), link)

    # The four host runs at once
    procs = []
    for _, tag, console_env, _ in CONSOLES:
        for kind, exe in exes.items():
            rec = os.path.join(work, "%s-%s.rec" % (tag, kind))
            lst = os.path.join(work, "%s-%s-game-switches.txt" % (tag, kind))
            for p in (rec, lst):
                if os.path.exists(p):
                    os.remove(p)
            env = dict(os.environ, **SCENARIO, **console_env)
            env.update({"DKR_DATA_DIR": data, "DKR_BACKEND_RECORD": rec, "DKR_SWITCH_LIST": lst})
            log = open(os.path.join(work, "%s-%s.log" % (tag, kind)), "w")
            procs.append((tag, kind, subprocess.Popen([exe], env=env, stdout=log, stderr=subprocess.STDOUT), log))
    for tag, kind, p, log in procs:
        rc = p.wait()
        log.close()
        if rc != 0:
            raise SystemExit("the %s host build (%s) exited with %d: %s/%s-%s.log" % (kind, tag, rc, work, tag, kind))

    lines = ["## Player's build check (RELEASE=1 against the debug build)", ""]
    failures = 0
    for name, tag, _, old in CONSOLES:
        rec_d = os.path.join(work, "%s-debug.rec" % tag)
        rec_r = os.path.join(work, "%s-release.rec" % tag)
        words_d = os.path.join(work, "%s-backend-debug-words.txt" % tag)
        words_r = os.path.join(work, "%s-backend-release-words.txt" % tag)
        list_d = os.path.join(work, "%s-debug-backend-switches.txt" % tag)
        list_r = os.path.join(work, "%s-release-backend-switches.txt" % tag)
        lines.append("### %s" % name)
        # Game side: both records through the debug backend
        a = replay_stats(replays["debug"], rec_d, old, words=words_d, switch_list=list_d)
        b = replay_stats(replays["debug"], rec_r, old)
        diff = [k for k in STAT_KEYS if stat_differs(k, a[k], b[k])]
        if diff:
            failures += 1
            lines.append("- **FAIL** game side: the player's build hands the backend something else: " + "; ".join(
                "%s %s (debug) vs %s" % (k, a[k], b[k]) for k in diff))
        else:
            lines.append("- game side: the same %s frames, %s draws, %s command words, %s kart chunk hits from both "
                         "builds' records" % (a["frames"], a["draws"], a["words"], a["kc_hits"]))
        # Renderer side: the debug record through both backends
        c = replay_stats(replays["release"], rec_d, old, words=words_r, switch_list=list_r)
        where = first_word_difference(words_d, words_r)
        if where is not None:
            failures += 1
            lines.append("- **FAIL** renderer side: the player's build's backend writes other command words, first at "
                         "%s; %s" % (where, "; ".join("%s %s (debug) vs %s" % (k, a[k], c[k])
                                                       for k in STAT_KEYS if a[k] != c[k]) or "same counts"))
        else:
            lines.append("- renderer side: every draw's command words the same from both backends (%s draws)" % a["draws"])
        for p in (words_d, words_r):
            os.remove(p)  # ~50 MB each
        failures += compare_lists("game side switches",
                                  read_list(os.path.join(work, "%s-debug-game-switches.txt" % tag)),
                                  read_list(os.path.join(work, "%s-release-game-switches.txt" % tag)), lines)
        failures += compare_lists("renderer side switches", read_list(list_d), read_list(list_r), lines)
        lines.append("")
    lines.append("**%s**" % ("PASSED" if failures == 0 else "FAILED: %d" % failures))
    report = "\n".join(lines) + "\n"
    with open(os.path.join(work, "report.md"), "w") as f:
        f.write(report)
    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        with open(summary, "a") as f:
            f.write(report)
    print(report)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
