#!/bin/bash
# Install the Beetle Saturn HW core (mednafen_saturn_hw) on Batocera 44, x86_64,
# as an extra core for Saturn. The stock beetle-saturn core and every default
# stay as they are.
#
# Run from Batocera's xterm, from the folder this script came in:
#     bash /userdata/saturn-hw/install.sh
# (copy the saturn-hw folder to Batocera's "share" network folder first; that
# is /userdata on the box).
#
# What it does:
#   - checks: root, x86_64, Batocera 44, the SHA-256 sums of the files, the
#     shape of the stock Saturn entry, nothing else at the core's paths;
#   - copies the core and its helpers to /userdata/system/mednafen-saturn-hw/;
#   - links /usr/lib/libretro/mednafen_saturn_hw_libretro.so and
#     /usr/share/libretro/info/mednafen_saturn_hw_libretro.info to them, then
#     loads the core once to check it runs on this box;
#   - writes /userdata/system/configs/emulationstation/es_systems_saturn_hw.cfg
#     (the stock Saturn emulator list plus mednafen_saturn_hw);
#   - installs and enables the boot service mednafen_saturn_hw, which puts the
#     links back after each reboot;
#   - adds "Beetle Saturn HW Update" to Ports (/userdata/roms/ports), which
#     runs saturn-hw-update to fetch and install a newer release;
#   - asks EmulationStation to reload its systems.
# Undo it all with: bash /userdata/system/mednafen-saturn-hw/uninstall.sh
#
# SATURN_HW_ROOT prefixes every absolute path (tests only).
# SATURN_HW_ANY_VERSION=1 skips the Batocera 44 check.
set -u
R="${SATURN_HW_ROOT:-}"
CORE=mednafen_saturn_hw
SO="${CORE}_libretro.so"
INFO="${CORE}_libretro.info"
DEST="$R/userdata/system/mednafen-saturn-hw"
SVC_NAME=mednafen_saturn_hw
SVC="$R/userdata/system/services/$SVC_NAME"
STOCK_ES="$R/usr/share/emulationstation/es_systems.cfg"
USER_ES="$R/userdata/system/configs/emulationstation"
OVERLAY="$USER_ES/es_systems_saturn_hw.cfg"
LINK_SO="$R/usr/lib/libretro/$SO"
LINK_INFO="$R/usr/share/libretro/info/$INFO"
PORTS="$R/userdata/roms/ports"
FILES="$SO $INFO es_overlay.py saturn-hw-ctl mednafen_saturn_hw.service install.sh uninstall.sh
saturn-hw-update saturn-hw-update-port.sh ports_entry.py saturn-hw-update.png VERSION"

say()  { printf '%s\n' "$*"; }
die()  { printf '\nNOT INSTALLED: %s\n' "$*" >&2; exit 1; }

say "Beetle Saturn HW installer"
say ""

# --- checks; nothing is changed until they all pass -------------------------

if [ -z "$R" ] && [ "$(id -u)" != 0 ]; then
   die "run it as root (Batocera's xterm is root)."
fi
arch=$(uname -m)
[ "$arch" = x86_64 ] || die "this core is built for x86_64; this machine is $arch."

ver=$(batocera-es-swissknife --version 2>/dev/null | grep -oE '^[0-9]+' | head -n 1)
if [ -z "$ver" ] && [ -f "$R/usr/share/batocera/batocera.version" ]; then
   ver=$(grep -oE '^[0-9]+' "$R/usr/share/batocera/batocera.version" | head -n 1)
fi
if [ "${SATURN_HW_ANY_VERSION:-0}" != 1 ]; then
   [ -n "$ver" ] || die "cannot tell the Batocera version (batocera-es-swissknife --version)."
   [ "$ver" = 44 ] || die "made for Batocera 44; this is Batocera $ver."
fi
say "Batocera ${ver:-?}, $arch"

SRC="${1:-$(cd "$(dirname "$0")" && pwd)}"
for f in $FILES SHA256SUMS; do
   [ -f "$SRC/$f" ] || die "$SRC/$f is missing. Copy the whole saturn-hw folder and run install.sh from it."
done
( cd "$SRC" && sha256sum -c SHA256SUMS >/dev/null 2>&1 ) \
   || die "the files in $SRC do not match SHA256SUMS (damaged copy?)."
say "files ok: $SRC (version $(head -n 1 "$SRC/VERSION"))"

[ -f "$STOCK_ES" ] || die "$STOCK_ES not found."
tmp_overlay=$(mktemp) || die "mktemp failed."
if ! python3 "$SRC/es_overlay.py" "$STOCK_ES" "$tmp_overlay" >/dev/null; then
   rm -f "$tmp_overlay"
   die "the stock Saturn entry in $STOCK_ES is not what this installer expects."
fi
rm -f "$tmp_overlay"

for p in "$LINK_SO:$DEST/$SO" "$LINK_INFO:$DEST/$INFO"; do
   l="${p%%:*}"; t="${p#*:}"
   if { [ -e "$l" ] || [ -L "$l" ]; } && ! { [ -L "$l" ] && [ "$(readlink "$l")" = "$t" ]; }; then
      die "$l already exists and was not put there by this installer."
   fi
done

for f in "$USER_ES"/es_systems_*.cfg; do
   [ -f "$f" ] && [ "$f" != "$OVERLAY" ] || continue
   if grep -q '<name>[[:space:]]*saturn[[:space:]]*</name>' "$f"; then
      say "warning: $f also changes the Saturn system; the two may conflict."
   fi
done

# --- install ------------------------------------------------------------------

rollback() {
   say "undoing the partial install..."
   SATURN_HW_QUIET=1 bash "$DEST/uninstall.sh" >/dev/null 2>&1
   die "$1"
}

mkdir -p "$DEST" || die "cannot create $DEST."
for f in $FILES SHA256SUMS; do
   [ "$SRC/$f" -ef "$DEST/$f" ] && continue
   cp "$SRC/$f" "$DEST/$f.new" && mv -f "$DEST/$f.new" "$DEST/$f" \
      || rollback "cannot copy $f to $DEST."
done
chmod 755 "$DEST/saturn-hw-ctl" "$DEST/install.sh" "$DEST/uninstall.sh" "$DEST/es_overlay.py" \
          "$DEST/saturn-hw-update" "$DEST/saturn-hw-update-port.sh" "$DEST/ports_entry.py"
say "copied to $DEST"

bash "$DEST/saturn-hw-ctl" link || rollback "cannot link the core into /usr."
bash "$DEST/saturn-hw-ctl" loadtest || rollback "the core does not load on this box (see the message above)."
bash "$DEST/saturn-hw-ctl" overlay || rollback "cannot write $OVERLAY."

mkdir -p "$(dirname "$SVC")" && cp "$DEST/mednafen_saturn_hw.service" "$SVC" && chmod 755 "$SVC" \
   || rollback "cannot install the boot service $SVC."
if command -v batocera-services >/dev/null 2>&1; then
   batocera-services enable "$SVC_NAME" >/dev/null 2>&1 \
      || say "warning: 'batocera-services enable $SVC_NAME' failed; enable it in System Settings > Services."
else
   say "warning: batocera-services not found; the links will be gone after a reboot."
fi
say "boot service $SVC_NAME installed and enabled"

# The Ports entry is a convenience: if it cannot be added, say so and go on.
if mkdir -p "$PORTS/images" \
   && cp "$DEST/saturn-hw-update-port.sh" "$PORTS/saturn-hw-update.sh.new" \
   && chmod 755 "$PORTS/saturn-hw-update.sh.new" \
   && mv -f "$PORTS/saturn-hw-update.sh.new" "$PORTS/saturn-hw-update.sh" \
   && cp "$DEST/saturn-hw-update.png" "$PORTS/images/saturn-hw-update.png" \
   && python3 "$DEST/ports_entry.py" add "$PORTS/gamelist.xml"; then
   say "Ports entry \"Beetle Saturn HW Update\" added"
else
   say "warning: could not add the Ports entry; update with: bash $DEST/saturn-hw-update"
fi

if curl -s -m 10 -o /dev/null "http://127.0.0.1:1234/reloadgames"; then
   say "EmulationStation is reloading its systems"
else
   say "EmulationStation did not answer; restart it (Main Menu > Quit > Restart EmulationStation)."
fi

cat <<'EOF'

INSTALLED.

To use it: on a Saturn game, open the game's options (Advanced Game Options /
Edit This Game's Options) and choose Emulator "libretro", Core
"mednafen_saturn_hw". Or pick it for every Saturn game in the Saturn system
settings. If it is not in the list, restart EmulationStation.

To turn the GPU renderer on: in a game, Hotkey + South opens RetroArch's Quick
Menu > Core Options > Video:
    VDP1 Renderer   = OpenGL (experimental)
    VDP1 Resolution = 2x, 3x or 4x
then quit the game and start it again (both options need a restart).
Batocera keeps these between launches. They can also go in
/userdata/system/batocera.conf, for all Saturn games:
    saturn.retroarchcore.beetle_saturn_vdp1_renderer=opengl
    saturn.retroarchcore.beetle_saturn_vdp1_scale=2x

If a game runs the stock core instead, /userdata/system/logs/batocera-launch.log
says "libretro core mednafen_saturn_hw is not installed, using ...".

To update it: Ports > "Beetle Saturn HW Update" in EmulationStation, or
    bash /userdata/system/mednafen-saturn-hw/saturn-hw-update

To remove it: bash /userdata/system/mednafen-saturn-hw/uninstall.sh
EOF
