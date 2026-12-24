#!/bin/sh
# The VDP1 GPU renderer when the app goes to the background at the worst
# moments (what iOS does; see vdp1_hwr_lifecycle_test.c).  Needs no GPU, game
# or BIOS.  Linux.
#
#   sh tools/vdp1_hwr_lifecycle_test.sh      plain, then under
#                                            ThreadSanitizer and under
#                                            AddressSanitizer where the
#                                            compiler has them; then the
#                                            shaders for OpenGL ES 3.0, if
#                                            there is a glslangValidator
#
# HWR_SRC=<other checkout>/mednafen/ss/vdp1_hwr.c tests that one's renderer.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

CC=${CC:-cc}
HWR_SRC=${HWR_SRC:-mednafen/ss/vdp1_hwr.c}
FLAGS="-O1 -g -Wall -DHAVE_VDP1_HWR -DHAVE_THREADS"
INC="-Ilibretro-common/include -Imednafen -Imednafen/include -Imednafen/ss -I."
LRC=libretro-common

for san in "" "-fsanitize=thread" "-fsanitize=address"; do
   if [ -n "$san" ]; then
      echo 'int main(void){return 0;}' > "$WORK/probe.c"
      $CC $san -o "$WORK/probe" "$WORK/probe.c" 2>/dev/null && "$WORK/probe" || { echo "(no $san)"; continue; }
   fi
   echo "== ${san:-plain}"
   $CC $FLAGS $san $INC -fno-builtin-memcmp -Dmemcmp=test_memcmp \
      -Dsaturn_eventcount_init=test_eventcount_init -Dsaturn_eventcount_notify=test_eventcount_notify \
      -Dsaturn_eventcount_free=test_eventcount_free \
      -c -o "$WORK/hwr.o" "$HWR_SRC"
   $CC $FLAGS $san $INC -o "$WORK/t" tools/vdp1_hwr_lifecycle_test.c "$WORK/hwr.o" \
      mednafen/thread_eventcount.c $LRC/rthreads/rthreads.c $LRC/features/features_cpu.c \
      $LRC/compat/compat_strl.c $LRC/time/rtime.c -lpthread -lm
   "$WORK/t"
done
if command -v glslangValidator >/dev/null; then
   echo "== OpenGL ES 3.0 shaders"
   mkdir "$WORK/shaders"
   "$WORK/t" "$WORK/shaders"
   for f in "$WORK"/shaders/*; do
      head -1 "$f" | grep -q '^#version 300 es$' || { echo "FAIL: $f isn't for OpenGL ES 3.0"; exit 1; }
      glslangValidator "$f" >"$WORK/out" || { cat "$WORK/out"; exit 1; }
   done
   echo "  ok: $(ls "$WORK/shaders" | wc -l) shaders"
else
   echo "(no glslangValidator)"
fi
echo "vdp1_hwr_lifecycle_test: all passed"
