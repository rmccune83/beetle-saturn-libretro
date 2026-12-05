#!/bin/sh
# Build the folder to copy to a Batocera box: saturn-hw/ with the core, its
# .info, the installer, the uninstaller, their helpers and SHA256SUMS; plus
# saturn-hw.tar.gz of the same folder.
#
#   sh tools/batocera/make_payload.sh [CORE_SO] [OUTDIR]
#
# CORE_SO defaults to ./mednafen_saturn_hw_libretro.so (make HAVE_VDP1_HWR=1 on
# Linux x86_64); OUTDIR defaults to ./batocera-payload. No BIOS goes in.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../.." && pwd)
so=${1:-$top/mednafen_saturn_hw_libretro.so}
out=${2:-$top/batocera-payload}
pkg=$out/saturn-hw

[ -f "$so" ] || { echo "make_payload: $so not found (build with make HAVE_VDP1_HWR=1)" >&2; exit 1; }
rm -rf "$pkg" "$out/saturn-hw.tar.gz"
mkdir -p "$pkg"
cp "$so" "$pkg/mednafen_saturn_hw_libretro.so"
if command -v strip >/dev/null 2>&1 && file "$pkg/mednafen_saturn_hw_libretro.so" 2>/dev/null | grep -q ELF; then
   strip --strip-unneeded "$pkg/mednafen_saturn_hw_libretro.so"
fi
# tr: a Windows checkout (core.autocrlf) may have CRLF; bash on the box needs LF.
tr -d '\r' < "$top/mednafen_saturn_hw_libretro.info" > "$pkg/mednafen_saturn_hw_libretro.info"
for f in install.sh uninstall.sh saturn-hw-ctl es_overlay.py mednafen_saturn_hw.service; do
   tr -d '\r' < "$here/$f" > "$pkg/$f"
done
chmod 755 "$pkg/install.sh" "$pkg/uninstall.sh" "$pkg/saturn-hw-ctl" "$pkg/es_overlay.py"
(cd "$pkg" && sha256sum mednafen_saturn_hw_libretro.so mednafen_saturn_hw_libretro.info \
   install.sh uninstall.sh saturn-hw-ctl es_overlay.py mednafen_saturn_hw.service > SHA256SUMS)
(cd "$out" && tar -czf saturn-hw.tar.gz saturn-hw)
echo "payload: $pkg"
echo "archive: $out/saturn-hw.tar.gz"
