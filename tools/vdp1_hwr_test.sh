#!/bin/sh
# vdp1_hwr_test.sh - check the VDP1 GPU renderer against the software one.
#
#   sh tools/vdp1_hwr_test.sh [FRAMES]
#
# Needs the core built with make HAVE_VDP1_HWR=1 (mednafen_saturn_hw; or
# set VDP1_HWR_CORE to its path) in the repository root, an
# OpenGL 3.3 GPU, and the Saturn BIOS (sega_101.bin, mpr-17933.bin) in
# $VDP1_HWR_SYSDIR.  Runs on Linux, and on Windows from an MSYS2 shell.
#
# The disc is generated: ten seconds of silence as an audio CD, which the
# BIOS boots through its intro (flat and Gouraud polygons, distorted and
# scaled sprites) into the CD player (half-transparent sprites).  With
# the clock pinned (faketime.so on Linux; the runner does it itself on
# Windows) every run of it is the same.
#
# Checks:
#  1. renderer=software and renderer=opengl give identical savestate and
#     frame hashes: the GPU renderer alters nothing the system can see.
#  2. renderer=opengl at scale 1 compares every pass with the software
#     framebuffer: zero mismatched pixels, and some passes compared.
#  3. The same with MDFN_SS_VDP1_HWR_FORCEMODES=1, which forces every
#     colour calculation mode (half-transparency, shadow, MSB on, ...)
#     onto the commands: zero mismatched pixels.
set -eu

ROOT=$(cd "$(dirname "$0")/.." && pwd)
FRAMES=${1:-3000}
SYSDIR=${VDP1_HWR_SYSDIR:?set VDP1_HWR_SYSDIR to a directory with sega_101.bin and mpr-17933.bin}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

case "$(uname -s)" in
   MINGW*|MSYS*|CYGWIN*) CORE="$ROOT/mednafen_saturn_hw_libretro.dll"; EXE=.exe; PRELOAD= ;;
   *)                    CORE="$ROOT/mednafen_saturn_hw_libretro.so";  EXE=;     PRELOAD=yes ;;
esac
CORE=${VDP1_HWR_CORE:-$CORE}
[ -f "$CORE" ] || { echo "no core at $CORE; build it with make HAVE_VDP1_HWR=1" >&2; exit 1; }

CC=${CC:-cc}
"$CC" -O2 -I"$ROOT/libretro-common/include" "$ROOT/tools/headless_runner.c" -o "$WORK/runner$EXE" -ldl 2>/dev/null \
   || "$CC" -O2 -I"$ROOT/libretro-common/include" "$ROOT/tools/headless_runner.c" -o "$WORK/runner$EXE"
if [ -n "$PRELOAD" ]; then
   "$CC" -O2 -shared -fPIC "$ROOT/tools/faketime.c" -o "$WORK/faketime.so"
   PRELOAD="$WORK/faketime.so"
fi

dd if=/dev/zero of="$WORK/silence.bin" bs=2352 count=750 2>/dev/null
printf 'FILE "silence.bin" BINARY\n  TRACK 01 AUDIO\n    INDEX 01 00:00:00\n' > "$WORK/audio.cue"

run() # name, then env and options
{
   name=$1; shift
   env RUNNER_SYSDIR="$SYSDIR" ${PRELOAD:+LD_PRELOAD="$PRELOAD"} "$@" \
      "$WORK/runner$EXE" "$CORE" "$WORK/audio.cue" "$FRAMES" $OPTS > "$WORK/$name.log" 2>&1 || true
}

fail=0

OPTS="beetle_saturn_vdp1_renderer=software"
run sw RUNNER_HASH_EVERY=500 RUNNER_FRAME_HASH=1
OPTS="beetle_saturn_vdp1_renderer=opengl"
run gl RUNNER_HASH_EVERY=500 RUNNER_FRAME_HASH=1
# The statistics need the core's log, which would land in the middle of
# hash lines; so a run of their own.
run cmp RUNNER_VERBOSE=1

if grep -q "hardware renderer unavailable" "$WORK/cmp.log"; then
   grep "hardware renderer unavailable" "$WORK/cmp.log" >&2
   echo "SKIP: no OpenGL 3.3 here" >&2
   exit 77
fi

# Hash lines only; the runner's timing line can land in the middle of one.
grep -E '^frame +[0-9]+ (state [0-9a-f]+|[0-9]+x[0-9]+ ([0-9a-f]{16}|dupe))$' "$WORK/sw.log" > "$WORK/sw.h" || true
grep -E '^frame +[0-9]+ (state [0-9a-f]+|[0-9]+x[0-9]+ ([0-9a-f]{16}|dupe))$' "$WORK/gl.log" > "$WORK/gl.h" || true
n=$(wc -l < "$WORK/sw.h")
if [ "$n" -lt "$FRAMES" ] || ! cmp -s "$WORK/sw.h" "$WORK/gl.h"; then
   echo "FAIL 1: software and opengl hashes differ ($n lines)"; diff "$WORK/sw.h" "$WORK/gl.h" | head -5; fail=1
else
   echo "ok 1: software and opengl identical ($n state and frame hashes)"
fi

check() # log, label, number
{
   last=$(grep "passes compared=" "$1" | tail -1)
   passes=$(printf '%s\n' "$last" | sed -n 's/.*passes compared=\([0-9]*\).*/\1/p')
   mism=$(printf '%s\n' "$last" | sed -n 's/.*mismatched pixels=\([0-9]*\).*/\1/p')
   if [ -z "$passes" ] || [ "$passes" -eq 0 ] || [ "$mism" != 0 ]; then
      echo "FAIL $3: $2: ${last:-no statistics}"; fail=1
   else
      echo "ok $3: $2: $passes passes compared, 0 mismatched pixels"
   fi
}
check "$WORK/cmp.log" "opengl at 1x" 2

OPTS="beetle_saturn_vdp1_renderer=opengl"
run force MDFN_SS_VDP1_HWR_FORCEMODES=1 RUNNER_VERBOSE=1
check "$WORK/force.log" "opengl at 1x, all write modes forced" 3

exit $fail
