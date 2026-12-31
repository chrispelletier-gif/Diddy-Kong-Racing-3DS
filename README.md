<h1 align="center">Diddy Kong Racing for Nintendo 3DS</h1>

<p align="center">
An unofficial, native port of the N64 game to every 3DS, 2DS and New 3DS.<br>
<b>Version 0.4.1 alpha: The Christmas Miracle</b>
</p>

<p align="center">
<b><a href="../../releases/latest">Download</a></b> &nbsp;·&nbsp;
<a href="#installing">Install</a> &nbsp;·&nbsp;
<a href="#the-new-bottom-screen">Bottom screen</a> &nbsp;·&nbsp;
<a href="#playing">Controls and settings</a> &nbsp;·&nbsp;
<a href="#questions">Questions</a> &nbsp;·&nbsp;
<a href="#known-issues">Known issues</a>
</p>

<p align="center">
<a href="https://youtu.be/5Mor2frnlQw"><img src="doc/images/trailer.jpg" width="800" alt="Trailer for version 0.4: a moonlit Frosty Village with the Diddy Kong Racing logo"></a><br>
<a href="https://youtu.be/5Mor2frnlQw">Watch the 0.4 trailer</a> (YouTube, 1 min 33 s)
</p>

This isn't an emulator. The game's own code, from the community decompilation, runs on the 3DS and is drawn by the 3DS
GPU.

- **60 fps on New 3DS, 30 fps on the original 3DS**, with every racer in full detail at any distance.
- **A new bottom screen** for every part of the game, in eight looks.
- **Widescreen**, and **stereo 3D** that follows the 3D slider.
- **D-Pad and tilt steering**, button remapping, a calmer camera, and English or French.
- **Saves that work both ways** with N64 emulators.

**No game files are included.** You need your own copy of the game: the port reads everything (models, textures,
music, text) from your ROM when it starts.

This is an alpha. Not every part of Adventure mode has been played through yet, so please
[report what you find](#reporting-a-problem).

## The new bottom screen

Version 0.4 redraws every page of the touch screen from scratch. In a race it shows the standings with the gap to each
racer, your lap and times, your item and your bananas. In the Adventure hubs it shows the map and what you've won.

<table align="center">
<tr>
<td align="center" width="50%"><img src="doc/images/race-frosty-village.webp" width="380" alt="Both screens in a race: Frosty Village on top, the standings, lap times, item and bananas below"></td>
<td align="center" width="50%"><img src="doc/images/hub-timbers-island.webp" width="380" alt="Both screens on Timber's Island: the hub on top, its map and what you have won in each world below"></td>
</tr>
<tr>
<td align="center">Frosty Village, in the Classic look</td>
<td align="center">Timber's Island, in the Sunset look</td>
</tr>
</table>

### Eight looks

Each look has its own lettering, numbers and colours. These are all the same moment of the same race. Dock and Jungle
swap the full standings for a track map. Pick one in **Settings > HUD > Bottom screen look**.

<table align="center">
<tr>
<td align="center" width="50%"><img src="doc/images/look-classic.png" width="380" alt="The race page in the Classic look"><br><b>Classic</b></td>
<td align="center" width="50%"><img src="doc/images/look-glass.png" width="380" alt="The race page in the Glass look"><br><b>Glass</b></td>
</tr>
<tr>
<td align="center" width="50%"><img src="doc/images/look-broadcast.png" width="380" alt="The race page in the Broadcast look"><br><b>Broadcast</b></td>
<td align="center" width="50%"><img src="doc/images/look-dock.png" width="380" alt="The race page in the Dock look"><br><b>Dock</b></td>
</tr>
<tr>
<td align="center" width="50%"><img src="doc/images/look-carbon.png" width="380" alt="The race page in the Carbon look"><br><b>Carbon</b></td>
<td align="center" width="50%"><img src="doc/images/look-jungle.png" width="380" alt="The race page in the Jungle look"><br><b>Jungle</b></td>
</tr>
<tr>
<td align="center" width="50%"><img src="doc/images/look-sunset.png" width="380" alt="The race page in the Sunset look"><br><b>Sunset</b></td>
<td align="center" width="50%"><img src="doc/images/look-daylight.png" width="380" alt="The race page in the Daylight look"><br><b>Daylight</b></td>
</tr>
</table>

### A page for every mode

Time Trial, boss races, Taj's challenges and the battle arenas each have their own layout, and so do the menus.

<table align="center">
<tr>
<td align="center" width="50%"><img src="doc/images/mode-silver-coins.png" width="380" alt="Silver coin race page: standings, times, bananas and coins found"><br>Silver coin race</td>
<td align="center" width="50%"><img src="doc/images/mode-battle.png" width="380" alt="Battle page: lives, health and the arena map"><br>Battle arena</td>
</tr>
<tr>
<td align="center" width="50%"><img src="doc/images/mode-egg-collector.png" width="380" alt="Egg collector page: eggs taken home and the arena map"><br>Egg collector</td>
<td align="center" width="50%"><img src="doc/images/mode-track-select.png" width="380" alt="Track select page: the map, records and your best run"><br>Track select</td>
</tr>
<tr>
<td align="center" width="50%"><img src="doc/images/mode-save-file.png" width="380" alt="Save file page: balloons and trophies by world"><br>Save file</td>
<td align="center" width="50%"><img src="doc/images/mode-settings.png" width="380" alt="Settings page for the buttons and the circle pad"><br>Settings</td>
</tr>
</table>

These six pages are filled with example times and progress.

## On the top screen

<table align="center">
<tr>
<td align="center" width="50%"><img src="doc/images/track-ancient-lake.jpg" width="380" alt="Ancient Lake"><br>Ancient Lake</td>
<td align="center" width="50%"><img src="doc/images/track-whale-bay.jpg" width="380" alt="Whale Bay"><br>Whale Bay</td>
</tr>
<tr>
<td align="center" width="50%"><img src="doc/images/track-everfrost-peak.jpg" width="380" alt="EverFrost Peak"><br>EverFrost Peak</td>
<td align="center" width="50%"><img src="doc/images/track-spaceport-alpha.jpg" width="380" alt="Spaceport Alpha"><br>Spaceport Alpha</td>
</tr>
<tr>
<td align="center" width="50%"><img src="doc/images/track-windmill-plains.jpg" width="380" alt="Windmill Plains"><br>Windmill Plains</td>
<td align="center" width="50%"><img src="doc/images/track-tricky.jpg" width="380" alt="Tricky, the first boss"><br>Tricky, the first boss</td>
</tr>
</table>

*All pictures on this page come from the port's own code running on a PC. The top screen is drawn sharper than a 3DS
shows it. The bottom screen is the 3DS's own 320x240 pixels.*

## What you can play

| Feature | In 0.4 |
| --- | --- |
| **Tracks** | All of them, by car, hovercraft or plane where the track allows it. |
| **Time Trial** | With your own ghost and T.T.'s to race against. Ghosts are kept on a virtual Controller Pak. |
| **Adventure** | The hubs, silver coins, bosses, Taj's challenges and battle arenas are all in. It hasn't been played through to the end yet: see [Known issues](#known-issues). |
| **Languages** | English and French, as in the US version. |
| **Multiplayer** | Not yet. The game is one player only for now. |
| **Other ROMs** | Not yet. US 1.0 only for now. |

## How it runs

Averages from hands-free test races on every track, on late 0.4 test builds:

| Console | Settings | Average |
| --- | --- | --- |
| New 3DS, New 3DS XL, New 2DS XL | 60 fps, 4x anti-aliasing, 2D | 59.8 fps |
| Original 3DS, 3DS XL, 2DS | 30 fps, 2x anti-aliasing, 2D | 29.9 fps |

The original 3DS also runs at 30 fps in stereo 3D on every track, with anti-aliasing off in 3D.

## What you need

- **A Nintendo 3DS family console** with homebrew (the Homebrew Launcher, or custom firmware for the .cia). One
  download works on every model, and the game picks its own settings for the console:
  - **New 3DS, New 3DS XL, New 2DS XL:** 30 or 60 fps.
  - **Original 3DS, 3DS XL, 2DS:** 30 fps. These have a slower processor, so there is no 60 fps setting.
- **A Diddy Kong Racing ROM, US version 1.0** (SHA1 `0cb115d8716dbbc2922fda38e533b9fe63bb9670`). `.z64`, `.n64` and
  `.v64` files all work. Other versions (US 1.1, PAL, Japan) will be supported in a later release; the game tells you
  if your ROM is a different version.
- **For sound:** the DSP firmware dump at `sdmc:/3ds/dspfirm.cdc`, the same file other homebrew uses (made with
  [DSP1](https://github.com/zoogie/DSP1)). Without it the game runs silently.

## Installing

1. Download `dkr.3dsx` or `dkr.cia` from the [latest release](../../releases/latest).
2. Put your ROM on the SD card as `sdmc:/3ds/dkr/baserom.z64`. (Any name works if it's in `sdmc:/3ds/dkr/`,
   `sdmc:/3ds/` or the root of the SD card.)
3. Either:
   - copy `dkr.3dsx` to `sdmc:/3ds/` and start it from the Homebrew Launcher, or
   - install `dkr.cia` with FBI (or another installer) and start it from the HOME menu.

With FBI you can also download it straight to the console. Choose Remote Install > Scan QR Code and scan this:

<p align="center">
<img src="doc/images/qr-latest-cia.png" width="392" alt="QR code for the newest release's dkr.cia">
</p>

Or choose Remote Install > Download from URL and enter:

```
https://github.com/chrispelletier-gif/Diddy-Kong-Racing-3DS/releases/latest/download/dkr.cia
```

Both always get the newest release. You still need your ROM on the SD card (step 2).

The first start takes a little longer while the game checks the 3DS GPU once.

### Updating from an older version

Install the new version over the old one. Your ROM and saves stay where they are, but back up your saves first
(**Settings > Saves**).

### Optional: boss and Taj portraits

The bottom-screen race HUD shows a portrait for every racer. The ROM only has portraits of the ten playable characters,
and the port doesn't ship any others, so the bosses and Taj get a box with their initial unless you add portraits
yourself: six 40x40 PNG files in `sdmc:/3ds/dkr/portraits/` named `tricky.png`, `bluey.png`, `bubbler.png`,
`smokey.png`, `wizpig.png` and `taj.png`. Any other size or format is skipped.

## Playing

| 3DS | Does |
| --- | --- |
| Circle Pad | Steer |
| A | Accelerate |
| B | Brake / reverse |
| L | Use item (N64 Z) |
| R or ZR | Hop / drift |
| ZL | Look behind |
| X | Camera view (N64 C-Up) |
| Y | Nothing (N64 C-Left, unused by the game) |
| C-Stick (New 3DS) | Up: camera view, down: track arrows, right: HUD toggle |
| D‑Pad | Steers when D‑Pad steering is on (otherwise unused) |
| SELECT | Nothing (N64 L, unused by the game) |
| START | Pause |

Buttons can be remapped, and the circle pad's deadzone, sensitivity and response curve changed, in **Settings > Pad**.
**D-Pad steering** (Smooth or Sharp) and **tilt steering** are there too, both off at first. With D-Pad steering on,
the D-Pad steers in a race.

### First start and settings

The first time you play, the game asks for your language and a play style, which sets the picture, screen, camera and
race HUD for you. To see it again, use **Settings > Start > First-run setup**.

**Settings** is the button at the bottom of the touch screen, and the same settings are also in the game's own Options
menu (INTRO LOGOS, and VIDEO, SCREEN, CAMERA and CONTROL OPTIONS) and the pause menu, in English or French as the game
is set. What you can change:
- **Picture:** anti-aliasing (4x, 2x or off), frame rate (30 or a steady 20, and 60 on a New 3DS), mipmaps, colour
  boost. A New 3DS also has three unfinished options marked WIP: Sharpness, Sun shadows and Shader water. They are
  only on the bottom screen's Picture page.
- **Screen:** widescreen (Wide, Balanced, Zoomed or off), the sharper 800-pixel mode (while 3D is off), stereo 3D
  (follows the 3D slider, with depth and convergence settings; no anti-aliasing in 3D), HUD at the screen edges or in
  the 4:3 area, and **Dim screens** (the bottom screen or both at their lowest brightness, or the bottom light off in
  races).
- **HUD:** the race HUD on the bottom screen (standings, map, item, lap times), on both screens, or the N64's HUD on top; and
  the [eight looks](#eight-looks) for the bottom screen.
- **Camera:** Modern (calmer, the default) or the original N64 camera, and whether the camera stops in front of walls.
- **Sound:** smooth resampling.
- **Start:** the intro logos shown, or skipped straight to the title screen (A, B or START also skips them), and
  the first-run setup.
- **Saves:** back up and restore your save (below).

### Saves

Your saves are in `sdmc:/3ds/dkr/`: `dkr.eep` is the game's save and `dkr.mpk` the Controller Pak with your ghosts,
and your settings are in `settings.txt` and `controls.txt` next to them. The save files are the same as an N64
emulator's (ares, Project64, mupen64plus; US version), so you can bring a save over or take yours to an emulator by
copying and renaming the file. **Settings > Saves** backs up your save and ghosts to a dated folder in
`sdmc:/3ds/dkr/backup/` and restores one; to restore an emulator's save, put its `.eep` (and `.mpk`, if any) in a
folder of its own there and pick it. A restore keeps a copy of the save it replaces and closes the game, which loads
the restored save next time. Saves from earlier builds (`eeprom.bin`, `controllerpak.bin`) are converted the first
time a newer build starts.

## Questions

**Where do I get the ROM?** From your own cartridge. We can't provide one or help you find one, so please don't ask for
or attach one in an issue.

**The game says it can't find my ROM.** Check that it's in `sdmc:/3ds/dkr/` and ends in `.z64`, `.n64` or `.v64`. A
zipped ROM won't work.

**Why is there no sound?** The DSP firmware dump is missing. See [What you need](#what-you-need).

**Should I use the .cia or the .3dsx?** They're the same game. The `.cia` puts an icon on the HOME menu. The `.3dsx`
starts from the Homebrew Launcher.

**Does it run in an emulator?** The [developer guide](port/README.md#testing-in-azahar) has steps for Azahar, but
releases are tested on real consoles.

## Known issues

- Adventure mode has been played on a New 3DS as far as Dino Domain and Sherbet Island fully cleared and Snowflake
  Mountain 6 of 8. Later realms and the original 3DS haven't been played end to end.
- Original 3DS: a race takes about a second and a half to load.
- One player only, and US 1.0 ROM only.

## Reporting a problem

If the game crashes it writes `sdmc:/3ds/dkr/crash.txt` and its log to `log.txt`; once you start the game again
they become `last_crash.txt` and `last_log.txt`. Please [open an issue](../../issues/new) saying what you were doing,
which console you have and which release you downloaded, and attach those two files (from `sdmc:/3ds/dkr/`).

The most useful reports right now are from the later Adventure worlds, and from Adventure on an original 3DS or 2DS.

## Versions so far

| Version | Date | What it brought |
| --- | --- | --- |
| [**0.4.1**](../../releases/tag/v0.4.1-alpha) | Dec&nbsp;31,&nbsp;2026 | Bug fixes, and a new HOME Menu icon and jingle |
| [**0.4**](../../releases/tag/v0.4.0-alpha) | Dec&nbsp;25,&nbsp;2026 | The new bottom screen, D‑Pad steering, and full-detail racers at 30 fps on the original 3DS |
| [**0.3**](../../releases/tag/v0.3.0-alpha) | Nov&nbsp;13,&nbsp;2026 | A native renderer, and a locked 30 fps on the original 3DS |
| [**0.2**](../../releases/tag/v0.2.0-alpha) | Nov&nbsp;2,&nbsp;2026 | A steady 60 fps on New 3DS, and the first version playable on the original 3DS |
| [**0.1**](../../releases/tag/v0.1.0-alpha) | Oct&nbsp;28,&nbsp;2026 | The first public build, for New 3DS |

## Building it yourself

See [port/README.md](port/README.md): it covers the build, the debug build's tools, how the port works and how it is
tested. The N64 decompilation this is built on is described in [doc/decompilation.md](doc/decompilation.md).

## Credits and legal

- The Diddy Kong Racing decompilation project and its contributors, whose work this port is built on.
- [devkitPro](https://devkitpro.org/), libctru and citro3d, and the other libraries listed in [NOTICE.md](NOTICE.md).
- **Blue_Crisis** on Reddit, for discovering the 60 fps turning problems.
- **radicalten** and the GBATemp community, for their support.

Much of the 3DS port's code was written with AI assistance ([Claude Code](https://claude.com/claude-code)).

This project is not affiliated with or endorsed by Nintendo or Rare. Diddy Kong Racing and its characters are
trademarks of their respective owners. No game files are distributed here, and you need your own legally obtained copy
of the game. The screenshots show artwork that belongs to its owners. The 3DS port is under the MIT License and the
decompilation under CC0 (see [LICENSE.md](LICENSE.md)); the libraries in the built game have their own licences, listed
in [NOTICE.md](NOTICE.md).
