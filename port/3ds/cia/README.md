# Icon, banner and .cia settings

- `../icon.png` (48x48): the HOME menu / Homebrew Launcher icon, used for both `dkr.3dsx` (SMDH) and `dkr.cia`.
  Red DKR lettering on a blue-to-green blend, in the colours of the 3D banner's logo textures.
- `banner.cgfx`: the 3D HOME menu banner (the vector logo as a solid that rocks side to side; made by
  `../../tools/banner3d/`, see its README). The build stops if it fails `check_banner_cgfx.py`.
  `make cia BANNER3D=0` uses the flat `banner.png` instead.
- `banner.png` (256x128) and `banner.wav` (2.9 s, 16-bit stereo 44.1 kHz like other working homebrew banners; a 32 kHz mono 2.9 s file played as repeated beeps on hardware): the HOME menu banner and its sound, made into `dkr.bnr` by
  bannertool.
- `dkr.rsf`: makerom settings (title ID 000400000D4B5200, SD card access, New 3DS 804 MHz + 124 MB mode).

Build with `make -C port TARGET=3ds cia` (needs `makerom` and `bannertool` on the PATH, or `MAKEROM=` / `BANNERTOOL=`);
CI builds `dkr.cia` next to `dkr.3dsx`.

The art is original: red and yellow lettering set in the open-licence Lilita One font (SIL OFL) on a plain gradient,
and a calypso jingle synthesized from scratch, kept above ~450 Hz so the 3DS speakers carry it. No Nintendo or Rare artwork, logos or audio are used.
