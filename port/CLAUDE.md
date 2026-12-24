# 3DS port

`port/README.md` is the full developer guide. This file holds what every change needs.

## Stack
- C (gnu99) for the ARM11 MPCore, built with devkitARM, libctru and citro3d. PICA200 vertex and geometry shaders
  live in `3ds/*.v.pica` and `3ds/*.g.pica`, assembled by picasso. Sound goes to the DSP through ndsp.
- Host build: a headless 32-bit Linux build (`gcc -m32`) with a software rasteriser, used for every automatic test.
- Tools are Python 3 and small C test programs in `port/tools/`.
- Two consoles with different limits. The Old 3DS (268 MHz, 2 cores usable) is limited by the game core (core 0).
  The New 3DS (804 MHz) is limited by GPU fill.

## Architecture
| Path | What it does |
|---|---|
| `src/os/` | The libultra replacement: threads, PI/SI/VI/AI, the RCP. N64 threads are real threads. |
| `src/gfx/gfx_rdp.c` | F3DDKR display-list interpreter, and the "walk" that turns the game's output into draw records (core 0). |
| `3ds/gfx_c3d.c` | citro3d backend. Turns draw records into GPU register words (core 1 on the Old 3DS, core 2 on the New 3DS). |
| `host/gfx_soft.c` | Software renderer for the host build. `host/c3d_replay/` runs `gfx_c3d.c` on the PC. |
| `src/audio/` | CPU mixer (`audio_rsp.c`) and DSP voices (`voices.c`). |
| `src/game/` | Port game support: test runs and switch bench (`port_autorun.c`), profiler, recorder, race HUD, French text (`port_text.c`). |
| `src/plat/` | Settings, controls, bottom screen, options, `plat_switch()` (`plat.h`). |
| `3ds/menu_3ds.c` | Bottom-screen menu, including the Test run page. |
| `src/release/` | Stubs for `RELEASE=1`, which strips the debug tools. |

The frame runs game logic, then list build, then walk on core 0. The walk feeds a ring to the backend on the other
core, and the GPU draws one frame behind. Measured costs are in the optimization guide (see the end of this file).

## Set-up (once per container)
```sh
cp <US 1.0 ROM> baseroms/baserom.us.v77.z64        # sha1 0cb115d8716dbbc2922fda38e533b9fe63bb9670
make -C tools dkr_assets_tool
./tools/dkr_assets_tool extract -dkrv us.v77
./tools/dkr_assets_tool build -o build/assets.bin -dkrv us.v77   # this step writes include/asset_enums.h
sudo apt-get install -y gcc-multilib python3-pil qemu-user
```
In a cloud project thread the ROM is in the project files; project memory says where.

## Build
```sh
make -C port TARGET=host -j"$(nproc)"                        # port/build/host/dkr (about 25 s)
make -C port TARGET=host DEBUG=asan BUILD_DIR=build/asan     # AddressSanitizer

# 3DS: devkitPro's package server is blocked in cloud containers, so use the image CI pins (Port.yml).
sudo dockerd > /tmp/dockerd.log 2>&1 &
IMG=devkitpro/devkitarm@sha256:116afba8df8453961de2936ffab20dd441edf4d682856c1ec8b0e53d7ed0bbf5
docker run --rm -v "$PWD":/w -w /w $IMG make -C port TARGET=3ds -j8              # port/build/3ds/dkr.3dsx (about 2 min)
docker run --rm -v "$PWD":/w -w /w $IMG make -C port TARGET=3ds RELEASE=1 -j8    # player build, debug tools stripped
```
Inside the image, the tools are in `/opt/devkitpro/devkitARM/bin` and `/opt/devkitpro/tools/bin` (picasso).

## Test on the PC before you commit
Run the checks your change touches. Each of these was run as written on 2026-12-03.
```sh
# Frame regression: pixel compare of host builds. --only intro takes about 1 min; all scenarios about 5 min.
python3 port/tools/frame_regression.py --rom R.z64 --head port/build/host/dkr --base OLD/port/build/host/dkr \
    --out /tmp/fr --max-images 0 [--only intro] [--head-env DKR_X=1]

# Backend replay: gfx_c3d.c and the real citro3d on the PC, against the previous commit (about 4 min).
# Changed command words fail it unless the commit message says "backend-change: expected".
git worktree add /tmp/base HEAD~1   # then build the host version there too
python3 port/tools/backend_replay.py ci --deps /tmp/replay-deps --exe port/build/host/dkr --rom R.z64 \
    --work /tmp/replay --base-port /tmp/base/port

# Hot code size (Old 3DS I-cache budgets). Run it inside the devkitARM image after a 3DS build. It fails at more than
# 1 KB over budget. Use --update only when the growth is meant, and say so in the commit.
python3 port/tools/hot_size.py port/build/3ds/dkr.elf --nm /opt/devkitpro/devkitARM/bin/arm-none-eabi-nm \
    --objdump /opt/devkitpro/devkitARM/bin/arm-none-eabi-objdump

# Host self-checks and standalone tests: copy the exact lines from the "host" job in .github/workflows/Port.yml, e.g.
DKR_PROF_TERM_CHECK=1 port/build/host/dkr
gcc -Wall -Werror -std=gnu99 -Iport/src -o /tmp/t port/tools/frame_parts_test.c && /tmp/t

# ARM assembly: compile in the image with the flags in Port.yml "Fused VFP vertex loop", then run it on the host:
qemu-arm -cpu arm11mpcore /tmp/vertex_asm_test

# Player's build (RELEASE=1) against the debug build: same draws, command words and switch defaults (about 2 min).
# Run it when you touch #ifndef PORT_RELEASE blocks, src/release/debug_stubs.c, or a default read in port_profile.c.
python3 port/tools/release_switch_check.py --rom R.z64 --deps /tmp/replay-deps --work /tmp/release-check

# Shaders: picasso in the image (SHADER_SRC from 3ds/rules.mk), then on the host:
python3 port/tools/pica_sim.py check /tmp/shader-check.shbin

# Bottom screen pictures: DKR_BOTTOM_PREVIEW=dir (every view) or DKR_BOTTOM_RACE=dir (race HUD).
```
Use `DKR_LOCKSTEP=1` for repeatable host runs. `DKR_DATA_DIR` points at the folder with `baserom.z64`.

## Rules for every change
1. **Every fix or optimization sits behind its own switch.** Use `plat_switch("DKR_NAME", default)`, keep the old
   path, and leave it off until a hardware bench says otherwise. Old 3DS and New 3DS defaults are separate decisions.
2. **Self-checks, broken on purpose (rule K6).** Every cache or shortcut gets a `DKR_NAME_CHECK` that recomputes the
   slow way and counts differences. Break every new check or host test once on purpose (drop one invalidation or one
   comparison) and confirm it reports the break. The commit says what was broken and what it reported.
3. **Tests the owner runs are buttons** in the Test run page (`3ds/menu_3ds.c` + `src/game/port_autorun.c`),
   ready to press on an installed build. Never ask the owner to edit `env.txt` or type a switch. `env.txt` is for
   developers only.
4. **Switch bench upkeep.** Add bench rows for new switches, and remove rows whose winner is now the default.
   Bug-check rows end after 1 lap. No menu setting may change what a bench measures, so a new setting that affects
   drawing gets a `BENCH_*` override. New Old 3DS rows go into a bench batch, with risky shader rows isolated and last.
5. **New menu rows.** Debug and performance rows go into the hidden lists in `3ds/menu_3ds.c` and into
   `is_debug_switch` in `src/plat/settings.c`. Rows in the game's own menus need a French line in
   `src/game/port_text.c`.
6. **Old 3DS and New 3DS changes are separate commits.** One console's default never rides along with the other's change.
7. **Fix things natively in game code**, not with renderer workarounds. Mark gains "(est.)" until a bench confirms them.
8. **Watch `.bss` in combined builds.** The Old 3DS heap is small, and host-only buffers must not be built into the 3DS.
9. **Never enable or test multiplayer.** Test runs and CI are one player.

## Git and CI: one CI run per build
- Code and test on the PC. Commit locally on your own branch. **Do not push and do not open a PR.**
- When the work is ready, say the commit is ready. One combine session puts all waiting work on one branch, pushes
  once, and that single CI run makes the unified test build and the one PR. No CI re-runs, no watcher loops, no
  per-task pushes.
- A push to any `claude/` branch publishes a 3DS build. `.github/newest-pin` decides what Updates > newest serves.

## UI work
Follow the owner's UI checklist (in the project instructions) and the `3ds-bottom-screen-ui` skill. "Centred" and
"evenly spaced" mean identical pixel counts on each side. Measure every gap in pixels, and show zoomed before/after
crops of each screen.

## Where the history is
In cloud project threads, `/mnt/project-files/proposals/` holds the roadmap (`3ds-roadmap.md`), the optimization
guide (`3ds-architecture-optimization-guide.md`), the research protocol with the list of ideas already tried, and a
results file for each bench (`3ds-switch-bench-*.md`). Read them before you propose an optimization, so you don't
redo one that already lost. `port/docs/bench-history.md` is the in-repo summary.
