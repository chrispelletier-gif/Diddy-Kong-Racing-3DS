# Diddy Kong Racing decomp + native 3DS port

## What this repo is
- `src/`, `libultra/`, `include/` and `tools/` hold the N64 decompilation. It must keep building a
  byte-matching ROM. The Verify Build and Verify Non Matching workflows check that on master.
- `port/` holds the native Nintendo 3DS port. It compiles the same game C for the 3DS (ARM11 + PICA200 GPU).
  Almost all work happens here. **Read `port/CLAUDE.md` before changing anything under `port/`.**

## Game code boundary
- Change `src/` and `libultra/` only inside `#ifdef TARGET_PORT` (port behaviour) or `#ifdef AVOID_UB` (original
  bugs that corrupt memory once the layout changes). The matching N64 build must not change.
- Don't reformat files you didn't write. The decomp and the port aren't uniformly clang-formatted. Format only the
  lines you change, using `.clang-format`, and never run `format.sh` over whole folders.

## Never
- Commit a ROM, anything extracted from one (assets, frames, textures, audio, portraits) or game screenshots.
  The repository is public. The only exception, approved by the owner: screenshots of the port running that
  `README.md` shows, in `doc/images/`.
- Push, open a pull request, create a tag or publish a release. The exception is the combine session for a build
  (see "Git and CI" in `port/CLAUDE.md`).
- Edit `.github/newest-pin` without the owner's go. It decides which build the in-game updater serves.
- Touch the submodules (`tools/asm-processor`, `tools/asm-differ`, `tools/m2c`, `tools/Flips`), `baseroms/`,
  `ver/`, or generated files (`include/asset_enums.h`, `build/`, `port/build/`, `port/pgo/pgo_counts.bin`).
- Skip, disable or loosen a test or check to get a green run.

## Ask the owner first
- Any change under `.github/workflows/`. Actions minutes are limited and the owner manages CI.
- Toolchain or dependency changes: the devkitARM image digest, the libctru, citro3d or picasso versions (the
  backend replay pins them to match), compiler flags, LTO or `-O` levels, new libraries, new Python packages.
- Patching, forking or vendoring citro3d or libctru.
- The save files' layout (`dkr.eep`, `dkr.mpk`) or the meaning of existing keys in `settings.txt` or
  `controls.txt`. Players' files must keep loading.
- Removing an old code path that sits behind a switch, or changing a per-console default.
