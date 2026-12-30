# The order of the game core's functions (roadmap P93)

An Old 3DS core has a 16 KB instruction cache and nothing behind it. On Whale Bay with every 60 fps cut on, waiting for
code costs the game core about 1.5 M cycles a frame (5.6 ms, run 128). `make HOT_ORDER=1` gives every function a section
of its own (`-ffunction-sections`) and has the link lay the game core's out in the order of `port/3ds/hot_order.ld`
(`--section-ordering-file`), each on a cache line of its own. The game computes the same; only addresses change.
HOT_ORDER is 1 by default in the debug build only (the owner's yes, 2026-12-30); the player's build (RELEASE=1) and the
profile-guided ones keep 0 until a console bench backs it. With HOT_ORDER=0 the build is byte for byte what it was.

The order comes from a model: the host build compiled by devkitARM's GCC with the 3DS's flags, run in QEMU, every block of
code it runs in 300 race frames written down, and a 16 KB 4-way cache fed with that.

Misses a frame in the model, with the addresses of real 3DS debug builds (bd58bff):

| | walk now | walk ordered | game now | game ordered |
|---|---|---|---|---|
| Whale Bay | 10,387 | 8,008 | 11,010 | 10,643 |
| Jungle Falls | 11,071 | 8,315 | 11,325 | 10,948 |
| EverFrost Peak | 8,708 | 7,355 | 10,392 | 10,052 |

The search saw 8 of the 300 frames of each track. The console counts more misses than the model (Whale Bay's walk: 17,200),
so only a bench can say what it is worth. The game's own code gains little: a frame runs through about 200 KB of it once.

What did not help (same model): -O2 or -Os for the game or the renderer (fewer misses, but as many cycles again in
extra instructions), and profile-guided optimisation with counts from the same races.

## When code changes
The order stays good for a while: in the model a build with every function's size changed kept about 16 of its 19
points. `hot_order.py check ELF` says how many functions are gone or misplaced; `hot_size.py` uses the same test.
Search again when it fails, or before a build that matters (about 15 minutes).

## Making the order again
Needs: devkitARM (from the CI image: `docker cp`), `gcc-arm-linux-gnueabihf`, libglib2.0-dev, a ROM, and QEMU built with
plugins, which Ubuntu's is not: in the QEMU 8.2.2 source,
`./configure --target-list=arm-linux-user --enable-plugins --disable-system && ninja -C build qemu-arm`.
Ubuntu can't have `gcc-multilib` installed beside the ARM compiler; for the usual host build afterwards, point
C_INCLUDE_PATH at a folder with a link `asm` to `/usr/include/x86_64-linux-gnu/asm`.

```
gcc -O2 -shared -fPIC -o /tmp/trace.so port/tools/hot_order/trace_plugin.c -IQEMU/include/qemu $(pkg-config --cflags --libs glib-2.0)
T=port/tools/hot_order/hot_order.py
python3 $T build  --work /tmp/ho --devkitarm DEVKITARM
python3 $T record --work /tmp/ho --qemu QEMU/build/qemu-arm --plugin /tmp/trace.so --rom R.z64
make -C port TARGET=3ds HOT_ORDER=1                              # any order file will do: this is for the sizes
arm-none-eabi-nm -n -S port/build/3ds/dkr.elf > /tmp/ho/3ds.nm
python3 $T search --work /tmp/ho --nm-3ds /tmp/ho/3ds.nm         # writes port/3ds/hot_order.ld
make -C port TARGET=3ds HOT_ORDER=1 && python3 $T check port/build/3ds/dkr.elf
```
Delete `port/build/3ds` when switching HOT_ORDER: make doesn't see flag changes.
