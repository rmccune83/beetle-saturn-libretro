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
#
# Enlarged output (scale 2 with gap filling and mesh blend; 3 with mesh
# blend; 4 with triangles, which are off by default):
#  4. Savestate hashes identical to renderer=software: drawing for display
#     alters nothing the system can see.
#  5. Every frame exactly twice the software frame's size in each
#     direction, enlarged sprite rows used, and a second run gives
#     identical frames.
#  6. MDFN_SS_VDP2_WIDE_BRUTE=1, which mixes every output pixel instead of
#     copying the ones the 1x line already has, gives identical frames, at
#     scales 2, 3 and 4 (each scale has its own comparison code).
#  7. With the frontend lending its buffer every frame (RUNNER_LEND=1), the
#     loans are kept to, and the frames pushed are the same.
#  9. The game unloaded and loaded again in one process (RUNNER_RELOAD,
#     as a frontend opening a second game): OpenGL comes up again and the
#     second load compares with zero mismatched pixels.
# 10. (Last, after check 8 if it ran.)  Every run exited cleanly, through
#     unloading the game and the core.  Mesa's d3d12 driver (WSL2,
#     GALLIUM_DRIVER=d3d12) unloads part of itself in eglTerminate, which
#     crashed the core's render thread on exit while the core still
#     terminated its EGL display.  (That driver also deadlocks on itself
#     on this generated disc, whatever the core; with a game it runs.)
#
# With an interlaced game (optional; the generated disc isn't interlaced):
#   VDP1_HWR_INTERLACED_GAME=path.cue, VDP1_HWR_INTERLACED_FRAME (a frame
#   of double-density interlace with polygons on screen) and
#   VDP1_HWR_INTERLACED_PRESS (RUNNER_PRESS to get there).  The defaults
#   suit Zen Nihon Pro Wrestling featuring Virtua (Japan): mid-match.
#  8. A VDP1 framebuffer line is shown in both lines of a double-density
#     pair, so its enlarged rows are spread over the two: at 4x with the
#     progressive deinterlacer each line's rows come in identical pairs
#     (the framebuffer line's rows 0, 0, 1, 1 in the even line, 2, 2, 3, 3
#     in the odd one), and at 2x both rows of a line are the same; with
#     bob, which shows a field's line at twice its height, a line keeps
#     all its rows.  Every pixel mixed gives identical frames at 4x with
#     deinterlacing off (which draws both lines of the pair) and with
#     progressive.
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

# Hash lines go to stdout, the core's log to stderr; kept apart, as the
# log would otherwise land in the middle of hash lines.  NAME.h gets the
# hash lines, NAME.err the log, NAME.status the runner's exit status.
run() # name, then env and options
{
   name=$1; shift
   st=0
   env RUNNER_SYSDIR="$SYSDIR" ${PRELOAD:+LD_PRELOAD="$PRELOAD"} "$@"       "$WORK/runner$EXE" "$CORE" "$WORK/audio.cue" "$FRAMES" $OPTS > "$WORK/$name.out" 2> "$WORK/$name.err" || st=$?
   echo "$st" > "$WORK/$name.status"
   grep -E '^frame +[0-9]+ (state [0-9a-f]+|[0-9]+x[0-9]+ ([0-9a-f]{16}|dupe))$' "$WORK/$name.out" > "$WORK/$name.h" || true
}

fail=0

OPTS="beetle_saturn_vdp1_renderer=software"
run sw RUNNER_HASH_EVERY=500 RUNNER_FRAME_HASH=1
OPTS="beetle_saturn_vdp1_renderer=opengl"
run gl RUNNER_HASH_EVERY=500 RUNNER_FRAME_HASH=1 RUNNER_VERBOSE=1

if grep -q "hardware renderer unavailable" "$WORK/gl.err"; then
   grep "hardware renderer unavailable" "$WORK/gl.err" >&2
   echo "SKIP: no OpenGL 3.3 here" >&2
   exit 77
fi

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
check "$WORK/gl.err" "opengl at 1x" 2

OPTS="beetle_saturn_vdp1_renderer=opengl"
run force MDFN_SS_VDP1_HWR_FORCEMODES=1 RUNNER_VERBOSE=1
check "$WORK/force.err" "opengl at 1x, all write modes forced" 3

# Enlarged output.
OPTS="beetle_saturn_vdp1_renderer=opengl beetle_saturn_vdp1_scale=2x beetle_saturn_vdp1_fill_gaps=enabled beetle_saturn_vdp1_mesh_blend=enabled"
run s2 RUNNER_HASH_EVERY=500 RUNNER_FRAME_HASH=1 RUNNER_VERBOSE=1
run s2b RUNNER_HASH_EVERY=500 RUNNER_FRAME_HASH=1
run s2brute RUNNER_FRAME_HASH=1 RUNNER_VERBOSE=1 MDFN_SS_VDP2_WIDE_BRUTE=1
run s2lend RUNNER_FRAME_HASH=1 RUNNER_LEND=1

grep ' state ' "$WORK/sw.h" > "$WORK/sw.st" || true
grep ' state ' "$WORK/s2.h" > "$WORK/s2.st" || true
n=$(wc -l < "$WORK/sw.st")
if [ "$n" -eq 0 ] || ! cmp -s "$WORK/sw.st" "$WORK/s2.st"; then
   echo "FAIL 4: savestates at 2x differ from software ($n hashes)"; diff "$WORK/sw.st" "$WORK/s2.st" | head -5; fail=1
else
   echo "ok 4: savestates at 2x identical to software ($n hashes)"
fi

grep -v ' state ' "$WORK/sw.h" > "$WORK/sw.f" || true
grep -v ' state ' "$WORK/s2.h" > "$WORK/s2.f" || true
grep -v ' state ' "$WORK/s2b.h" > "$WORK/s2b.f" || true
# Frame number and size of each frame; the size at 2x is twice software's.
bad=$(awk 'NR == FNR { split($3, d, "x"); want[$2] = (2 * d[1]) "x" (2 * d[2]); next }
           { if (!($2 in want) || want[$2] != $3) bad++ } END { print bad + 0 }' "$WORK/sw.f" "$WORK/s2.f")
wide=$(sed -n 's/.*\[VDP2\] output scale 2: \([0-9]*\) lines with enlarged sprite rows.*/\1/p' "$WORK/s2.err")
n=$(wc -l < "$WORK/s2.f")
if [ "$n" -lt "$FRAMES" ] || [ "$bad" != 0 ] || [ -z "$wide" ] || [ "$wide" -eq 0 ] || ! cmp -s "$WORK/s2.f" "$WORK/s2b.f"; then
   echo "FAIL 5: 2x: $n frames, $bad not twice the software size, ${wide:-no} lines with enlarged sprite rows, second run $(cmp -s "$WORK/s2.f" "$WORK/s2b.f" && echo identical || echo different)"; fail=1
else
   echo "ok 5: 2x: $n frames twice the software size, identical in a second run; $wide lines with enlarged sprite rows"
fi

brute() # frame hashes of the normal run, name of the brute run, scale
{
   if [ ! -s "$1" ] || ! cmp -s "$1" "$WORK/$2.h" || ! grep -q "every pixel mixed" "$WORK/$2.err"; then
      echo "FAIL 6: ${3}x: every pixel mixed gives different frames"; diff "$1" "$WORK/$2.h" | head -5; fail=1
   else
      echo "ok 6: ${3}x: every pixel mixed gives identical frames ($(wc -l < "$1") frames)"
   fi
}
brute "$WORK/s2.f" s2brute 2
OPTS="beetle_saturn_vdp1_renderer=opengl beetle_saturn_vdp1_scale=3x beetle_saturn_vdp1_mesh_blend=enabled"
run s3 RUNNER_FRAME_HASH=1
run s3brute RUNNER_FRAME_HASH=1 RUNNER_VERBOSE=1 MDFN_SS_VDP2_WIDE_BRUTE=1
brute "$WORK/s3.h" s3brute 3
OPTS="beetle_saturn_vdp1_renderer=opengl beetle_saturn_vdp1_scale=4x beetle_saturn_vdp1_triangles=enabled"
run s4 RUNNER_FRAME_HASH=1
run s4brute RUNNER_FRAME_HASH=1 RUNNER_VERBOSE=1 MDFN_SS_VDP2_WIDE_BRUTE=1
brute "$WORK/s4.h" s4brute 4

# The lent run's frames: each as the unlent run's, or a dupe.
lent=$(sed -n 's/^lent \([0-9]*\): \([0-9]*\) pushed zero-copy.*/\2/p' "$WORK/s2lend.err")
bad=$(awk 'NR == FNR { f[$2] = $0; next } $3 != "dupe" && f[$2] != $0 { bad++ } END { print bad + 0 }' "$WORK/s2.f" "$WORK/s2lend.h")
if [ "$(cat "$WORK/s2lend.status")" != 0 ] || [ -z "$lent" ] || [ "$lent" -eq 0 ] || [ "$bad" != 0 ]; then
   echo "FAIL 7: 2x lent: exit $(cat "$WORK/s2lend.status"), ${lent:-no} frames zero-copy, $bad frames different"; grep '^frame [0-9]*:' "$WORK/s2lend.err" | head -3; fail=1
else
   echo "ok 7: 2x lent: $lent frames pushed zero-copy, the same as unlent"
fi

# The game closed and opened again in one process, as a frontend does: the
# second load must get OpenGL again (the EGL display and libraries are
# kept from the first) and compare clean.
OPTS="beetle_saturn_vdp1_renderer=opengl"
run reload RUNNER_VERBOSE=1 RUNNER_RELOAD=600
ups=$(grep -c "VDP1 hardware renderer: OpenGL" "$WORK/reload.err")
if [ "$(cat "$WORK/reload.status")" != 0 ] || [ "$ups" != 2 ] || ! grep -q "^reload: 600 frames run" "$WORK/reload.err"; then
   echo "FAIL 9: game loaded twice in one process: exit $(cat "$WORK/reload.status"), OpenGL came up $ups times"; grep -E "unavailable|^reload" "$WORK/reload.err" | head -3; fail=1
else
   check "$WORK/reload.err" "game loaded twice in one process, second load" 9
fi

if [ -n "${VDP1_HWR_INTERLACED_GAME:-}" ]; then
   IFRAME=${VDP1_HWR_INTERLACED_FRAME:-10500}
   IPRESS=${VDP1_HWR_INTERLACED_PRESS:-3600:3,3900:3,4300:3,4800:3,6000:0,9100:3,9400:3,9700:0}
   irun() # name, deinterlacer, scale, then env
   {
      name=$1; di=$2; sc=$3; shift 3
      st=0
      env RUNNER_SYSDIR="$SYSDIR" ${PRELOAD:+LD_PRELOAD="$PRELOAD"} RUNNER_PRESS="$IPRESS" "$@" \
         "$WORK/runner$EXE" "$CORE" "$VDP1_HWR_INTERLACED_GAME" "$IFRAME" beetle_saturn_vdp1_renderer=opengl \
         beetle_saturn_vdp1_scale="$sc" beetle_saturn_deinterlacer="$di" > "$WORK/$name.out" 2> "$WORK/$name.err" || st=$?
      echo "$st" > "$WORK/$name.status"
      grep -E '^frame +[0-9]+ [0-9]+x[0-9]+ ([0-9a-f]{16}|dupe)$' "$WORK/$name.out" > "$WORK/$name.h" || true
   }
   irun i4p progressive 4x RUNNER_DUMP="$WORK/i4p.ppm"
   irun i2p progressive 2x RUNNER_DUMP="$WORK/i2p.ppm"
   irun i4b bob 4x RUNNER_DUMP="$WORK/i4b.ppm"
   # Rows of each line of a PPM frame (rows per line N): how many lines have
   # rows that aren't in identical pairs, how many have rows that differ.
   rows() # file, N
   {
      python3 - "$1" "$2" <<'PYEOF'
import sys
d = open(sys.argv[1], 'rb').read(); n = int(sys.argv[2])
f = d.split(b'\n', 3); w, h = map(int, f[1].split()); px = f[3]
row = lambda y: px[y * w * 3:(y + 1) * w * 3]
unpaired = differ = 0
for l in range(h // n):
    r = [row(l * n + i) for i in range(n)]
    unpaired += any(r[i] != r[i + 1] for i in range(0, n - 1, 2))
    differ += any(r[i] != r[0] for i in range(n))
print(w, h, unpaired, differ)
PYEOF
   }
   set -- $(rows "$WORK/i4p.ppm" 4 2>/dev/null || echo 0 0 x x); p4="$*"
   set -- $(rows "$WORK/i2p.ppm" 2 2>/dev/null || echo 0 0 x x); p2="$*"
   set -- $(rows "$WORK/i4b.ppm" 4 2>/dev/null || echo 0 0 x x); b4="$*"
   # At 4x a progressive frame is 2816 x 1920 for 704 x 480.
   if [ "$(echo "$p4" | cut -d' ' -f3)" != 0 ] || [ "$(echo "$p4" | cut -d' ' -f4)" = 0 ] \
      || [ "$(echo "$p2" | cut -d' ' -f4)" != 0 ] || [ "$(echo "$b4" | cut -d' ' -f3)" = 0 ] \
      || [ "$(echo "$p4" | cut -d' ' -f2)" -lt 1600 ]; then
      echo "FAIL 8: rows of a pair: 4x progressive (w h unpaired differing) $p4; 2x progressive $p2; 4x bob $b4"; fail=1
   else
      echo "ok 8: 4x progressive $(echo "$p4" | cut -d' ' -f1-2): every line's rows in identical pairs ($(echo "$p4" | cut -d' ' -f4) lines with detail); 2x: rows of a line the same; 4x bob: $(echo "$b4" | cut -d' ' -f3) lines with all their rows"
   fi
   for di in off progressive; do
      irun "i4$di" "$di" 4x RUNNER_FRAME_HASH=1
      irun "i4${di}b" "$di" 4x RUNNER_FRAME_HASH=1 MDFN_SS_VDP2_WIDE_BRUTE=1
      if [ ! -s "$WORK/i4$di.h" ] || ! cmp -s "$WORK/i4$di.h" "$WORK/i4${di}b.h"; then
         echo "FAIL 8: 4x $di in the interlaced game: every pixel mixed gives different frames"; fail=1
      else
         echo "ok 8: 4x $di in the interlaced game: every pixel mixed gives identical frames ($(wc -l < "$WORK/i4$di.h") frames)"
      fi
   done
fi

# Every run, through unloading the game and the core, exited cleanly.  A
# driver that unloads part of itself in eglTerminate crashed the render
# thread on its exit (Mesa d3d12 in WSL2).
bad=
for s in "$WORK"/*.status; do
   [ "$(cat "$s")" = 0 ] || bad="$bad $(basename "$s" .status)=$(cat "$s")"
done
if [ -n "$bad" ]; then
   echo "FAIL 10: runs that did not exit cleanly:$bad"; fail=1
else
   echo "ok 10: every run exited cleanly ($(ls "$WORK"/*.status | wc -l) runs)"
fi

exit $fail
