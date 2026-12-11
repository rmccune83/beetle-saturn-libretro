#!/bin/sh
# Build the three GitHub release files for Batocera from a commit, in a fresh
# clone, so uncommitted changes never get in:
#
#   sh tools/batocera/build_release.sh [COMMIT] [OUTDIR]
#
# Run on Linux x86_64 (WSL2 Ubuntu 26.04, see the handoff doc). COMMIT
# defaults to HEAD, OUTDIR to ./batocera-payload. Builds the core with
# HAVE_VDP1_HWR=1, runs install_test.sh with it, then make_payload.sh with the
# version <date>-<commit>. Upload saturn-hw.tar.gz, saturn-hw.version and
# saturn-hw-update from OUTDIR to a new GitHub release.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../.." && pwd)
commit=$(git -C "$top" rev-parse --verify "${1:-HEAD}^{commit}")
out=${2:-$top/batocera-payload}
work=${TMPDIR:-/tmp}/saturn-hw-release

if [ -z "$(git -C "$top" branch -r --contains "$commit" 2>/dev/null)" ]; then
   echo "warning: $commit is not on any remote branch yet; push it before publishing the release." >&2
fi
rm -rf "$work"
git clone -q "$top" "$work"
git -C "$work" checkout -q "$commit"
echo "building $(git -C "$work" log --oneline -1)..."
make -C "$work" HAVE_VDP1_HWR=1 -j"$(nproc)" > "$work.build.log" 2>&1 \
   || { tail -n 30 "$work.build.log"; echo "build failed (log: $work.build.log)" >&2; exit 1; }
so=$work/mednafen_saturn_hw_libretro.so
sh "$work/tools/batocera/install_test.sh" "$so" > "$work.test.log" 2>&1 \
   || { grep FAIL "$work.test.log"; echo "install_test.sh failed (log: $work.test.log)" >&2; exit 1; }
echo "install_test.sh passed"
sh "$work/tools/batocera/make_payload.sh" "$so" "$out" "$(date +%Y.%m.%d)-$(git -C "$work" rev-parse --short "$commit")"
rm -rf "$work"
