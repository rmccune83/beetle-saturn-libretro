#!/bin/sh
# Software deinterlacer test (mednafen/video/Deinterlacer.c: Adaptive and
# FastMAD).  Needs no game or BIOS.
#
#   sh tools/deinterlacer_test.sh            under ASan + UBSan where the
#                                            compiler has them; the SSE2
#                                            and plain C builds must give
#                                            the same frames
#   MINGW=1 sh tools/deinterlacer_test.sh    also mingw-w64 under Wine
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
WORK=${TMPDIR:-/tmp}/deinterlacer.$$
mkdir -p "$WORK"
trap 'rm -rf "$WORK"' EXIT

CC=${CC:-cc}
SRC=tools/deinterlacer_test.c
FLAGS="-O1 -g -Wall -Ilibretro-common/include -Imednafen -I."

SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
echo 'int main(void){return 0;}' > "$WORK/probe.c"
$CC $SAN -o "$WORK/probe" "$WORK/probe.c" 2>/dev/null || SAN=

$CC $FLAGS $SAN -o "$WORK/t" $SRC
"$WORK/t" > "$WORK/out" || { cat "$WORK/out"; exit 1; }
cat "$WORK/out"

# Without SSE2 intrinsics: the plain C loops, which must give the same frames
$CC $FLAGS $SAN -U__SSE2__ -o "$WORK/t_c" $SRC
"$WORK/t_c" > "$WORK/out_c" || { cat "$WORK/out_c"; exit 1; }
cat "$WORK/out_c"
if [ "$(grep '^hash' "$WORK/out")" != "$(grep '^hash' "$WORK/out_c")" ]; then
   echo "FAIL: the SSE2 and plain C builds give different frames"
   exit 1
fi
echo "  ok: the SSE2 and plain C builds give the same frames"

if [ -n "$MINGW" ]; then
   WINEPREFIX=${WINEPREFIX:-$WORK/wineprefix}
   export WINEPREFIX
   x86_64-w64-mingw32-gcc $FLAGS -o "$WORK/t.exe" $SRC -static
   ( cd "$WORK" && WINEDEBUG=-all timeout 120 wine ./t.exe ) > "$WORK/out_w" \
      || { cat "$WORK/out_w"; exit 1; }
   cat "$WORK/out_w"
   if [ "$(grep '^hash' "$WORK/out")" != "$(grep '^hash' "$WORK/out_w" | tr -d '\r')" ]; then
      echo "FAIL: the mingw-w64 build gives different frames"
      exit 1
   fi
fi
echo "deinterlacer_test: all passed"
