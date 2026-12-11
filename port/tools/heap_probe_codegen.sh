#!/bin/sh
# The largest-block probe (port/src/plat/heap_probe.h) must really call malloc in the 3DS build (2026-12-11).
# devkitARM's GCC 16 removes a malloc whose block is only freed again, so the old probe printed the heap's free total
# as "largest block" in every Old 3DS send_errors.txt line; the host's GCC 13 keeps the call, so this is checked on the
# 3DS compiler's own output. Run inside the devkitARM image, at the 3DS build's flags (-O3 -flto as the port builds).
# Rule K6: HEAP_PROBE_BREAK=1 builds the old probe, and this check must then fail.
#   sh port/tools/heap_probe_codegen.sh            -> "heap probe codegen: ok, 2 calls (malloc and free)"
set -e
GCC=${GCC:-/opt/devkitpro/devkitARM/bin/arm-none-eabi-gcc}
OUT=${TMPDIR:-/tmp}/heap_probe_codegen.s
DEF=
if [ "${HEAP_PROBE_BREAK:-0}" = 1 ]; then DEF=-DHEAP_PROBE_BREAK; fi
printf '#include "plat/heap_probe.h"\nunsigned long probe(unsigned long kb) { return heap_probe_largest_kb(kb); }\n' |
    "$GCC" -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft -O3 $DEF -Iport/src -S -x c - -o "$OUT"
# Through the volatile pointers the calls are indirect (blx rN); a direct call to malloc would count too.
CALLS=$(grep -cE '^\s+(blx\s+r[0-9]+|bl\s+(malloc|free))\b' "$OUT" || true)
if [ "$CALLS" -ge 2 ]; then
    echo "heap probe codegen: ok, $CALLS calls (malloc and free)"
else
    echo "heap probe codegen: FAIL, $CALLS calls: the compiler removed the probe's malloc and free"
    exit 1
fi
