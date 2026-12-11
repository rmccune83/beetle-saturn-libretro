#!/bin/sh
# Build the Batocera payload: saturn-hw/ with the core, its .info, the
# installer, the uninstaller, the updater, their helpers, VERSION and
# SHA256SUMS; and, next to it, the three files a GitHub release carries:
#     saturn-hw.tar.gz      the saturn-hw folder
#     saturn-hw.version     line 1 the version, line 2 the archive's SHA-256
#     saturn-hw-update      the install/update script (curl ... | bash)
#
#   sh tools/batocera/make_payload.sh [CORE_SO] [OUTDIR] [VERSION]
#
# CORE_SO defaults to ./mednafen_saturn_hw_libretro.so (make HAVE_VDP1_HWR=1 on
# Linux x86_64); OUTDIR defaults to ./batocera-payload; VERSION defaults to
# the date and the tree's commit, e.g. 2026.12.10-2f43dd8 (with -dirty when
# the tree has changes). No BIOS goes in.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../.." && pwd)
so=${1:-$top/mednafen_saturn_hw_libretro.so}
out=${2:-$top/batocera-payload}
if [ $# -ge 3 ]; then
   version=$3
else
   rev=$(git -C "$top" describe --always --dirty 2>/dev/null || echo nogit)
   version=$(date +%Y.%m.%d)-$rev
fi
pkg=$out/saturn-hw
FILES="mednafen_saturn_hw_libretro.so mednafen_saturn_hw_libretro.info install.sh uninstall.sh
saturn-hw-ctl es_overlay.py mednafen_saturn_hw.service saturn-hw-update saturn-hw-update-port.sh
ports_entry.py saturn-hw-update.png VERSION"

[ -f "$so" ] || { echo "make_payload: $so not found (build with make HAVE_VDP1_HWR=1)" >&2; exit 1; }
printf '%s' "$version" | grep -qE '^[A-Za-z0-9._+-]{1,64}$' \
   || { echo "make_payload: version '$version' must be 1-64 of A-Z a-z 0-9 . _ + -" >&2; exit 1; }
rm -rf "$pkg" "$out/saturn-hw.tar.gz" "$out/saturn-hw.version" "$out/saturn-hw-update"
mkdir -p "$pkg"
cp "$so" "$pkg/mednafen_saturn_hw_libretro.so"
if command -v strip >/dev/null 2>&1 && file "$pkg/mednafen_saturn_hw_libretro.so" 2>/dev/null | grep -q ELF; then
   strip --strip-unneeded "$pkg/mednafen_saturn_hw_libretro.so"
fi
# tr: a Windows checkout (core.autocrlf) may have CRLF; bash on the box needs LF.
tr -d '\r' < "$top/mednafen_saturn_hw_libretro.info" > "$pkg/mednafen_saturn_hw_libretro.info"
for f in install.sh uninstall.sh saturn-hw-ctl es_overlay.py mednafen_saturn_hw.service \
         saturn-hw-update saturn-hw-update-port.sh ports_entry.py; do
   tr -d '\r' < "$here/$f" > "$pkg/$f"
done
cp "$here/saturn-hw-update.png" "$pkg/saturn-hw-update.png"
echo "$version" > "$pkg/VERSION"
chmod 755 "$pkg/install.sh" "$pkg/uninstall.sh" "$pkg/saturn-hw-ctl" "$pkg/es_overlay.py" \
          "$pkg/saturn-hw-update" "$pkg/saturn-hw-update-port.sh" "$pkg/ports_entry.py"
# shellcheck disable=SC2086
(cd "$pkg" && sha256sum $FILES > SHA256SUMS)
(cd "$out" && tar -czf saturn-hw.tar.gz saturn-hw)
cp "$pkg/saturn-hw-update" "$out/saturn-hw-update"
printf '%s\n%s\n' "$version" "$(sha256sum < "$out/saturn-hw.tar.gz" | cut -d' ' -f1)" > "$out/saturn-hw.version"
echo "version: $version"
echo "payload: $pkg"
echo "release files (upload all three to a GitHub release):"
echo "  $out/saturn-hw.tar.gz"
echo "  $out/saturn-hw.version"
echo "  $out/saturn-hw-update"
